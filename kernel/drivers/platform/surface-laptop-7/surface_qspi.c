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
#include "drivers/spi/geni-qspi.h"
#include "surface_clocks.h"
#include "surface_smmu.h"

#ifdef CONFIG_SURFACE_TOUCHPAD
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

struct qspi_dma {
    struct surface_smmu_route route;
    void *base;
    uint64_t pa;
    size_t size;
};

struct surface_qspi {
    struct geni_spi engine;
    volatile uint8_t *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    volatile uint8_t *gpio65, *gpio76, *attention, *reset;
    struct qspi_dma rings, payload;
    uint32_t rcg_saved;
    uint32_t pin_ctl[9], rail_data, reset_data;
    bool rcg_changed, gpio_owned;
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
                bus->engine.clk_source = i;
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

static int dma_open(struct qspi_dma *dma, device_t *dev,
                    struct surface_smmu_controller *smmu, uint16_t sid, size_t size)
{
    dma->route.log_prefix = "[SURFACE-QSPI]";
    int rc = surface_smmu_prepare(&dma->route, dev, smmu, sid);
    if (rc)
        return rc;
    if (dma->route.dma.base) {
        if (size > XHCI_PLATFORM_DMA_BYTES)
            return -ENOSPC;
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

int surface_qspi_open(device_t *dev, struct surface_qspi **out)
{
    struct surface_qspi *bus = kcalloc(1, sizeof(*bus));
    if (!bus)
        return -ENOMEM;
    *out = bus;
    bus->engine.se_index = 3; /* QUP2 SE3 */
    int clock_status = surface_clock_get(dev, &bus->clocks);
    if (clock_status) return clock_status;
    volatile uint8_t **const maps[] = {
        [SURFACE_QSPI_SE] = &bus->engine.se, [SURFACE_QSPI_QUP] = &bus->engine.qup,
        [SURFACE_QSPI_GPI] = &bus->engine.gp_regs, [SURFACE_QSPI_SE_CLOCK] = &bus->se_clock,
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
        rc = geni_spi_setup(&bus->engine);
    }
    if (!rc) {
        stage = "GPI instance selection";
        rc = geni_spi_select_gpi(&bus->engine, GPI_APPS_MASK);
    }
    if (!rc) {
        stage = "GPI DMA stream 0x436";
        rc = dma_open(&bus->rings, dev, smmu, 0x436, geni_spi_ring_bytes());
    }
    if (!rc) {
        stage = "QUP DMA stream 0x423";
        rc = dma_open(&bus->payload, dev, smmu, 0x423, geni_spi_payload_bytes());
    }
    if (!rc) {
        stage = "GPI channel start";
        bus->engine.rings = (struct geni_spi_dma){bus->rings.base, bus->rings.pa};
        bus->engine.payload = (struct geni_spi_dma){bus->payload.base, bus->payload.pa};
        rc = geni_spi_start_gpi(&bus->engine);
    }
    if (!rc) {
        stage = "touchpad GPIO";
        geni_spi_enable_events(&bus->engine);
        rc = configure_pins(bus);
    }
    if (rc)
        kwarn("[SURFACE-QSPI] %s failed (%d)\n", stage, rc);
    else
        kinfo("[SURFACE-QSPI] QUP2 SE3, GPII %u, clock source %u\n",
              bus->engine.gpi_index, bus->engine.clk_source);
    return rc;
}

int surface_qspi_close(struct surface_qspi **handle)
{
    struct surface_qspi *bus = *handle;
    if (!bus)
        return 0;
    int rc = geni_spi_stop_gpi(&bus->engine);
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
    geni_spi_restore(&bus->engine);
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

int surface_qspi_transfer(struct surface_qspi *bus, bool read, uint8_t opcode,
                          uint32_t address, unsigned dummy, void *data, size_t size)
{
    bool was_broken = bus->engine.broken;
    int rc = geni_spi_transfer(&bus->engine, read, opcode, address, dummy, data, size);
    if (!was_broken && bus->engine.broken) {
        surface_smmu_report_fault(&bus->rings.route);
        surface_smmu_report_fault(&bus->payload.route);
        (void)geni_spi_stop_gpi(&bus->engine);
    }
    return rc;
}
#endif
