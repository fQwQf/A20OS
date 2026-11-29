/* SPDX-License-Identifier: Apache-2.0
 *
 * Generic GPIO chip registry.  A GPIO consumer holds an opaque line handle;
 * the controller's register layout and pin numbering stay private.
 */
#include "drivers/gpio.h"
#include "drivers/core/driver_core.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

struct gpio_chip {
    struct gpio_chip *next;
    struct device *dev;
    const char *name;
    const struct gpio_ops *ops;
    void *context;
    unsigned refs;
};

struct gpio_desc {
    struct gpio_desc *next;
    struct gpio_chip *chip;
    uint32_t line;
};

static struct gpio_chip *g_gpio_chips;
static struct gpio_desc *g_gpio_descs;
static mutex_t g_gpio_lock = MUTEX_INIT;

static struct gpio_chip *gpio_find_locked(const char *name)
{
    for (struct gpio_chip *chip = g_gpio_chips; chip; chip = chip->next)
        if (!strcmp(chip->name, name))
            return chip;
    return NULL;
}

int gpio_chip_register(struct device *provider, const char *name,
                       const struct gpio_ops *ops, void *context)
{
    if (!provider || !name || !name[0] || !ops || !ops->get || !ops->set)
        return -EINVAL;
    struct gpio_chip *chip = kcalloc(1, sizeof(*chip));
    if (!chip)
        return -ENOMEM;
    *chip = (struct gpio_chip){
        .dev = provider, .name = name, .ops = ops, .context = context,
    };
    mutex_lock(&g_gpio_lock);
    if (gpio_find_locked(name)) {
        mutex_unlock(&g_gpio_lock);
        kfree(chip);
        return -EEXIST;
    }
    chip->next = g_gpio_chips;
    g_gpio_chips = chip;
    mutex_unlock(&g_gpio_lock);
    return 0;
}

int gpio_chip_unregister(const char *name)
{
    if (!name)
        return -EINVAL;
    mutex_lock(&g_gpio_lock);
    struct gpio_chip **at = &g_gpio_chips;
    while (*at && strcmp((*at)->name, name))
        at = &(*at)->next;
    struct gpio_chip *dead = *at;
    if (!dead) {
        mutex_unlock(&g_gpio_lock);
        return -ENOENT;
    }
    if (dead->refs) {
        mutex_unlock(&g_gpio_lock);
        return -EBUSY;
    }
    *at = dead->next;
    mutex_unlock(&g_gpio_lock);
    kfree(dead);
    return 0;
}

int gpio_get(struct device *consumer, const char *provider_name, uint32_t line,
             struct gpio_desc **out)
{
    if (!provider_name || !out)
        return -EINVAL;
    *out = NULL;
    mutex_lock(&g_gpio_lock);
    struct gpio_chip *chip = gpio_find_locked(provider_name);
    if (!chip) {
        mutex_unlock(&g_gpio_lock);
        return -EPROBE_DEFER;
    }
    chip->refs++;
    mutex_unlock(&g_gpio_lock);

    if (consumer) {
        int ret = device_add_dependency(consumer, chip->dev);
        if (ret) {
            mutex_lock(&g_gpio_lock);
            chip->refs--;
            mutex_unlock(&g_gpio_lock);
            return ret;
        }
    }
    struct gpio_desc *desc = kcalloc(1, sizeof(*desc));
    if (!desc) {
        mutex_lock(&g_gpio_lock);
        chip->refs--;
        mutex_unlock(&g_gpio_lock);
        return -ENOMEM;
    }
    desc->chip = chip;
    desc->line = line;
    mutex_lock(&g_gpio_lock);
    desc->next = g_gpio_descs;
    g_gpio_descs = desc;
    mutex_unlock(&g_gpio_lock);
    *out = desc;
    return 0;
}

int gpio_get_value(struct gpio_desc *desc, int *value)
{
    if (!desc || !value)
        return -EINVAL;
    return desc->chip->ops->get(desc->chip->context, desc->line);
}

int gpio_get_output(struct gpio_desc *desc, int *value)
{
    if (!desc || !value)
        return -EINVAL;
    if (!desc->chip->ops->get_output)
        return -EOPNOTSUPP;
    int ret = desc->chip->ops->get_output(desc->chip->context, desc->line);
    if (ret < 0)
        return ret;
    *value = ret;
    return 0;
}

int gpio_set_value(struct gpio_desc *desc, int value)
{
    if (!desc)
        return -EINVAL;
    return desc->chip->ops->set(desc->chip->context, desc->line, !!value);
}

int gpio_direction_input(struct gpio_desc *desc)
{
    if (!desc || !desc->chip->ops->direction)
        return -EOPNOTSUPP;
    return desc->chip->ops->direction(desc->chip->context, desc->line, 1);
}

int gpio_direction_output(struct gpio_desc *desc)
{
    if (!desc || !desc->chip->ops->direction)
        return -EOPNOTSUPP;
    return desc->chip->ops->direction(desc->chip->context, desc->line, 0);
}

int gpio_put(struct gpio_desc *desc)
{
    if (!desc)
        return -EINVAL;
    mutex_lock(&g_gpio_lock);
    for (struct gpio_desc **at = &g_gpio_descs; *at; at = &(*at)->next) {
        if (*at != desc)
            continue;
        *at = desc->next;
        desc->chip->refs--;
        mutex_unlock(&g_gpio_lock);
        kfree(desc);
        return 0;
    }
    mutex_unlock(&g_gpio_lock);
    return -ENOENT;
}
