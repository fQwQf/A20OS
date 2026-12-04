/* SPDX-License-Identifier: Apache-2.0
 *
 * X1E80100 GCC clock gates and GPLL0 observation.
 *
 * Consumers no longer receive a Surface-private endpoint or raw register
 * pointers.  This driver registers numbered lines with the generic clk core;
 * modules hold opaque clk handles and only name the line they need.
 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/string.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/slab.h"
#include "drivers/clk.h"
#include "surface_clocks.h"

#define CLOCK_WINDOWS 5U

struct clock_state {
    volatile uint8_t *base[CLOCK_WINDOWS];
    uint32_t bytes[CLOCK_WINDOWS];
    mutex_t lock;
    uint32_t initial[SURFACE_CLOCK_REGISTERS];
    uint16_t users[SURFACE_CLOCK_REGISTERS][32];
};

static const unsigned offsets[SURFACE_CLOCK_REGISTERS] = {
    0, 8, 0x10, 0x20, 0x28, 0x30,
};
static const uint32_t masks[SURFACE_CLOCK_REGISTERS] = {
    1U << 22, 0x7fU | (7U << 20), 0x87U | (1U << 27),
    (1U << 6) | (1U << 7) | (1U << 12), 1U << 22, 1U,
};

static int clock_index(unsigned offset)
{
    for (unsigned i = 0; i < SURFACE_CLOCK_REGISTERS; i++)
        if (offsets[i] == offset)
            return (int)i;
    return -1;
}

static int clock_window(uint32_t line, unsigned *window, unsigned *offset,
                        unsigned *bit)
{
    *window = line >> 24;
    *offset = (line >> 5) & 0xffffU;
    *bit = line & 31U;
    if (*window >= CLOCK_WINDOWS && *window != SURFACE_CLK_WINDOW_PLL)
        return -EINVAL;
    return 0;
}

static int clock_read(void *context, uint32_t line, uint32_t *value)
{
    struct clock_state *s = context;
    unsigned window, offset, bit;
    if (!s || !value || clock_window(line, &window, &offset, &bit))
        return -EINVAL;
    static const unsigned window_index[4] = {0, 2, 3, 4};
    volatile uint8_t *base;
    uint32_t bytes;
    if (window == SURFACE_CLK_WINDOW_PLL) {
        base = s->base[1];               /* GPLL0 status window */
        bytes = s->bytes[1];
    } else {
        unsigned index = window_index[window & 3U];
        base = s->base[index];
        bytes = s->bytes[index];
    }
    if (!base || (offset & 3U) || offset > bytes || bytes - offset < 4)
        return -EINVAL;
    mutex_lock(&s->lock);
    uint32_t v = readl(base + offset);
    mutex_unlock(&s->lock);
    if (v == 0xffffffffU)
        return -EIO;
    *value = v;
    return 0;
}

static int clock_enable(void *context, uint32_t line)
{
    struct clock_state *s = context;
    unsigned window, offset, bit;
    if (!s || clock_window(line, &window, &offset, &bit) ||
        window != SURFACE_CLK_WINDOW_SHARED)
        return -EOPNOTSUPP;
    int n = clock_index(offset);
    if (n < 0 || !(masks[n] & (1U << bit)))
        return -EINVAL;
    mutex_lock(&s->lock);
    if (s->users[n][bit] == 0xffffU) {
        mutex_unlock(&s->lock);
        return -EOVERFLOW;
    }
    uint32_t current = readl(s->base[0] + offset);
    if (current == 0xffffffffU) {
        mutex_unlock(&s->lock);
        return -EIO;
    }
    s->users[n][bit]++;
    uint32_t wanted = current | (1U << bit);
    writel(wanted, s->base[0] + offset);
    uint32_t actual = readl(s->base[0] + offset);
    int ret = 0;
    if (actual == 0xffffffffU || (actual & (1U << bit)) != (wanted & (1U << bit)))
        ret = -EIO;
    mutex_unlock(&s->lock);
    return ret;
}

static int clock_disable(void *context, uint32_t line)
{
    struct clock_state *s = context;
    unsigned window, offset, bit;
    if (!s || clock_window(line, &window, &offset, &bit) ||
        window != SURFACE_CLK_WINDOW_SHARED)
        return -EOPNOTSUPP;
    int n = clock_index(offset);
    if (n < 0 || !(masks[n] & (1U << bit)))
        return -EINVAL;
    mutex_lock(&s->lock);
    if (!s->users[n][bit]) {
        mutex_unlock(&s->lock);
        return -EIO;
    }
    if (s->users[n][bit] == 1 && !(s->initial[n] & (1U << bit))) {
        uint32_t current = readl(s->base[0] + offset);
        if (current == 0xffffffffU) {
            mutex_unlock(&s->lock);
            return -EIO;
        }
        writel(current & ~(1U << bit), s->base[0] + offset);
        uint32_t actual = readl(s->base[0] + offset);
        if (actual == 0xffffffffU || (actual & (1U << bit))) {
            mutex_unlock(&s->lock);
            return -EIO;
        }
    }
    s->users[n][bit]--;
    mutex_unlock(&s->lock);
    return 0;
}

static const struct clk_ops clock_operations = {
    .enable = clock_enable,
    .disable = clock_disable,
    .read = clock_read,
};

static resource_t resources[CLOCK_WINDOWS] = {
    {RES_MMIO, 0x00152000, 0x00152033, 0, "Shared GCC vote registers"},
    {RES_MMIO, 0x00100000, 0x0010001b, 0, "Shared GPLL0 status"},
    {RES_MMIO, 0x00117000, 0x00117fff, 0, "USB A GCC branch status"},
    {RES_MMIO, 0x00139000, 0x00139fff, 0, "USB C0 GCC branch status"},
    {RES_MMIO, 0x001a1000, 0x001a1fff, 0, "USB C1 GCC branch status"},
};

platform_device_t surface_clocks = {
    .dev = {
        .name = "surface-clocks",
        /* Mainline hamoa/x1e80100 compatible; the a20 id remains an alias
         * for existing ACPI-only fallback trees. */
        .software_id = "qcom,x1e80100-gcc",
        .res = resources,
        .res_count = ARRAY_SIZE(resources),
    },
};

static void clock_release(void *context)
{
    kfree(context);
}

static int clock_probe(device_t *dev)
{
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct clock_state *s = kcalloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    mutex_init(&s->lock);
    dev->drv_priv = s;
    rc = device_add_resource_action(dev, clock_release, s);
    if (rc) {
        dev->drv_priv = NULL;
        kfree(s);
        return rc;
    }
    for (unsigned i = 0; i < CLOCK_WINDOWS; i++) {
        const resource_t *res = device_get_resource(dev, RES_MMIO, (int)i);
        if (!res)
            return -ENODEV;
        s->base[i] = device_map_resource(dev, res);
        s->bytes[i] = (uint32_t)(res->end - res->start + 1U);
        if (!s->base[i])
            return -ENXIO;
    }
    for (unsigned i = 0; i < SURFACE_CLOCK_REGISTERS; i++) {
        s->initial[i] = readl(s->base[0] + offsets[i]);
        if (s->initial[i] == 0xffffffffU)
            return -ENODEV;
    }
    rc = clk_provider_register(dev, SURFACE_CLK_PROVIDER, &clock_operations, s);
    if (rc)
        return rc;
    klog_event(KLOG_INFO, "SURFACE", "GCC clock provider registered\n");
    return 0;
}

static int clock_remove(device_t *dev)
{
    struct clock_state *s = dev->drv_priv;
    if (s) {
        int rc = clk_provider_unregister(SURFACE_CLK_PROVIDER);
        if (rc)
            return rc;
    }
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t clock_ids[] = {
    {.id = "qcom,x1e80100-gcc"},
    {.id = "a20,romulus13-gcc"},
    {0},
};
static driver_t clock_driver = {
    .name = "surface-clocks",
    .bus = &platform_bus,
    .firmware_ids = clock_ids,
    .probe = clock_probe,
    .remove = clock_remove,
};
DRIVER_REGISTER(clock_driver);
