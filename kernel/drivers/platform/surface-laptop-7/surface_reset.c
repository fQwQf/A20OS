/* SPDX-License-Identifier: Apache-2.0
 *
 * X1E80100 PCIe4 reset bits (GCC + dedicated PCIe reset block).  Consumers
 * use the generic reset core instead of writing the GCC window directly.
 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/slab.h"
#include "drivers/reset.h"
#include "surface_reset.h"

struct reset_state {
    volatile uint8_t *base[2];
    uint32_t bytes[2];
    mutex_t lock;
};

static int reset_line(uint32_t line, unsigned *window, unsigned *offset,
                      unsigned *bit)
{
    *window = line >> 24;
    *offset = (line >> 5) & 0xffffU;
    *bit = line & 31U;
    return *window < 1 ? 0 : -EINVAL;
}

static int reset_assert(void *context, uint32_t line)
{
    struct reset_state *s = context;
    unsigned window, offset, bit;
    if (!s || reset_line(line, &window, &offset, &bit) ||
        (offset & 3U) || offset > s->bytes[window] ||
        s->bytes[window] - offset < 4)
        return -EINVAL;
    mutex_lock(&s->lock);
    uint32_t value = readl(s->base[window] + offset);
    if (value == 0xffffffffU) {
        mutex_unlock(&s->lock);
        return -EIO;
    }
    writel(value | (1U << bit), s->base[window] + offset);
    uint32_t actual = readl(s->base[window] + offset);
    mutex_unlock(&s->lock);
    return actual == 0xffffffffU || !(actual & (1U << bit)) ? -EIO : 0;
}

static int reset_deassert(void *context, uint32_t line)
{
    struct reset_state *s = context;
    unsigned window, offset, bit;
    if (!s || reset_line(line, &window, &offset, &bit) ||
        (offset & 3U) || offset > s->bytes[window] ||
        s->bytes[window] - offset < 4)
        return -EINVAL;
    mutex_lock(&s->lock);
    uint32_t value = readl(s->base[window] + offset);
    if (value == 0xffffffffU) {
        mutex_unlock(&s->lock);
        return -EIO;
    }
    writel(value & ~(1U << bit), s->base[window] + offset);
    uint32_t actual = readl(s->base[window] + offset);
    mutex_unlock(&s->lock);
    return actual == 0xffffffffU || (actual & (1U << bit)) ? -EIO : 0;
}

static int reset_status(void *context, uint32_t line, int *asserted)
{
    struct reset_state *s = context;
    unsigned window, offset, bit;
    if (!s || !asserted || reset_line(line, &window, &offset, &bit) ||
        (offset & 3U) || offset > s->bytes[window] ||
        s->bytes[window] - offset < 4)
        return -EINVAL;
    mutex_lock(&s->lock);
    uint32_t value = readl(s->base[window] + offset);
    mutex_unlock(&s->lock);
    if (value == 0xffffffffU)
        return -EIO;
    *asserted = !!(value & (1U << bit));
    return 0;
}

static const struct reset_ops reset_operations = {
    .assert = reset_assert,
    .deassert = reset_deassert,
    .status = reset_status,
};

static resource_t reset_resources[] = {
    {RES_MMIO, 0x001b3014, 0x001b3023, 0, "GCC PCIe4 resets"},
};

platform_device_t surface_pcie_resets = {
    .dev = {
        .name = "surface-pcie-resets",
        .software_id = "a20,romulus13-pcie-resets",
        .res = reset_resources,
        .res_count = ARRAY_SIZE(reset_resources),
    },
};

static void reset_release(void *context)
{
    kfree(context);
}

static int reset_probe(device_t *dev)
{
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct reset_state *s = kcalloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    mutex_init(&s->lock);
    dev->drv_priv = s;
    rc = device_add_resource_action(dev, reset_release, s);
    if (rc) {
        dev->drv_priv = NULL;
        kfree(s);
        return rc;
    }
    for (unsigned i = 0; i < 1; i++) {
        const resource_t *res = device_get_resource(dev, RES_MMIO, (int)i);
        if (!res)
            return -ENODEV;
        s->base[i] = device_map_resource(dev, res);
        s->bytes[i] = (uint32_t)(res->end - res->start + 1U);
        if (!s->base[i])
            return -ENXIO;
    }
    rc = reset_controller_register(dev, SURFACE_RESET_PROVIDER,
                                   &reset_operations, s);
    if (rc)
        return rc;
    klog_event(KLOG_INFO, "SURFACE", "PCIe reset provider registered\n");
    return 0;
}

static int reset_remove(device_t *dev)
{
    if (dev->drv_priv) {
        int rc = reset_controller_unregister(SURFACE_RESET_PROVIDER);
        if (rc)
            return rc;
    }
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t reset_ids[] = {
    {.id = "a20,romulus13-pcie-resets"}, {0},
};
static driver_t reset_driver = {
    .name = "surface-pcie-resets",
    .bus = &platform_bus,
    .firmware_ids = reset_ids,
    .probe = reset_probe,
    .remove = reset_remove,
};
DRIVER_REGISTER(reset_driver);
