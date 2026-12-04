/* Romulus13 QUP1 SE0 I2C. Register definitions and FIFO transfer sequence
 * follow Linux i2c-qcom-geni.c and qcom-geni-se.c. */
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/i2c/i2c.h"
#include "mm/slab.h"
#include "surface_clocks.h"
#include "drivers/i2c/geni-i2c.h"

#define GCC_CLOCK_OFF (1U << 31)
#define GCC_QUP1_VOTES (7U << 20)
#define GCC_RCG 0x0c
#define GCC_RCG_UPDATE 1U
#define RCG_CFG_MASK ((1U << 20) | (3U << 12) | (7U << 8) | 31U)
#define TLMM_PIN_STRIDE 0x1000
#define TLMM_OUTPUT_ENABLE (1U << 9)
#define TLMM_OUTPUT_HIGH 2U
#define TLMM_I2C_PULLUP (1U << 13)
#define TLMM_PIN_CONFIG (TLMM_I2C_PULLUP | TLMM_OUTPUT_ENABLE | 0x1ffU)

struct romulus_i2c {
    struct geni_i2c engine;
    volatile uint8_t *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    volatile uint8_t *pins, *reset, *attention;
    bool configured;
    uint32_t rcg_saved;
    bool rcg_changed;
    uint32_t pins_saved[2], reset_saved[2], attention_saved;
};

static int wait_mask(volatile uint8_t *reg, uint32_t mask, uint32_t value,
                     unsigned milliseconds) {
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(milliseconds);
    do {
        if ((readl(reg) & mask) == value)
            return 0;
        arch_cpu_relax();
    } while (timer_get_ticks() < deadline);
    return -ETIMEDOUT;
}

static int clock_update(volatile uint8_t *rcg) {
    writel(readl(rcg) | GCC_RCG_UPDATE, rcg);
    return wait_mask(rcg, GCC_RCG_UPDATE, 0, 5);
}

static int select_xo(struct romulus_i2c *bus) {
    volatile uint8_t *rcg = bus->se_clock + GCC_RCG;
    if (readl(rcg + 0x14) & 1U) {
        for (unsigned level = 0; level < 8; level++) {
            uint32_t cfg = readl(rcg + 0x1c + level * 4);
            if ((cfg & RCG_CFG_MASK) <= 1) {
                geni_i2c_select_clock(&bus->engine, level);
                return 0;
            }
        }
        return -EOPNOTSUPP;
    }
    bus->rcg_saved = readl(rcg + 4);
    bus->rcg_changed = true;
    writel((bus->rcg_saved & ~RCG_CFG_MASK) | 1U, rcg + 4);
    int rc = clock_update(rcg);
    if (!rc)
        geni_i2c_select_clock(&bus->engine, 0);
    return rc;
}

static int setup(struct romulus_i2c *bus) {
    int voted = surface_clock_vote(&bus->clocks, 8, GCC_QUP1_VOTES, true);
    if (voted) return voted;
    if (wait_mask(bus->ahb_clock, GCC_CLOCK_OFF, 0, 5) ||
        wait_mask(bus->ahb_clock + 4, GCC_CLOCK_OFF, 0, 5) ||
        wait_mask(bus->se_clock, GCC_CLOCK_OFF, 0, 5))
        return -ETIMEDOUT;

    int rc = geni_i2c_claim(&bus->engine);
    if (rc)
        return rc;
    rc = select_xo(bus);
    if (rc)
        return rc;

    geni_i2c_start_400khz(&bus->engine);
    for (unsigned i = 0; i < 2; i++) {
        volatile uint8_t *pin = bus->pins + i * TLMM_PIN_STRIDE;
        bus->pins_saved[i] = readl(pin);
        writel((bus->pins_saved[i] & ~TLMM_PIN_CONFIG) | TLMM_I2C_PULLUP |
               (1U << 2) | 3U, pin);
    }
    bus->attention_saved = readl(bus->attention);
    writel((bus->attention_saved & ~TLMM_PIN_CONFIG) | 3U, bus->attention);
    bus->reset_saved[0] = readl(bus->reset);
    bus->reset_saved[1] = readl(bus->reset + 4);
    writel(bus->reset_saved[1] & ~TLMM_OUTPUT_HIGH, bus->reset + 4);
    writel((bus->reset_saved[0] & ~TLMM_PIN_CONFIG) | TLMM_OUTPUT_ENABLE, bus->reset);
    mdelay(10);
    writel(bus->reset_saved[1] | TLMM_OUTPUT_HIGH, bus->reset + 4);
    mdelay(60);
    bus->configured = true;
    return 0;
}

static int geni_stop(void *context) {
    struct romulus_i2c *bus = context;
    int stop = geni_i2c_stop(&bus->engine);
    if (stop)
        return stop;
    if (bus->configured) {
        geni_i2c_clock_off(&bus->engine);
        writel(bus->reset_saved[1], bus->reset + 4);
        writel(bus->reset_saved[0], bus->reset);
        writel(bus->attention_saved, bus->attention);
        for (unsigned i = 0; i < 2; i++)
            writel(bus->pins_saved[i], bus->pins + i * TLMM_PIN_STRIDE);
        bus->configured = false;
    }
    if (bus->rcg_changed) {
        volatile uint8_t *rcg = bus->se_clock + GCC_RCG;
        writel(bus->rcg_saved, rcg + 4);
        int rc = clock_update(rcg);
        if (rc)
            return rc;
        bus->rcg_changed = false;
    }
    return surface_clock_put(&bus->clocks);
}

static void geni_release(void *context) {
    kfree(context);
}

static int geni_probe(device_t *dev) {
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct romulus_i2c *bus = kcalloc(1, sizeof(*bus));
    if (!bus)
        return -ENOMEM;
    rc = device_add_execution_action(dev, geni_stop, geni_release, bus);
    if (rc) {
        kfree(bus);
        return rc;
    }
    dev->drv_priv = bus;
    rc = surface_clock_get(dev, &bus->clocks);
    if (rc) return rc;
    bus->engine.se = device_map_mmio(dev, 0);
    bus->engine.qup = device_map_mmio(dev, 1);
    bus->se_clock = device_map_mmio(dev, 2);
    bus->ahb_clock = device_map_mmio(dev, 3);
    bus->pins = device_map_mmio(dev, 4);
    bus->reset = device_map_mmio(dev, 5);
    bus->attention = device_map_mmio(dev, 6);
    if (!bus->engine.se || !bus->engine.qup || !bus->se_clock || !bus->ahb_clock ||
        !bus->pins || !bus->reset || !bus->attention)
        return -ENXIO;
    rc = setup(bus);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-I2C", "QUP1 SE0 setup failed (%d)\n", rc);
        return rc;
    }
    rc = geni_i2c_register(&bus->engine, dev, "Surface GENI I2C");
    if (rc)
        return rc;
    klog_event(KLOG_INFO, "SURFACE-I2C", "QUP1 SE0 ready, 400 kHz FIFO\n");
    return 0;
}

static int geni_remove(device_t *dev) {
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t geni_ids[] = {
    {.id = "qcom,geni-i2c"},
    {.id = "a20,romulus13-geni-i2c"},
    {0},
};

static const driver_t geni_driver = {
    .name = "surface-geni-i2c",
    .bus = &platform_bus,
    .firmware_ids = geni_ids,
    .probe = geni_probe,
    .remove = geni_remove,
};
DRIVER_REGISTER(geni_driver);
