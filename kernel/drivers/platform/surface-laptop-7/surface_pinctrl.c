/* SPDX-License-Identifier: Apache-2.0
 *
 * X1E80100 TLMM pin controller and GPIO provider.
 *
 * Pin numbers are TLMM line numbers; the controller owns the register window.
 * Consumers use pinctrl_pin_read/update for pad/mux configuration and
 * gpio_get/set for the input sample and output latch.
 */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/slab.h"
#include "drivers/gpio.h"
#include "drivers/pinctrl.h"
#include "surface_pinctrl.h"

#define TLMM_GPIO_STRIDE 0x1000U
#define TLMM_GPIO_IN     1U
#define TLMM_GPIO_OUT    2U
#define TLMM_GPIO_OE     (1U << 9)

struct tlmm_range {
    uint32_t first, last;
    volatile uint8_t *base;
};

struct tlmm_state {
    struct tlmm_range ranges[5];
    unsigned count;
};

static int tlmm_pin_reg(struct tlmm_state *s, uint32_t pin,
                        volatile uint8_t **reg)
{
    if (!s)
        return -EINVAL;
    for (unsigned i = 0; i < s->count; i++) {
        const struct tlmm_range *range = &s->ranges[i];
        if (pin >= range->first && pin <= range->last) {
            *reg = range->base +
                   (uint64_t)(pin - range->first) * TLMM_GPIO_STRIDE;
            return 0;
        }
    }
    return -EINVAL;
}

static int tlmm_pin_read(void *context, uint32_t pin, uint32_t *value)
{
    struct tlmm_state *s = context;
    volatile uint8_t *reg;
    if (!value)
        return -EINVAL;
    int ret = tlmm_pin_reg(s, pin, &reg);
    if (ret)
        return ret;
    uint32_t v = readl(reg);
    if (v == 0xffffffffU)
        return -EIO;
    *value = v;
    return 0;
}

static int tlmm_pin_write(void *context, uint32_t pin, uint32_t value)
{
    struct tlmm_state *s = context;
    volatile uint8_t *reg;
    int ret = tlmm_pin_reg(s, pin, &reg);
    if (ret)
        return ret;
    writel(value, reg);
    return readl(reg) == 0xffffffffU ? -EIO : 0;
}

static int tlmm_gpio_get(void *context, uint32_t line)
{
    struct tlmm_state *s = context;
    volatile uint8_t *reg;
    if (tlmm_pin_reg(s, line, &reg))
        return -EINVAL;
    uint32_t value = readl(reg + 4);
    return value == 0xffffffffU ? -EIO : !!(value & TLMM_GPIO_IN);
}

static int tlmm_gpio_get_output(void *context, uint32_t line)
{
    struct tlmm_state *s = context;
    volatile uint8_t *reg;
    if (tlmm_pin_reg(s, line, &reg))
        return -EINVAL;
    uint32_t value = readl(reg + 4);
    return value == 0xffffffffU ? -EIO : !!(value & TLMM_GPIO_OUT);
}

static int tlmm_gpio_set(void *context, uint32_t line, int high)
{
    struct tlmm_state *s = context;
    volatile uint8_t *reg;
    if (tlmm_pin_reg(s, line, &reg))
        return -EINVAL;
    writel(high ? TLMM_GPIO_OUT : 0, reg + 4);
    return readl(reg + 4) == 0xffffffffU ? -EIO : 0;
}

static int tlmm_gpio_direction(void *context, uint32_t line, int input)
{
    struct tlmm_state *s = context;
    volatile uint8_t *reg;
    if (tlmm_pin_reg(s, line, &reg))
        return -EINVAL;
    uint32_t value = readl(reg);
    if (value == 0xffffffffU)
        return -EIO;
    value = input ? value & ~TLMM_GPIO_OE : value | TLMM_GPIO_OE;
    writel(value, reg);
    return readl(reg) == 0xffffffffU ? -EIO : 0;
}

static const struct pinctrl_ops tlmm_pinctrl_ops = {
    .pin_read = tlmm_pin_read,
    .pin_write = tlmm_pin_write,
};
static const struct gpio_ops tlmm_gpio_ops = {
    .get = tlmm_gpio_get,
    .get_output = tlmm_gpio_get_output,
    .set = tlmm_gpio_set,
    .direction = tlmm_gpio_direction,
};

/* Only the pin windows used by native drivers are claimed.  Wi-Fi owns its
 * own radio GPIOs through the WCN device description, so the pinctrl provider
 * must not reserve the whole TLMM aperture. */
static resource_t tlmm_resources[] = {
    {RES_MMIO, 0x0f102000, 0x0f102fff, 0, "TLMM GPIO2"},
    {RES_MMIO, 0x0f103000, 0x0f103fff, 0, "TLMM GPIO3"},
    {RES_MMIO, 0x0f141000, 0x0f143fff, 0, "TLMM GPIO65..67"},
    {RES_MMIO, 0x0f14c000, 0x0f14ffff, 0, "TLMM GPIO76..79"},
    {RES_MMIO, 0x0f178000, 0x0f178fff, 0, "TLMM GPIO120"},
};
platform_device_t surface_tlmm = {
    .dev = {
        .name = "surface-tlmm",
        .software_id = "qcom,x1e80100-tlmm",
        .res = tlmm_resources,
        .res_count = ARRAY_SIZE(tlmm_resources),
    },
};

static void tlmm_release(void *context)
{
    kfree(context);
}

static int tlmm_probe(device_t *dev)
{
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    static const uint32_t first_pin[] = {2, 3, 65, 76, 120};
    struct tlmm_state *s = kcalloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->count = ARRAY_SIZE(first_pin);
    for (unsigned i = 0; i < s->count; i++) {
        const resource_t *res = device_get_resource(dev, RES_MMIO, (int)i);
        if (!res) {
            kfree(s);
            return -ENODEV;
        }
        s->ranges[i].base = device_map_resource(dev, res);
        s->ranges[i].first = first_pin[i];
        s->ranges[i].last = first_pin[i] +
            (uint32_t)((res->end - res->start + 1U) / TLMM_GPIO_STRIDE) - 1U;
        if (!s->ranges[i].base) {
            kfree(s);
            return -ENXIO;
        }
    }
    dev->drv_priv = s;
    rc = device_add_resource_action(dev, tlmm_release, s);
    if (rc) {
        dev->drv_priv = NULL;
        kfree(s);
        return rc;
    }
    rc = pinctrl_controller_register(dev, SURFACE_PINCTRL_PROVIDER,
                                     &tlmm_pinctrl_ops, s);
    if (rc)
        return rc;
    rc = gpio_chip_register(dev, SURFACE_GPIO_PROVIDER, &tlmm_gpio_ops, s);
    if (rc) {
        (void)pinctrl_controller_unregister(SURFACE_PINCTRL_PROVIDER);
        return rc;
    }
    klog_event(KLOG_INFO, "SURFACE", "TLMM pinctrl/GPIO provider registered (%u ranges)\n",
               s->count);
    return 0;
}

static int tlmm_remove(device_t *dev)
{
    if (dev->drv_priv) {
        int rc = gpio_chip_unregister(SURFACE_GPIO_PROVIDER);
        if (rc)
            return rc;
        rc = pinctrl_controller_unregister(SURFACE_PINCTRL_PROVIDER);
        if (rc)
            return rc;
    }
    dev->drv_priv = NULL;
    return 0;
}

static const firmware_device_id_t tlmm_ids[] = {
    {.id = "qcom,x1e80100-tlmm"},
    {.id = "a20,romulus13-tlmm"},
    {0},
};
static driver_t tlmm_driver = {
    .name = "surface-tlmm",
    .bus = &platform_bus,
    .firmware_ids = tlmm_ids,
    .probe = tlmm_probe,
    .remove = tlmm_remove,
};
DRIVER_REGISTER(tlmm_driver);
