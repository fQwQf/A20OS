/* Romulus13 QUP2 SE3, protocol 9. Register ordering follows Linux's
 * spi-geni-qcom.c, qcom-geni-se.c and dma/qcom/gpi.c. */
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/core/driver_hwapi.h"
#include "mm/slab.h"
#include "surface_qspi.h"
#include "surface_clocks.h"
#include "surface_smmu.h"

#ifdef CONFIG_SURFACE_TOUCHPAD
#define SE_FORCE_DEFAULT 0x020
#define SE_OUTPUT_CTRL 0x024
#define SE_CGC 0x028
#define SE_STATUS 0x040
#define SE_FW_REVISION 0x068
#define SE_DMA_MODE 0x258
#define SE_M_CMD_CTRL 0x604
#define SE_M_IRQ_EN 0x614
#define SE_M_IRQ_CLEAR 0x618
#define SE_S_IRQ_EN 0x644
#define SE_S_IRQ_CLEAR 0x648
#define SE_RX_WATERMARK 0x810
#define SE_RX_RFR 0x814
#define SE_GSI_EN 0xe18
#define SE_IRQ_EN 0xe1c
#define SE_FIFO_PARAM 0xe24
#define SE_DMA_CONFIG 0xe30
#define SE_DMA_STATUS 0xe40
#define SE_DMA_TX_CLEAR 0xc44
#define SE_DMA_TX_EN 0xc48
#define SE_DMA_TX_EN_SET 0xc4c
#define SE_DMA_TX_EN_CLR 0xc50
#define SE_DMA_RX_CLEAR 0xd44
#define SE_DMA_RX_EN 0xd48
#define SE_DMA_RX_EN_SET 0xd4c
#define SE_DMA_RX_EN_CLR 0xd50

#define GCC_VOTES (BIT(7) | BIT(2) | BIT(1) | BIT(0))
#define GCC_OFF BIT(31)
#define GCC_RCG 0x14
#define RCG_CONFIG_MASK (BIT(20) | (3U << 12) | (7U << 8) | 31U)
#define GPIO_STRIDE 0x1000
#define GPIO_CTL_MASK 0x3ffU
#define GPIO_OE BIT(9)
#define GPIO_OUT BIT(1)
#define GPIO_IN BIT(0)

#define GPI_APPS_MASK 0x3eU
/* sm6350 fallback places the EE registers 0x10000 before the table base. */
#define GPI_INSTANCE(i) (0x10000 + 0x4000 * (i))
#define GPI_CH(i) (0x80 * (i))
#define GPI_EVENT 0x1000
#define GPI_CH_DB(i) (0x2000 + 8 * (i))
#define GPI_EVENT_DB 0x2100
#define GPI_CH_CMD 0x3008
#define GPI_EVENT_CMD 0x3010
#define GPI_IRQ_MASK 0x3088
#define GPI_CH_IRQ_CLEAR 0x30a0
#define GPI_EV_IRQ_CLEAR 0x30a4
#define GPI_IEOB_CLEAR 0x30c0
#define GPI_GLOBAL_STATUS 0x3100
#define GPI_GLOBAL_ENABLE 0x3108
#define GPI_GLOBAL_CLEAR 0x3110
#define GPI_INTERRUPT_TYPE 0x3180
#define GPI_INTERRUPT_WIRED BIT(0)
#define GPI_GLOBAL_ERROR BIT(0)
#define GPI_ERROR_LOG 0x3200
#define GPI_STATE(x) (((x) >> 20) & 15U)
#define GPI_STATE_ALLOCATED 1U
#define GPI_STATE_STARTED 2U
#define GPI_STATE_STOPPED 3U
#define GPI_STATE_STOPPING 4U
#define GPI_CMD_ALLOC 0U
#define GPI_CMD_START 1U
#define GPI_CMD_STOP 2U
#define GPI_CMD_RESET 9U
#define GPI_CMD_FREE 10U
#define GPI_DESCRIPTOR_BYTES 16U
#define GPI_CHANNEL_COUNT 64U
#define GPI_EVENT_COUNT 256U
#define GPI_CHANNEL_BYTES (GPI_DESCRIPTOR_BYTES * GPI_CHANNEL_COUNT)
#define GPI_EVENT_BYTES (GPI_DESCRIPTOR_BYTES * GPI_EVENT_COUNT)
#define GPI_EVENT_OFFSET GPI_EVENT_BYTES
#define GPI_RINGS_BYTES (GPI_EVENT_OFFSET + GPI_EVENT_BYTES)
#define QSPI_MAX_DATA 8192U
#define QSPI_CMD_BYTES 4U
#define QSPI_PAYLOAD_BYTES (2U * QSPI_MAX_DATA + PAGE_SIZE)
#define QSPI_TIMEOUT_MS 250U
#define TRE_CHAIN BIT(0)
#define TRE_IEOT BIT(9)
#define TRE_LINK BIT(11)
#define TRE_DMA (0x10U << 16)
#define TRE_IMMEDIATE (0x11U << 16)
#define TRE_GO (0x20U << 16)
#define TRE_CONFIG (0x22U << 16)

static const unsigned se_registers[] = {
    SE_OUTPUT_CTRL, SE_CGC, SE_DMA_MODE, SE_M_IRQ_EN, SE_S_IRQ_EN,
    SE_RX_WATERMARK, SE_RX_RFR, SE_GSI_EN, SE_IRQ_EN, SE_DMA_CONFIG,
};
static const unsigned ring_offsets[] = {0, GPI_CHANNEL_BYTES, GPI_EVENT_OFFSET};

struct gpi_element {
    uint32_t le[4];
};
_Static_assert(sizeof(struct gpi_element) == GPI_DESCRIPTOR_BYTES, "GPI descriptor size");

struct qspi_dma {
    struct surface_smmu_route route;
    void *base;
    uint64_t pa;
    size_t size;
};

struct surface_qspi {
    volatile uint8_t *se, *qup, *gpi, *gp_regs, *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    volatile uint8_t *gpio65, *gpio76, *attention, *reset;
    struct qspi_dma rings, payload;
    uint32_t rcg_saved, irq_mask, global_enable, interrupt_type;
    uint32_t se_saved[ARRAY_SIZE(se_registers)], irq_tx, irq_rx;
    uint32_t pin_ctl[9], rail_data, reset_data;
    unsigned clk_source, gpi_index, tail[3], pending_ctx, pending_state;
    bool rcg_changed, se_owned, gpio_owned, gpi_owned, command_pending, broken;
};

static int wait_mask(volatile uint8_t *reg, uint32_t mask, uint32_t value, unsigned ms)
{
    uint64_t start = timer_get_ticks();
    do {
        if ((readl(reg) & mask) == value)
            return 0;
        arch_cpu_relax();
    } while (timer_get_ticks() - start < MS_TO_TICKS(ms));
    return -ETIMEDOUT;
}

static int update_rcg(volatile uint8_t *rcg)
{
    writel(readl(rcg) | 1U, rcg);
    return wait_mask(rcg, 1, 0, 5);
}

static int enable_clocks(struct surface_qspi *bus)
{
    int voted = surface_clock_vote(&bus->clocks, 0x10, GCC_VOTES, true);
    if (voted) return voted;
    for (unsigned i = 0; i < 3; i++)
        if (wait_mask(bus->ahb_clock + i * 4, GCC_OFF, 0, 5))
            return -ETIMEDOUT;
    if (wait_mask(bus->se_clock, GCC_OFF, 0, 5))
        return -ETIMEDOUT;

    /* Use the same 19.2 MHz crystal source as the board's GENI I2C driver.
     * It stays within the touchpad's 20 MHz limit without voting a GPLL. */
    volatile uint8_t *rcg = bus->se_clock + GCC_RCG;
    if (readl(rcg + 0x14) & 1U) {
        for (unsigned i = 0; i < 8; i++)
            if ((readl(rcg + 0x1c + i * 4) & RCG_CONFIG_MASK) == 1U) {
                bus->clk_source = i;
                return 0;
            }
        return -EOPNOTSUPP;
    }
    bus->rcg_saved = readl(rcg + 4);
    bus->rcg_changed = true;
    writel((bus->rcg_saved & ~RCG_CONFIG_MASK) | 1U, rcg + 4);
    return update_rcg(rcg);
}

static volatile uint8_t *pin(const struct surface_qspi *bus, unsigned i)
{
    if (i < 3)
        return bus->gpio65 + i * GPIO_STRIDE;
    if (i < 7)
        return bus->gpio76 + (i - 3U) * GPIO_STRIDE;
    return i == 7 ? bus->attention : bus->reset;
}

static void set_gpio(volatile uint8_t *gpio, bool high)
{
    /* Only the output latch is writable. The input sample is read-only. */
    writel(high ? GPIO_OUT : 0, gpio + 4);
}

static int configure_pins(struct surface_qspi *bus)
{
    for (unsigned i = 0; i < ARRAY_SIZE(bus->pin_ctl); i++) {
        bus->pin_ctl[i] = readl(pin(bus, i));
        if (bus->pin_ctl[i] == 0xffffffffU)
            return -ENODEV;
    }
    bus->rail_data = readl(bus->gpio65 + 4);
    bus->reset_data = readl(bus->reset + 4);
    bus->gpio_owned = true;
    set_gpio(bus->reset, false);
    writel((bus->pin_ctl[8] & ~GPIO_CTL_MASK) | GPIO_OE | (7U << 6), bus->reset);
    for (unsigned i = 1; i < 7; i++)
        writel((bus->pin_ctl[i] & ~GPIO_CTL_MASK) | (2U << 6) | ((i < 3 ? 2U : 1U) << 2),
               pin(bus, i));
    writel((bus->pin_ctl[7] & ~GPIO_CTL_MASK) | 3U, bus->attention);
    return 0;
}

void surface_qspi_power_on(struct surface_qspi *bus)
{
    set_gpio(bus->gpio65, true);
    writel((bus->pin_ctl[0] & ~GPIO_CTL_MASK) | GPIO_OE | (bus->pin_ctl[0] & (7U << 6)),
           bus->gpio65);
}

bool surface_qspi_attention(const struct surface_qspi *bus)
{
    return !(readl(bus->attention + 4) & GPIO_IN);
}

void surface_qspi_reset(struct surface_qspi *bus, bool asserted)
{
    set_gpio(bus->reset, !asserted);
}

static int setup_engine(struct surface_qspi *bus)
{
    volatile uint8_t *se = bus->se;
    unsigned version = readl(bus->qup + 4);
    unsigned revision = readl(se + SE_FW_REVISION);
    unsigned major = version >> 28, minor = (version >> 16) & 0xfffU;
    unsigned depth = (readl(se + SE_FIFO_PARAM) >> 16) &
                     (major > 3 || (major == 3 && minor >= 10) ? 0xffU : 0x3fU);
    if (((revision >> 8) & 0xffU) != 9 || depth < 3) {
        kwarn("[SURFACE-QSPI] firmware: QUP=%#x SE=%#x TX FIFO depth=%u\n",
              version, revision, depth);
        return -EOPNOTSUPP;
    }
    if ((readl(se + SE_STATUS) & 3U) || (readl(se + SE_DMA_STATUS) & 3U))
        return -EBUSY;

    for (unsigned i = 0; i < ARRAY_SIZE(se_registers); i++)
        bus->se_saved[i] = readl(se + se_registers[i]);
    bus->irq_tx = readl(se + SE_DMA_TX_EN);
    bus->irq_rx = readl(se + SE_DMA_RX_EN);
    bus->se_owned = true;
    writel(0, se + SE_GSI_EN);
    writel(0xffffffffU, se + SE_M_IRQ_CLEAR);
    writel(0xffffffffU, se + SE_S_IRQ_CLEAR);
    writel(0xffffffffU, se + SE_DMA_TX_CLEAR);
    writel(0xffffffffU, se + SE_DMA_RX_CLEAR);
    writel(bus->se_saved[1] | 0x7fU, se + SE_CGC);
    writel(readl(se + SE_DMA_CONFIG) | 15U, se + SE_DMA_CONFIG);
    writel(0x7f, se + SE_OUTPUT_CTRL);
    writel(1, se + SE_FORCE_DEFAULT);
    writel(depth - 3, se + SE_RX_WATERMARK);
    writel(depth - 2, se + SE_RX_RFR);
    writel(0, se + SE_IRQ_EN);
    writel(1, se + SE_DMA_MODE);
    mdelay(10); /* Arm SE_DMA before starting either GPI channel. */
    return 0;
}

static void configure_engine_events(struct surface_qspi *bus)
{
    volatile uint8_t *se = bus->se;
    writel(0x33c00046, se + SE_M_IRQ_EN);
    writel(0x03001e06, se + SE_S_IRQ_EN);
    writel(0xf, se + SE_DMA_TX_EN_CLR);
    writel(0xd, se + SE_DMA_TX_EN_SET);
    writel(0xfff, se + SE_DMA_RX_EN_CLR);
    writel(0x1d, se + SE_DMA_RX_EN_SET);
    writel(0xffc07fff, se + SE_M_IRQ_CLEAR);
    writel(0x0fc07f3f, se + SE_S_IRQ_CLEAR);
    writel(0xf, se + SE_DMA_TX_CLEAR);
    writel(15, se + SE_GSI_EN);
}

static int dma_open(struct qspi_dma *dma, device_t *dev,
                    struct surface_smmu_controller *smmu, uint16_t sid, size_t size)
{
    dma->route.log_prefix = "[SURFACE-QSPI]";
    int rc = surface_smmu_prepare(&dma->route, dev, smmu, sid);
    if (rc)
        return rc;
    if (dma->route.dma.base) {
        dma->pa = dma->route.dma_pa;
        dma->base = dma->route.dma.base;
        return surface_smmu_activate(&dma->route);
    }
    rc = dma_set_mask(dev, DMA_MASK_32BIT);
    if (rc)
        return rc;
    dma->size = size;
    dma->base = dma_alloc_coherent_aligned(dev, size, PAGE_SIZE, &dma->pa);
    return dma->base ? 0 : -ENOMEM;
}

static int dma_close(struct qspi_dma *dma)
{
    int rc = surface_smmu_release(&dma->route);
    if (rc)
        return rc;
    if (dma->size && dma->base)
        dma_free_coherent_aligned(dma->base, dma->size, dma->pa);
    dma->base = NULL;
    return 0;
}

static int gpi_command(struct surface_qspi *bus, unsigned chan, unsigned cmd, unsigned state)
{
    volatile uint8_t *g = bus->gpi;
    bool event = chan == 2;
    unsigned clear = event ? GPI_EV_IRQ_CLEAR : GPI_CH_IRQ_CLEAR;
    unsigned ctx = event ? GPI_EVENT : GPI_CH(chan);
    bus->pending_ctx = ctx;
    bus->pending_state = state;
    bus->command_pending = true;
    writel(event ? 1U : BIT(chan), g + clear);
    writel((cmd << 24) | (event ? 0 : chan), g + (event ? GPI_EVENT_CMD : GPI_CH_CMD));
    int rc = wait_mask(g + ctx, 15U << 20, state << 20, QSPI_TIMEOUT_MS);
    if (!rc)
        bus->command_pending = false;
    else
        kwarn("[SURFACE-QSPI] GPII %u channel %u command %u: state=%u expected=%u ERR=%#x\n",
              bus->gpi_index, chan, cmd, GPI_STATE(readl(g + ctx)), state, readl(g + GPI_ERROR_LOG));
    writel(event ? 1U : BIT(chan), g + clear);
    return rc;
}

static void ring_setup(struct surface_qspi *bus, unsigned i)
{
    bool event = i == 2;
    unsigned ctx = event ? GPI_EVENT : GPI_CH(i);
    unsigned db = event ? GPI_EVENT_DB : GPI_CH_DB(i);
    uint32_t pa = bus->rings.pa + ring_offsets[i];
    volatile uint8_t *g = bus->gpi;
    uint32_t flags = event ? BIT(16) : (i ? 0 : BIT(3));
    writel((GPI_DESCRIPTOR_BYTES << 24) | flags | 2U, g + ctx);
    writel(event ? GPI_EVENT_BYTES : GPI_CHANNEL_BYTES, g + ctx + 4);
    writel(pa, g + ctx + 8);
    writel(0, g + ctx + 0xc);
    writel(0, g + db + 4);
    if (event) {
        for (unsigned reg = 0x20; reg <= 0x34; reg += 4)
            writel(0, g + ctx + reg);
    } else {
        writel(1, g + ctx + 0x5c);
        writel(((i ^ 1U) << 16) | (9U << 4) | 3U, g + ctx + 0x60);
        for (unsigned reg = 0x64; reg <= 0x6c; reg += 4)
            writel(0, g + ctx + reg);
    }
}

static int choose_gpi(struct surface_qspi *bus)
{
    for (unsigned i = 0; i < 12; i++) {
        if (!(GPI_APPS_MASK & BIT(i)))
            continue;
        volatile uint8_t *g = bus->gp_regs + GPI_INSTANCE(i);
        if (GPI_STATE(readl(g + GPI_CH(0))) || GPI_STATE(readl(g + GPI_CH(1))) ||
            GPI_STATE(readl(g + GPI_EVENT)))
            continue;
        bus->gpi = g;
        bus->gpi_index = i;
        return 0;
    }
    return -EBUSY;
}

static int start_gpi(struct surface_qspi *bus)
{
    volatile uint8_t *g = bus->gpi;
    bus->irq_mask = readl(g + GPI_IRQ_MASK);
    bus->global_enable = readl(g + GPI_GLOBAL_ENABLE);
    bus->interrupt_type = readl(g + GPI_INTERRUPT_TYPE);
    bus->gpi_owned = true;
    writel(0, g + GPI_IRQ_MASK); /* Use hardware pointers/status, with no CPU IRQ. */
    /* Linux selects wired delivery in INTSET separately from the ring
     * context. Keep top-level delivery masked; poll the global error bit. */
    writel(bus->interrupt_type | GPI_INTERRUPT_WIRED, g + GPI_INTERRUPT_TYPE);
    writel(bus->global_enable | GPI_GLOBAL_ERROR, g + GPI_GLOBAL_ENABLE);
    writel(readl(g + GPI_GLOBAL_STATUS), g + GPI_GLOBAL_CLEAR);
    int rc = gpi_command(bus, 2, GPI_CMD_ALLOC, GPI_STATE_ALLOCATED);
    if (rc)
        return rc;
    ring_setup(bus, 2);
    memset(bus->rings.base, 0, GPI_RINGS_BYTES);
    dma_sync_for_device(bus->rings.base, GPI_RINGS_BYTES);
    writel(bus->rings.pa + GPI_RINGS_BYTES - GPI_DESCRIPTOR_BYTES, g + GPI_EVENT_DB);
    for (unsigned i = 0; i < 2; i++) {
        rc = gpi_command(bus, i, GPI_CMD_ALLOC, GPI_STATE_ALLOCATED);
        if (rc)
            return rc;
        ring_setup(bus, i);
    }
    for (unsigned i = 0; i < 2; i++) {
        rc = gpi_command(bus, i, GPI_CMD_START, GPI_STATE_STARTED);
        if (rc)
            return rc;
    }
    return 0;
}

static int stop_gpi(struct surface_qspi *bus)
{
    if (bus->command_pending) {
        int rc = wait_mask(bus->gpi + bus->pending_ctx, 15U << 20,
                           bus->pending_state << 20, QSPI_TIMEOUT_MS);
        if (rc)
            return rc;
        bus->command_pending = false;
    }
    if (readl(bus->se + SE_STATUS) & 1U) {
        writel(2, bus->se + SE_M_CMD_CTRL);
        (void)wait_mask(bus->se + SE_STATUS, 1, 0, QSPI_TIMEOUT_MS);
    }
    for (unsigned i = 0; i < 2; i++) {
        volatile uint8_t *reg = bus->gpi + GPI_CH(i);
        unsigned state = GPI_STATE(readl(reg));
        int rc = 0;
        if (state == GPI_STATE_STOPPING)
            rc = wait_mask(reg, 15U << 20, GPI_STATE_STOPPED << 20, QSPI_TIMEOUT_MS);
        else if (state == GPI_STATE_STARTED)
            rc = gpi_command(bus, i, GPI_CMD_STOP, GPI_STATE_STOPPED);
        if (rc)
            return rc;
        if (GPI_STATE(readl(reg)) == GPI_STATE_STOPPED) {
            rc = gpi_command(bus, i, GPI_CMD_RESET, GPI_STATE_ALLOCATED);
            if (rc)
                return rc;
        }
        state = GPI_STATE(readl(reg));
        if (state) {
            if (state != GPI_STATE_ALLOCATED)
                return -EBUSY;
            rc = gpi_command(bus, i, GPI_CMD_FREE, 0);
            if (rc)
                return rc;
        }
    }
    if (GPI_STATE(readl(bus->gpi + GPI_EVENT))) {
        int rc = gpi_command(bus, 2, GPI_CMD_FREE, 0);
        if (rc)
            return rc;
    }
    if ((readl(bus->se + SE_STATUS) & 1U) || (readl(bus->se + SE_DMA_STATUS) & 3U))
        return -EBUSY;
    writel(bus->global_enable, bus->gpi + GPI_GLOBAL_ENABLE);
    writel(bus->interrupt_type, bus->gpi + GPI_INTERRUPT_TYPE);
    writel(bus->irq_mask, bus->gpi + GPI_IRQ_MASK);
    bus->gpi_owned = false;
    return 0;
}

int surface_qspi_open(device_t *dev, struct surface_qspi **out)
{
    struct surface_qspi *bus = kcalloc(1, sizeof(*bus));
    if (!bus)
        return -ENOMEM;
    *out = bus;
    int clock_status = surface_clock_get(dev, &bus->clocks);
    if (clock_status) return clock_status;
    volatile uint8_t **const maps[] = {
        [SURFACE_QSPI_SE] = &bus->se, [SURFACE_QSPI_QUP] = &bus->qup,
        [SURFACE_QSPI_GPI] = &bus->gp_regs, [SURFACE_QSPI_SE_CLOCK] = &bus->se_clock,
        [SURFACE_QSPI_AHB_CLOCK] = &bus->ahb_clock,
        [SURFACE_QSPI_GPIO_65] = &bus->gpio65, [SURFACE_QSPI_GPIO_76] = &bus->gpio76,
        [SURFACE_QSPI_GPIO_ATTN] = &bus->attention, [SURFACE_QSPI_GPIO_RESET] = &bus->reset,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(maps); i++) {
        const resource_t *resource = device_get_resource(dev, RES_MMIO, i);
        void *address;
        int rc = device_map_resource_exclusive(dev, resource, &address);
        if (rc) {
            kwarn("[SURFACE-QSPI] MMIO %s unavailable (%d)\n",
                  resource && resource->name ? resource->name : "resource", rc);
            return rc;
        }
        *maps[i] = address;
    }
    struct surface_smmu_controller *smmu;
    int rc = surface_smmu_get(dev, dev->plat_data, &smmu);
    if (rc)
        return rc;
    const char *stage = "clock voting";
    rc = enable_clocks(bus);
    if (!rc) {
        stage = "GENI protocol 9";
        rc = setup_engine(bus);
    }
    if (!rc) {
        stage = "GPI instance selection";
        rc = choose_gpi(bus);
    }
    if (!rc) {
        stage = "GPI DMA stream 0x436";
        rc = dma_open(&bus->rings, dev, smmu, 0x436, GPI_RINGS_BYTES);
    }
    if (!rc) {
        stage = "QUP DMA stream 0x423";
        rc = dma_open(&bus->payload, dev, smmu, 0x423, QSPI_PAYLOAD_BYTES);
    }
    if (!rc) {
        stage = "GPI channel start";
        rc = start_gpi(bus);
    }
    if (!rc) {
        stage = "touchpad GPIO";
        configure_engine_events(bus);
        rc = configure_pins(bus);
    }
    if (rc)
        kwarn("[SURFACE-QSPI] %s failed (%d)\n", stage, rc);
    else
        kinfo("[SURFACE-QSPI] QUP2 SE3, GPII %u, clock source %u\n",
              bus->gpi_index, bus->clk_source);
    return rc;
}

int surface_qspi_close(struct surface_qspi **handle)
{
    struct surface_qspi *bus = *handle;
    if (!bus)
        return 0;
    int rc = bus->gpi_owned ? stop_gpi(bus) : 0;
    if (!rc)
        rc = dma_close(&bus->payload);
    if (!rc)
        rc = dma_close(&bus->rings);
    if (rc) {
        kwarn("[SURFACE-QSPI] quiesce failed (%d); retaining DMA storage\n", rc);
        return rc;
    }
    if (bus->gpio_owned) {
        surface_qspi_reset(bus, true);
        for (unsigned i = 1; i < 8; i++)
            writel(bus->pin_ctl[i], pin(bus, i));
        set_gpio(bus->gpio65, (bus->rail_data & GPIO_OUT) != 0);
        writel(bus->pin_ctl[0], bus->gpio65);
        set_gpio(bus->reset, (bus->reset_data & GPIO_OUT) != 0);
        writel(bus->pin_ctl[8], bus->reset);
        bus->gpio_owned = false;
    }
    if (bus->se_owned) {
        writel(0, bus->se + SE_GSI_EN);
        writel(0xf, bus->se + SE_DMA_TX_EN_CLR);
        writel(bus->irq_tx, bus->se + SE_DMA_TX_EN_SET);
        writel(0xfff, bus->se + SE_DMA_RX_EN_CLR);
        writel(bus->irq_rx, bus->se + SE_DMA_RX_EN_SET);
        for (unsigned i = 0; i < ARRAY_SIZE(se_registers); i++)
            writel(bus->se_saved[i], bus->se + se_registers[i]);
        bus->se_owned = false;
    }
    if (bus->rcg_changed) {
        volatile uint8_t *rcg = bus->se_clock + GCC_RCG;
        writel(bus->rcg_saved, rcg + 4);
        rc = update_rcg(rcg);
        if (rc)
            return rc;
    }
    rc = surface_clock_put(&bus->clocks);
    if (rc) return rc;
    *handle = NULL;
    kfree(bus);
    return 0;
}

static struct gpi_element *ring_element(const struct surface_qspi *bus, unsigned ring, unsigned index)
{
    struct gpi_element *base = (void *)((uint8_t *)bus->rings.base + ring_offsets[ring]);
    return base + index;
}

static uint32_t ring_address(const struct surface_qspi *bus, unsigned ring, unsigned index)
{
    return bus->rings.pa + ring_offsets[ring] + index * GPI_DESCRIPTOR_BYTES;
}

static unsigned queue_tre(struct surface_qspi *bus, unsigned channel, struct gpi_element tre)
{
    unsigned index = bus->tail[channel];
    struct gpi_element *element = ring_element(bus, channel, index);
    *element = tre;
    dma_sync_for_device(element, sizeof(*element));
    bus->tail[channel] = (index + 1U) % GPI_CHANNEL_COUNT;
    return index;
}

static int wait_transfer(struct surface_qspi *bus, unsigned tx, unsigned rx,
                         size_t tx_size, size_t rx_size)
{
    unsigned pending = rx_size ? 3U : 1U;
    uint32_t event_base = ring_address(bus, 2, 0);
    uint64_t start = timer_get_ticks();
    do {
        uint32_t rp = readl(bus->gpi + GPI_EVENT + 0x10) - event_base;
        if (rp >= GPI_EVENT_BYTES || rp % GPI_DESCRIPTOR_BYTES ||
            (readl(bus->gpi + GPI_GLOBAL_STATUS) & 1U))
            return -EIO;
        unsigned end = rp / GPI_DESCRIPTOR_BYTES;
        while (bus->tail[2] != end) {
            unsigned index = bus->tail[2];
            struct gpi_element *element = ring_element(bus, 2, index);
            dma_sync_for_cpu(element, sizeof(*element));
            struct gpi_element ev = *element;
            bus->tail[2] = (index + 1U) % GPI_EVENT_COUNT;
            writel(ring_address(bus, 2, index), bus->gpi + GPI_EVENT_DB);
            unsigned type = (ev.le[3] >> 16) & 0xffU, chan = ev.le[3] >> 24;
            if (type == 0x31 || type == 0xff)
                continue; /* QUP notification or canceled event. */
            unsigned code = ev.le[2] >> 24;
            if (chan > 1 || !(pending & BIT(chan)) || (code != 1U && code != 2U))
                return -EIO;
            if (type == 0x22) {
                unsigned wanted = chan ? rx : tx;
                if (ev.le[0] != ring_address(bus, chan, wanted) || ev.le[1] ||
                    (ev.le[2] & 0xffffffU) != (chan ? rx_size : tx_size))
                    return -EIO;
            } else if (type != 0x30 || chan || ((ev.le[2] >> 8) & 0xffffU) != tx ||
                       (ev.le[2] & 15U) != tx_size) {
                return -EIO;
            }
            pending &= ~BIT(chan);
        }
        writel(1, bus->gpi + GPI_IEOB_CLEAR);
        if (!pending)
            return 0;
        arch_cpu_relax();
    } while (timer_get_ticks() - start < MS_TO_TICKS(QSPI_TIMEOUT_MS));
    return -ETIMEDOUT;
}

int surface_qspi_transfer(struct surface_qspi *bus, bool read, uint8_t opcode,
                          uint32_t address, unsigned dummy, void *data, size_t size)
{
    if (bus->broken)
        return -EOPNOTSUPP;
    if (!size || size > QSPI_MAX_DATA || address > 0xffffffU || dummy > 255U ||
        (!read && dummy))
        return -EINVAL;
    uint8_t *rx = bus->payload.base;
    uint8_t *tx = rx + QSPI_MAX_DATA;
    uint32_t rx_pa = bus->payload.pa, tx_pa = rx_pa + QSPI_MAX_DATA;
    size_t tx_size = QSPI_CMD_BYTES + (read ? 0 : size);
    tx[0] = opcode;
    tx[1] = address >> 16;
    tx[2] = address >> 8;
    tx[3] = address;
    if (!read)
        memcpy(tx + QSPI_CMD_BYTES, data, size);
    if (read)
        dma_sync_for_device(rx, size);
    unsigned rx_index = 0;
    if (read)
        rx_index = queue_tre(bus, 1, (struct gpi_element){{rx_pa, 0, size, TRE_DMA | TRE_IEOT}});
    queue_tre(bus, 0, (struct gpi_element){{
        4U | BIT(24) | BIT(25) | (dummy << 14), 0, (bus->clk_source << 16) | 1U,
        TRE_CONFIG | TRE_CHAIN,
    }});
    queue_tre(bus, 0, (struct gpi_element){{
        BIT(29) | (read ? 7U : 1U), 0, read ? size : 0,
        TRE_GO | TRE_CHAIN | (read ? TRE_LINK : 0),
    }});
    struct gpi_element tre = {{tx_pa, 0, tx_size, TRE_DMA | TRE_IEOT}};
    if (tx_size <= 8) {
        tre.le[0] = tre.le[1] = 0;
        memcpy(tre.le, tx, tx_size);
        tre.le[3] = TRE_IMMEDIATE | TRE_IEOT;
    } else {
        dma_sync_for_device(tx, tx_size);
    }
    unsigned tx_index = queue_tre(bus, 0, tre);
    if (read)
        writel(ring_address(bus, 1, bus->tail[1]), bus->gpi + GPI_CH_DB(1));
    writel(ring_address(bus, 0, bus->tail[0]), bus->gpi + GPI_CH_DB(0));
    int rc = wait_transfer(bus, tx_index, rx_index, tx_size, read ? size : 0);
    if (rc) {
        kwarn("[SURFACE-QSPI] op %#x/%#x failed (%d): SE=%#x GPI=%#x\n",
              opcode, address, rc, readl(bus->se + SE_STATUS), readl(bus->gpi + GPI_ERROR_LOG));
        surface_smmu_report_fault(&bus->rings.route);
        surface_smmu_report_fault(&bus->payload.route);
        bus->broken = true;
        (void)stop_gpi(bus);
        return rc;
    }
    if (read) {
        dma_sync_for_cpu(rx, size);
        memcpy(data, rx, size);
    }
    return 0;
}
#endif
