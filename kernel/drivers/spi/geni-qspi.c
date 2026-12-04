/* Qualcomm GENI protocol 9 with GPI transfer and event rings. */
#include "geni-qspi.h"
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/core/driver_hwapi.h"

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

/* GPI instances relative to the sm6350-compatible EE window. */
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

_Static_assert(ARRAY_SIZE(se_registers) == ARRAY_SIZE(((struct geni_spi *)0)->se_saved),
               "saved GENI register count");

size_t geni_spi_ring_bytes(void) { return GPI_RINGS_BYTES; }
size_t geni_spi_payload_bytes(void) { return QSPI_PAYLOAD_BYTES; }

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

int geni_spi_setup(struct geni_spi *bus)
{
    volatile uint8_t *se = bus->se;
    unsigned version = readl(bus->qup + 4);
    unsigned revision = readl(se + SE_FW_REVISION);
    unsigned major = version >> 28, minor = (version >> 16) & 0xfffU;
    unsigned depth = (readl(se + SE_FIFO_PARAM) >> 16) &
                     (major > 3 || (major == 3 && minor >= 10) ? 0xffU : 0x3fU);
    if (((revision >> 8) & 0xffU) != 9 || depth < 3) {
        klog_event(KLOG_WARN, "SURFACE-QSPI", "firmware: QUP=%#x SE=%#x TX FIFO depth=%u\n",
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

void geni_spi_enable_events(struct geni_spi *bus)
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

static int gpi_command(struct geni_spi *bus, unsigned chan, unsigned cmd, unsigned state)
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

static void ring_setup(struct geni_spi *bus, unsigned i)
{
    bool event = i == 2;
    unsigned ctx = event ? GPI_EVENT : GPI_CH(i);
    unsigned db = event ? GPI_EVENT_DB : GPI_CH_DB(i);
    uint32_t pa = bus->rings.dma_addr + ring_offsets[i];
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
        writel(((i ^ 1U) << 16) | (9U << 4) | bus->se_index, g + ctx + 0x60);
        for (unsigned reg = 0x64; reg <= 0x6c; reg += 4)
            writel(0, g + ctx + reg);
    }
}

int geni_spi_select_gpi(struct geni_spi *bus, uint32_t allowed)
{
    for (unsigned i = 0; i < 32; i++) {
        if (!(allowed & BIT(i)))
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

int geni_spi_start_gpi(struct geni_spi *bus)
{
    /* Channel doorbells and transfer descriptors use 32-bit DMA addresses. */
    if (!bus->rings.base || !bus->payload.base ||
        bus->rings.dma_addr > 0xffffffffULL - (GPI_RINGS_BYTES - 1) ||
        bus->payload.dma_addr > 0xffffffffULL - (QSPI_PAYLOAD_BYTES - 1))
        return -ERANGE;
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
    writel(bus->rings.dma_addr + GPI_RINGS_BYTES - GPI_DESCRIPTOR_BYTES, g + GPI_EVENT_DB);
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

int geni_spi_stop_gpi(struct geni_spi *bus)
{
    if (!bus->gpi_owned)
        return 0;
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

void geni_spi_restore(struct geni_spi *bus)
{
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
}

static struct gpi_element *ring_element(const struct geni_spi *bus, unsigned ring, unsigned index)
{
    struct gpi_element *base = (void *)((uint8_t *)bus->rings.base + ring_offsets[ring]);
    return base + index;
}

static uint32_t ring_address(const struct geni_spi *bus, unsigned ring, unsigned index)
{
    return bus->rings.dma_addr + ring_offsets[ring] + index * GPI_DESCRIPTOR_BYTES;
}

static unsigned queue_tre(struct geni_spi *bus, unsigned channel, struct gpi_element tre)
{
    unsigned index = bus->tail[channel];
    struct gpi_element *element = ring_element(bus, channel, index);
    *element = tre;
    dma_sync_for_device(element, sizeof(*element));
    bus->tail[channel] = (index + 1U) % GPI_CHANNEL_COUNT;
    return index;
}

static int wait_transfer(struct geni_spi *bus, unsigned tx, unsigned rx,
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

int geni_spi_transfer(struct geni_spi *bus, bool read, uint8_t opcode,
                          uint32_t address, unsigned dummy, void *data, size_t size)
{
    if (bus->broken)
        return -EOPNOTSUPP;
    if (!size || size > QSPI_MAX_DATA || address > 0xffffffU || dummy > 255U ||
        (!read && dummy))
        return -EINVAL;
    uint8_t *rx = bus->payload.base;
    uint8_t *tx = rx + QSPI_MAX_DATA;
    uint32_t rx_pa = bus->payload.dma_addr, tx_pa = rx_pa + QSPI_MAX_DATA;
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
        bus->broken = true;
        return rc;
    }
    if (read) {
        dma_sync_for_cpu(rx, size);
        memcpy(data, rx, size);
    }
    return 0;
}
