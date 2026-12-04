/* Romulus13 QUP2 SE3, protocol 9. Register ordering follows Linux's
 * spi-geni-qcom.c, qcom-geni-se.c and dma/qcom/gpi.c. */
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/gpio.h"
#include "drivers/iommu.h"
#include "drivers/pinctrl.h"
#include "mm/slab.h"
#include "surface_qspi.h"
#include "drivers/spi/geni-qspi.h"
#include "surface_clocks.h"
#include "surface_pinctrl.h"
#include "surface_smmu.h"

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
    struct iommu_stream_domain *iommu;
    void *base;
    uint64_t pa;
    size_t size;
    bool provider_dma;
};

struct surface_qspi {
    struct geni_spi engine;
    volatile uint8_t *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    struct pinctrl *pinctrl;
    struct gpio_desc *gpio[9];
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

static unsigned pin_number(unsigned i)
{
    static const unsigned pins[] = {65, 66, 67, 76, 77, 78, 79, 3, 120};
    return pins[i];
}

static int set_gpio(struct surface_qspi *bus, unsigned i, bool high)
{
    return gpio_set_value(bus->gpio[i], high);
}

static void release_pins(struct surface_qspi *bus)
{
    for (unsigned i = 0; i < ARRAY_SIZE(bus->gpio); i++) {
        if (bus->gpio[i]) {
            (void)gpio_put(bus->gpio[i]);
            bus->gpio[i] = NULL;
        }
    }
    if (bus->pinctrl) {
        (void)pinctrl_put(bus->pinctrl);
        bus->pinctrl = NULL;
    }
}

static int acquire_pins(struct surface_qspi *bus, device_t *dev)
{
    int rc = pinctrl_get(dev, SURFACE_PINCTRL_PROVIDER, &bus->pinctrl);
    if (rc)
        return rc;
    for (unsigned i = 0; i < ARRAY_SIZE(bus->gpio); i++) {
        rc = gpio_get(dev, SURFACE_GPIO_PROVIDER, pin_number(i), &bus->gpio[i]);
        if (rc) {
            release_pins(bus);
            return rc;
        }
    }
    return 0;
}

static int configure_pins(struct surface_qspi *bus)
{
    for (unsigned i = 0; i < ARRAY_SIZE(bus->pin_ctl); i++) {
        int rc = pinctrl_pin_read(bus->pinctrl, pin_number(i),
                                  &bus->pin_ctl[i]);
        if (rc)
            return rc;
        if (bus->pin_ctl[i] == 0xffffffffU)
            return -ENODEV;
    }
    int value;
    int rc = gpio_get_output(bus->gpio[0], &value);
    if (rc)
        return rc;
    bus->rail_data = value ? GPIO_OUT : 0;
    rc = gpio_get_output(bus->gpio[8], &value);
    if (rc)
        return rc;
    bus->reset_data = value ? GPIO_OUT : 0;
    bus->gpio_owned = true;
    rc = set_gpio(bus, 8, false);
    if (!rc)
        rc = pinctrl_pin_write(bus->pinctrl, pin_number(8),
                               (bus->pin_ctl[8] & ~GPIO_CTL_MASK) |
                                   GPIO_OE | (7U << 6));
    for (unsigned i = 1; !rc && i < 7; i++)
        rc = pinctrl_pin_write(bus->pinctrl, pin_number(i),
                               (bus->pin_ctl[i] & ~GPIO_CTL_MASK) |
                                   (2U << 6) | ((i < 3 ? 2U : 1U) << 2));
    if (!rc)
        rc = pinctrl_pin_write(bus->pinctrl, pin_number(7),
                               (bus->pin_ctl[7] & ~GPIO_CTL_MASK) | 3U);
    return rc;
}

void surface_qspi_power_on(struct surface_qspi *bus)
{
    int rc = set_gpio(bus, 0, true);
    if (!rc)
        rc = pinctrl_pin_write(bus->pinctrl, pin_number(0),
                               (bus->pin_ctl[0] & ~GPIO_CTL_MASK) | GPIO_OE |
                                   (bus->pin_ctl[0] & (7U << 6)));
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-QSPI", "power GPIO update failed (%d)\n", rc);
}

bool surface_qspi_attention(const struct surface_qspi *bus)
{
    int value = 0;
    return gpio_get_value(bus->gpio[7], &value) == 0 && !value;
}

void surface_qspi_reset(struct surface_qspi *bus, bool asserted)
{
    int rc = set_gpio(bus, 8, !asserted);
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-QSPI", "reset GPIO update failed (%d)\n", rc);
}

static int dma_open(struct qspi_dma *dma, device_t *dev, uint16_t sid,
                    size_t size)
{
    int rc = iommu_stream_attach(dev, SURFACE_SMMU_PROVIDER, sid, 0,
                                 &dma->iommu);
    if (rc)
        return rc;
    void *dma_base = NULL;
    void *dma_handle = NULL;
    uint64_t address = 0;
    size_t provider_size = 0;
    rc = iommu_stream_dma_info(dma->iommu, &dma_base, &dma_handle, &address,
                               &provider_size);
    (void)dma_handle;
    if (rc == 0 && dma_base) {
        if (size > provider_size)
            return -ENOSPC;
        dma->pa = address;
        dma->base = dma_base;
        dma->provider_dma = true;
        rc = iommu_stream_activate(dma->iommu);
        if (!rc)
            return 0;
    } else if (rc != -ENODEV) {
        return rc;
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
    int rc = dma->iommu ? iommu_stream_detach(dma->iommu) : 0;
    if (rc)
        return rc;
    dma->iommu = NULL;
    if (!dma->provider_dma && dma->size && dma->base)
        dma_free_coherent_aligned(dma->base, dma->size, dma->pa);
    dma->base = NULL;
    dma->provider_dma = false;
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
    };
    for (unsigned i = 0; i < ARRAY_SIZE(maps); i++) {
        const resource_t *resource = device_get_resource(dev, RES_MMIO, i);
        void *address;
        int rc = device_map_resource_exclusive(dev, resource, &address);
        if (rc) {
            klog_event(KLOG_WARN, "SURFACE-QSPI", "MMIO %s unavailable (%d)\n",
                       resource && resource->name ? resource->name : "resource", rc);
            return rc;
        }
        *maps[i] = address;
    }
    int rc = acquire_pins(bus, dev);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-QSPI", "pin provider unavailable (%d)\n", rc);
        return rc;
    }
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
        rc = dma_open(&bus->rings, dev, 0x436, geni_spi_ring_bytes());
    }
    if (!rc) {
        stage = "QUP DMA stream 0x423";
        rc = dma_open(&bus->payload, dev, 0x423, geni_spi_payload_bytes());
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
        klog_event(KLOG_WARN, "SURFACE-QSPI", "%s failed (%d)\n", stage, rc);
    else
        klog_event(KLOG_INFO, "SURFACE-QSPI", "QUP2 SE3, GPII %u, clock source %u\n",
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
        klog_event(KLOG_WARN, "SURFACE-QSPI", "quiesce failed (%d); retaining DMA storage\n", rc);
        return rc;
    }
    if (bus->gpio_owned) {
        surface_qspi_reset(bus, true);
        for (unsigned i = 1; i < 8; i++)
            (void)pinctrl_pin_write(bus->pinctrl, pin_number(i),
                                    bus->pin_ctl[i]);
        (void)set_gpio(bus, 0, (bus->rail_data & GPIO_OUT) != 0);
        (void)pinctrl_pin_write(bus->pinctrl, pin_number(0), bus->pin_ctl[0]);
        (void)set_gpio(bus, 8, (bus->reset_data & GPIO_OUT) != 0);
        (void)pinctrl_pin_write(bus->pinctrl, pin_number(8), bus->pin_ctl[8]);
        bus->gpio_owned = false;
    }
    release_pins(bus);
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
        struct iommu_fault fault;
        (void)iommu_stream_fault_poll(bus->rings.iommu, &fault);
        (void)iommu_stream_fault_poll(bus->payload.iommu, &fault);
        (void)geni_spi_stop_gpi(&bus->engine);
    }
    return rc;
}
