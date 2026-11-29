/* SPDX-License-Identifier: Apache-2.0
 *
 * Generic pin-controller registry.  Consumers read/update a pin's native
 * configuration through an opaque controller handle, so a board's TLMM base
 * and register stride never appear in a driver.
 */
#include "drivers/pinctrl.h"
#include "drivers/core/driver_core.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

struct pinctrl_provider {
    struct pinctrl_provider *next;
    struct device *dev;
    const char *name;
    const struct pinctrl_ops *ops;
    void *context;
    unsigned refs;
};

struct pinctrl {
    struct pinctrl *next;
    struct pinctrl_provider *provider;
};

static struct pinctrl_provider *g_pinctrl_providers;
static struct pinctrl *g_pinctrl_handles;
static mutex_t g_pinctrl_lock = MUTEX_INIT;

static struct pinctrl_provider *pinctrl_find_locked(const char *name)
{
    for (struct pinctrl_provider *p = g_pinctrl_providers; p; p = p->next)
        if (!strcmp(p->name, name))
            return p;
    return NULL;
}

int pinctrl_controller_register(struct device *provider, const char *name,
                                const struct pinctrl_ops *ops, void *context)
{
    if (!provider || !name || !name[0] || !ops ||
        !ops->pin_read || !ops->pin_write)
        return -EINVAL;
    struct pinctrl_provider *entry = kcalloc(1, sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    *entry = (struct pinctrl_provider){
        .dev = provider, .name = name, .ops = ops, .context = context,
    };
    mutex_lock(&g_pinctrl_lock);
    if (pinctrl_find_locked(name)) {
        mutex_unlock(&g_pinctrl_lock);
        kfree(entry);
        return -EEXIST;
    }
    entry->next = g_pinctrl_providers;
    g_pinctrl_providers = entry;
    mutex_unlock(&g_pinctrl_lock);
    return 0;
}

int pinctrl_controller_unregister(const char *name)
{
    if (!name)
        return -EINVAL;
    mutex_lock(&g_pinctrl_lock);
    struct pinctrl_provider **at = &g_pinctrl_providers;
    while (*at && strcmp((*at)->name, name))
        at = &(*at)->next;
    struct pinctrl_provider *dead = *at;
    if (!dead) {
        mutex_unlock(&g_pinctrl_lock);
        return -ENOENT;
    }
    if (dead->refs) {
        mutex_unlock(&g_pinctrl_lock);
        return -EBUSY;
    }
    *at = dead->next;
    mutex_unlock(&g_pinctrl_lock);
    kfree(dead);
    return 0;
}

int pinctrl_get(struct device *consumer, const char *provider_name,
                struct pinctrl **out)
{
    if (!provider_name || !out)
        return -EINVAL;
    *out = NULL;
    mutex_lock(&g_pinctrl_lock);
    struct pinctrl_provider *provider = pinctrl_find_locked(provider_name);
    if (!provider) {
        mutex_unlock(&g_pinctrl_lock);
        return -EPROBE_DEFER;
    }
    provider->refs++;
    mutex_unlock(&g_pinctrl_lock);

    if (consumer) {
        int ret = device_add_dependency(consumer, provider->dev);
        if (ret) {
            mutex_lock(&g_pinctrl_lock);
            provider->refs--;
            mutex_unlock(&g_pinctrl_lock);
            return ret;
        }
    }
    struct pinctrl *handle = kcalloc(1, sizeof(*handle));
    if (!handle) {
        mutex_lock(&g_pinctrl_lock);
        provider->refs--;
        mutex_unlock(&g_pinctrl_lock);
        return -ENOMEM;
    }
    handle->provider = provider;
    mutex_lock(&g_pinctrl_lock);
    handle->next = g_pinctrl_handles;
    g_pinctrl_handles = handle;
    mutex_unlock(&g_pinctrl_lock);
    *out = handle;
    return 0;
}

int pinctrl_pin_read(struct pinctrl *pinctrl, uint32_t pin, uint32_t *value)
{
    if (!pinctrl || !value)
        return -EINVAL;
    return pinctrl->provider->ops->pin_read(pinctrl->provider->context, pin,
                                            value);
}

int pinctrl_pin_write(struct pinctrl *pinctrl, uint32_t pin, uint32_t value)
{
    if (!pinctrl)
        return -EINVAL;
    return pinctrl->provider->ops->pin_write(pinctrl->provider->context, pin,
                                             value);
}

int pinctrl_pin_update(struct pinctrl *pinctrl, uint32_t pin, uint32_t mask,
                       uint32_t value)
{
    uint32_t current;
    int ret = pinctrl_pin_read(pinctrl, pin, &current);
    if (ret)
        return ret;
    return pinctrl_pin_write(pinctrl, pin,
                             (current & ~mask) | (value & mask));
}

int pinctrl_put(struct pinctrl *pinctrl)
{
    if (!pinctrl)
        return -EINVAL;
    mutex_lock(&g_pinctrl_lock);
    for (struct pinctrl **at = &g_pinctrl_handles; *at; at = &(*at)->next) {
        if (*at != pinctrl)
            continue;
        *at = pinctrl->next;
        pinctrl->provider->refs--;
        mutex_unlock(&g_pinctrl_lock);
        kfree(pinctrl);
        return 0;
    }
    mutex_unlock(&g_pinctrl_lock);
    return -ENOENT;
}
