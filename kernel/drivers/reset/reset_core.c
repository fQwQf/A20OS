/* SPDX-License-Identifier: Apache-2.0
 *
 * Generic reset-controller registry.  Providers expose numbered reset lines;
 * consumers hold opaque controls and never map the controller's register
 * window.  Line numbers are provider-defined so a gate-based controller and a
 * dedicated reset block share the same consumer API.
 */
#include "drivers/reset.h"
#include "drivers/core/driver_core.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

struct reset_provider {
    struct reset_provider *next;
    struct device *dev;
    const char *name;
    const struct reset_ops *ops;
    void *context;
    unsigned refs;
};

struct reset_control {
    struct reset_control *next;
    struct reset_provider *provider;
    uint32_t line;
    unsigned asserted;
};

static struct reset_provider *g_reset_providers;
static struct reset_control *g_reset_controls;
static mutex_t g_reset_lock = MUTEX_INIT;

static struct reset_provider *reset_find_locked(const char *name)
{
    for (struct reset_provider *p = g_reset_providers; p; p = p->next)
        if (!strcmp(p->name, name))
            return p;
    return NULL;
}

int reset_controller_register(struct device *provider, const char *name,
                              const struct reset_ops *ops, void *context)
{
    if (!provider || !name || !name[0] || !ops ||
        !ops->assert || !ops->deassert)
        return -EINVAL;
    struct reset_provider *entry = kcalloc(1, sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    *entry = (struct reset_provider){
        .dev = provider, .name = name, .ops = ops, .context = context,
    };
    mutex_lock(&g_reset_lock);
    if (reset_find_locked(name)) {
        mutex_unlock(&g_reset_lock);
        kfree(entry);
        return -EEXIST;
    }
    entry->next = g_reset_providers;
    g_reset_providers = entry;
    mutex_unlock(&g_reset_lock);
    return 0;
}

int reset_controller_unregister(const char *name)
{
    if (!name)
        return -EINVAL;
    mutex_lock(&g_reset_lock);
    struct reset_provider **at = &g_reset_providers;
    while (*at && strcmp((*at)->name, name))
        at = &(*at)->next;
    struct reset_provider *dead = *at;
    if (!dead) {
        mutex_unlock(&g_reset_lock);
        return -ENOENT;
    }
    if (dead->refs) {
        mutex_unlock(&g_reset_lock);
        return -EBUSY;
    }
    *at = dead->next;
    mutex_unlock(&g_reset_lock);
    kfree(dead);
    return 0;
}

int reset_control_get(struct device *consumer, const char *provider_name,
                      uint32_t line, struct reset_control **out)
{
    if (!provider_name || !out)
        return -EINVAL;
    *out = NULL;
    mutex_lock(&g_reset_lock);
    struct reset_provider *provider = reset_find_locked(provider_name);
    if (!provider) {
        mutex_unlock(&g_reset_lock);
        return -EPROBE_DEFER;
    }
    provider->refs++;
    mutex_unlock(&g_reset_lock);

    if (consumer) {
        int ret = device_add_dependency(consumer, provider->dev);
        if (ret) {
            mutex_lock(&g_reset_lock);
            provider->refs--;
            mutex_unlock(&g_reset_lock);
            return ret;
        }
    }
    struct reset_control *control = kcalloc(1, sizeof(*control));
    if (!control) {
        mutex_lock(&g_reset_lock);
        provider->refs--;
        mutex_unlock(&g_reset_lock);
        return -ENOMEM;
    }
    control->provider = provider;
    control->line = line;
    mutex_lock(&g_reset_lock);
    control->next = g_reset_controls;
    g_reset_controls = control;
    mutex_unlock(&g_reset_lock);
    *out = control;
    return 0;
}

int reset_control_assert(struct reset_control *control)
{
    if (!control || !control->provider)
        return -EINVAL;
    if (control->asserted)
        return 0;
    int ret = control->provider->ops->assert(control->provider->context,
                                             control->line);
    if (!ret)
        control->asserted = 1;
    return ret;
}

int reset_control_deassert(struct reset_control *control)
{
    if (!control || !control->provider)
        return -EINVAL;
    if (!control->asserted)
        return 0;
    int ret = control->provider->ops->deassert(control->provider->context,
                                               control->line);
    if (!ret)
        control->asserted = 0;
    return ret;
}

int reset_control_status(struct reset_control *control, int *asserted)
{
    if (!control || !control->provider || !asserted)
        return -EINVAL;
    if (!control->provider->ops->status) {
        *asserted = control->asserted != 0;
        return 0;
    }
    return control->provider->ops->status(control->provider->context,
                                          control->line, asserted);
}

int reset_control_put(struct reset_control *control)
{
    if (!control)
        return -EINVAL;
    /* The handle grants access, not ownership of the line level.  A consumer
     * may restore a firmware-asserted line and then drop the handle. */
    mutex_lock(&g_reset_lock);
    for (struct reset_control **at = &g_reset_controls; *at;
         at = &(*at)->next) {
        if (*at != control)
            continue;
        *at = control->next;
        control->provider->refs--;
        mutex_unlock(&g_reset_lock);
        kfree(control);
        return 0;
    }
    mutex_unlock(&g_reset_lock);
    return -ENOENT;
}
