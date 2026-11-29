/* SPDX-License-Identifier: Apache-2.0 */
#include "drivers/iommu.h"
#include "drivers/core/driver_core.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

extern const struct iommu_ops riscv_iommu_pci_ops;

static spinlock_t g_iommu_provider_lock = SPINLOCK_INIT;

static const struct iommu_ops *const pci_providers[] = {
#ifdef CONFIG_RISCV64
    &riscv_iommu_pci_ops,
#endif
    NULL,
};

static const struct iommu_ops *iommu_match_locked(uint32_t pci_id)
{
    const struct iommu_ops *matched = NULL;
    uint64_t flags = spin_lock_irqsave(&g_iommu_provider_lock);
    size_t count = iommu_provider_count();
    for (size_t i = 0; i < count; i++) {
        const struct iommu_ops *provider = iommu_provider_at(i);
        if (!provider || !provider->routes(pci_id))
            continue;
        if (matched) {
            spin_unlock_irqrestore(&g_iommu_provider_lock, flags);
            return NULL; /* ambiguous firmware route: fail closed */
        }
        matched = provider;
    }
    spin_unlock_irqrestore(&g_iommu_provider_lock, flags);
    return matched;
}

const struct iommu_ops *iommu_pci_provider(uint16_t segment, uint16_t requester)
{
    return iommu_match_locked(iommu_pci_id(segment, requester));
}

/* Runtime providers are appended by architecture/platform units after their
 * firmware tables have been validated.  The table is fixed-size because
 * registration happens during boot, never in a hot path. */
#define IOMMU_RUNTIME_PROVIDERS 8
static const struct iommu_ops *g_runtime_providers[IOMMU_RUNTIME_PROVIDERS];
static size_t g_runtime_count;

int iommu_register_provider(const struct iommu_ops *ops)
{
    if (!ops || !ops->routes || !ops->attach_device || !ops->detach_device ||
        !ops->map_pages || !ops->unmap_pages || !ops->fault_poll)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&g_iommu_provider_lock);
    for (size_t i = 0; i < g_runtime_count; i++) {
        if (g_runtime_providers[i] == ops) {
            spin_unlock_irqrestore(&g_iommu_provider_lock, flags);
            return -EEXIST;
        }
    }
    if (g_runtime_count >= IOMMU_RUNTIME_PROVIDERS) {
        spin_unlock_irqrestore(&g_iommu_provider_lock, flags);
        return -ENOSPC;
    }
    g_runtime_providers[g_runtime_count++] = ops;
    spin_unlock_irqrestore(&g_iommu_provider_lock, flags);
    return 0;
}

void iommu_unregister_provider(const struct iommu_ops *ops)
{
    if (!ops)
        return;
    uint64_t flags = spin_lock_irqsave(&g_iommu_provider_lock);
    for (size_t i = 0; i < g_runtime_count; i++) {
        if (g_runtime_providers[i] != ops)
            continue;
        for (size_t j = i + 1; j < g_runtime_count; j++)
            g_runtime_providers[j - 1] = g_runtime_providers[j];
        g_runtime_count--;
        break;
    }
    spin_unlock_irqrestore(&g_iommu_provider_lock, flags);
}

size_t iommu_provider_count(void)
{
    size_t builtin = 0;
    while (pci_providers[builtin])
        builtin++;
    return builtin + __atomic_load_n(&g_runtime_count, __ATOMIC_ACQUIRE);
}

const struct iommu_ops *iommu_provider_at(size_t index)
{
    size_t builtin = 0;
    while (pci_providers[builtin])
        builtin++;
    if (index < builtin)
        return pci_providers[index];
    index -= builtin;
    if (index >= __atomic_load_n(&g_runtime_count, __ATOMIC_ACQUIRE))
        return NULL;
    return g_runtime_providers[index];
}

/* ---- platform stream providers ---- */

struct iommu_stream_provider {
    struct iommu_stream_provider *next;
    struct device *dev;
    const char *name;
    const struct iommu_stream_ops *ops;
    void *context;
    unsigned refs;
};

struct iommu_stream_domain {
    struct iommu_stream_domain *next;
    struct iommu_stream_provider *provider;
    void *context;
};

static struct iommu_stream_provider *g_stream_providers;
static struct iommu_stream_domain *g_stream_domains;
static mutex_t g_stream_lock = MUTEX_INIT;

static struct iommu_stream_provider *iommu_stream_find_locked(const char *name)
{
    for (struct iommu_stream_provider *p = g_stream_providers; p; p = p->next)
        if (!strcmp(p->name, name))
            return p;
    return NULL;
}

int iommu_stream_provider_register(struct device *provider, const char *name,
                                   const struct iommu_stream_ops *ops,
                                   void *context)
{
    if (!provider || !name || !name[0] || !ops || !ops->attach ||
        !ops->activate || !ops->detach)
        return -EINVAL;
    struct iommu_stream_provider *entry = kcalloc(1, sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    *entry = (struct iommu_stream_provider){
        .dev = provider, .name = name, .ops = ops, .context = context,
    };
    mutex_lock(&g_stream_lock);
    if (iommu_stream_find_locked(name)) {
        mutex_unlock(&g_stream_lock);
        kfree(entry);
        return -EEXIST;
    }
    entry->next = g_stream_providers;
    g_stream_providers = entry;
    mutex_unlock(&g_stream_lock);
    return 0;
}

int iommu_stream_provider_unregister(const char *name)
{
    if (!name)
        return -EINVAL;
    mutex_lock(&g_stream_lock);
    struct iommu_stream_provider **at = &g_stream_providers;
    while (*at && strcmp((*at)->name, name))
        at = &(*at)->next;
    struct iommu_stream_provider *dead = *at;
    if (!dead) {
        mutex_unlock(&g_stream_lock);
        return -ENOENT;
    }
    if (dead->refs) {
        mutex_unlock(&g_stream_lock);
        return -EBUSY;
    }
    *at = dead->next;
    mutex_unlock(&g_stream_lock);
    kfree(dead);
    return 0;
}

int iommu_stream_attach(struct device *consumer, const char *provider_name,
                        uint32_t stream_id, int owner,
                        struct iommu_stream_domain **out)
{
    if (!provider_name || !out)
        return -EINVAL;
    *out = NULL;
    mutex_lock(&g_stream_lock);
    struct iommu_stream_provider *provider =
        iommu_stream_find_locked(provider_name);
    if (!provider) {
        mutex_unlock(&g_stream_lock);
        return -EPROBE_DEFER;
    }
    provider->refs++;
    mutex_unlock(&g_stream_lock);

    int ret = 0;
    if (consumer) {
        ret = device_add_dependency(consumer, provider->dev);
        if (ret)
            goto fail;
    }
    void *context = NULL;
    ret = provider->ops->attach(provider->context, consumer, stream_id,
                                owner, &context);
    if (ret)
        goto fail;
    struct iommu_stream_domain *domain = kcalloc(1, sizeof(*domain));
    if (!domain) {
        (void)provider->ops->detach(context);
        ret = -ENOMEM;
        goto fail;
    }
    domain->provider = provider;
    domain->context = context;
    mutex_lock(&g_stream_lock);
    domain->next = g_stream_domains;
    g_stream_domains = domain;
    mutex_unlock(&g_stream_lock);
    *out = domain;
    return 0;

fail:
    mutex_lock(&g_stream_lock);
    provider->refs--;
    mutex_unlock(&g_stream_lock);
    return ret;
}

int iommu_stream_activate(struct iommu_stream_domain *domain)
{
    if (!domain || !domain->provider)
        return -EINVAL;
    return domain->provider->ops->activate(domain->context);
}

int iommu_stream_fault_poll(struct iommu_stream_domain *domain,
                            struct iommu_fault *fault)
{
    if (!domain || !domain->provider || !fault)
        return -EINVAL;
    if (!domain->provider->ops->fault_poll)
        return -EOPNOTSUPP;
    return domain->provider->ops->fault_poll(domain->context, fault);
}

int iommu_stream_dma_info(struct iommu_stream_domain *domain, void **base,
                          void **dma_handle, uint64_t *address, size_t *size)
{
    if (!domain || !domain->provider || !base)
        return -EINVAL;
    if (!domain->provider->ops->dma_info)
        return -EOPNOTSUPP;
    return domain->provider->ops->dma_info(domain->context, base, dma_handle,
                                           address, size);
}

int iommu_stream_detach(struct iommu_stream_domain *domain)
{
    if (!domain || !domain->provider)
        return -EINVAL;
    int ret = domain->provider->ops->detach(domain->context);
    if (ret)
        return ret;             /* provider retains its context for retry */
    mutex_lock(&g_stream_lock);
    for (struct iommu_stream_domain **at = &g_stream_domains; *at;
         at = &(*at)->next) {
        if (*at != domain)
            continue;
        *at = domain->next;
        domain->provider->refs--;
        mutex_unlock(&g_stream_lock);
        kfree(domain);
        return 0;
    }
    mutex_unlock(&g_stream_lock);
    return -ENOENT;
}
