/* SPDX-License-Identifier: Apache-2.0
 *
 * Architecture- and machine-independent clock provider registry.
 *
 * Providers register numbered lines; consumers receive opaque handles.  The
 * core owns handle/enable accounting and probe-order dependencies, so a
 * machine can replace its clock controller without changing any driver.
 */
#include "drivers/clk.h"
#include "drivers/core/driver_core.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

struct clk_provider {
    struct clk_provider *next;
    struct device *dev;
    const char *name;
    const struct clk_ops *ops;
    void *context;
    unsigned refs;              /* live handles */
};

struct clk {
    struct clk *next;
    struct clk_provider *provider;
    uint32_t line;
    unsigned enabled;
};

static struct clk_provider *g_clk_providers;
static struct clk *g_clk_handles;
static mutex_t g_clk_lock = MUTEX_INIT;

static struct clk_provider *clk_find_locked(const char *name)
{
    for (struct clk_provider *p = g_clk_providers; p; p = p->next)
        if (!strcmp(p->name, name))
            return p;
    return NULL;
}

int clk_provider_register(struct device *provider, const char *name,
                          const struct clk_ops *ops, void *context)
{
    if (!provider || !name || !name[0] || !ops || !ops->enable || !ops->disable)
        return -EINVAL;
    struct clk_provider *entry = kcalloc(1, sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    *entry = (struct clk_provider){
        .dev = provider, .name = name, .ops = ops, .context = context,
    };
    mutex_lock(&g_clk_lock);
    if (clk_find_locked(name)) {
        mutex_unlock(&g_clk_lock);
        kfree(entry);
        return -EEXIST;
    }
    entry->next = g_clk_providers;
    g_clk_providers = entry;
    mutex_unlock(&g_clk_lock);
    return 0;
}

int clk_provider_unregister(const char *name)
{
    if (!name)
        return -EINVAL;
    mutex_lock(&g_clk_lock);
    struct clk_provider **at = &g_clk_providers;
    while (*at && strcmp((*at)->name, name))
        at = &(*at)->next;
    struct clk_provider *dead = *at;
    if (!dead) {
        mutex_unlock(&g_clk_lock);
        return -ENOENT;
    }
    if (dead->refs) {
        mutex_unlock(&g_clk_lock);
        return -EBUSY;
    }
    *at = dead->next;
    mutex_unlock(&g_clk_lock);
    kfree(dead);
    return 0;
}

int clk_get(struct device *consumer, const char *provider_name, uint32_t line,
            struct clk **out)
{
    if (!provider_name || !out)
        return -EINVAL;
    *out = NULL;
    mutex_lock(&g_clk_lock);
    struct clk_provider *provider = clk_find_locked(provider_name);
    if (!provider) {
        mutex_unlock(&g_clk_lock);
        return -EPROBE_DEFER;
    }
    provider->refs++;
    mutex_unlock(&g_clk_lock);

    if (consumer) {
        int ret = device_add_dependency(consumer, provider->dev);
        if (ret) {
            mutex_lock(&g_clk_lock);
            provider->refs--;
            mutex_unlock(&g_clk_lock);
            return ret;
        }
    }
    struct clk *clk = kcalloc(1, sizeof(*clk));
    if (!clk) {
        mutex_lock(&g_clk_lock);
        provider->refs--;
        mutex_unlock(&g_clk_lock);
        return -ENOMEM;
    }
    clk->provider = provider;
    clk->line = line;
    mutex_lock(&g_clk_lock);
    clk->next = g_clk_handles;
    g_clk_handles = clk;
    mutex_unlock(&g_clk_lock);
    *out = clk;
    return 0;
}

int clk_enable(struct clk *clk)
{
    if (!clk || !clk->provider)
        return -EINVAL;
    if (clk->enabled) {
        if (clk->enabled == 0xffffffffU)
            return -EOVERFLOW;
        clk->enabled++;
        return 0;
    }
    int ret = clk->provider->ops->enable(clk->provider->context, clk->line);
    /* A failed enable can still have posted a write.  Retain the handle as
     * enabled so the caller can drive a disable/readback retry; otherwise the
     * provider's vote count would be stranded with no owner able to clear it. */
    clk->enabled = 1;
    return ret;
}

int clk_disable(struct clk *clk)
{
    if (!clk || !clk->provider)
        return -EINVAL;
    if (!clk->enabled)
        return -EINVAL;
    if (--clk->enabled)
        return 0;
    int ret = clk->provider->ops->disable(clk->provider->context, clk->line);
    if (ret)
        clk->enabled = 1;       /* retain the vote for a retry */
    return ret;
}

int clk_read(struct clk *clk, uint32_t *value)
{
    if (!clk || !clk->provider || !value ||
        !clk->provider->ops->read)
        return -EINVAL;
    return clk->provider->ops->read(clk->provider->context, clk->line, value);
}

int clk_put(struct clk *clk)
{
    if (!clk)
        return -EINVAL;
    if (clk->enabled)
        return -EBUSY;
    mutex_lock(&g_clk_lock);
    for (struct clk **at = &g_clk_handles; *at; at = &(*at)->next) {
        if (*at != clk)
            continue;
        *at = clk->next;
        clk->provider->refs--;
        mutex_unlock(&g_clk_lock);
        kfree(clk);
        return 0;
    }
    mutex_unlock(&g_clk_lock);
    return -ENOENT;
}
