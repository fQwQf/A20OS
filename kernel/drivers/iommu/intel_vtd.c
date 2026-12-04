/* SPDX-License-Identifier: Apache-2.0
 *
 * Intel VT-d DMA-remapping provider.
 *
 * The provider owns a root table, per-bus context tables and a four-level
 * IOVA page table per owner domain.  Every function starts pass-through; only
 * the requesters explicitly attached to a domain are translated, so enabling
 * remapping for one user driver cannot silently break unrelated DMA.
 * Context and IOTLB invalidation use the CCMD register; a command queue is
 * not required for this first generation.
 */
#ifdef CONFIG_X86_64
#include "core/types.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/sync.h"
#include "core/defs.h"
#include "core/string.h"
#include "mm/frame.h"
#include "mm/slab.h"
#include "firmware/acpi.h"
#include "drivers/iommu.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/dma/dma_mapping.h"
#include "drivers/core/driver_core.h"

#define VTD_CAP_REG          0x08
#define VTD_ECAP_REG         0x10
#define VTD_GCMD_REG         0x18
#define VTD_GSTS_REG         0x1c
#define VTD_RTADDR_REG       0x20
#define VTD_CCMD_REG         0x28
#define VTD_FSTS_REG         0x34
#define VTD_FEDATA_REG       0x3c
#define VTD_FEADDR_REG       0x40
#define VTD_FEUADDR_REG      0x44

#define VTD_GCMD_TE          (1U << 31)
#define VTD_GCMD_SRTP        (1U << 30)
#define VTD_GSTS_TES         (1U << 31)
#define VTD_GSTS_RTPS        (1U << 30)

#define VTD_CCMD_ICC         (1ULL << 63)
#define VTD_CCMD_DOMAIN_INVL (2ULL << 61)
#define VTD_CCMD_DEVICE_INVL (3ULL << 61)
#define VTD_CCMD_GLOBAL_INVL (1ULL << 61)
#define VTD_CCMD_SID(s)      (((uint64_t)((s) & 0xffffU)) << 16)
#define VTD_CCMD_DID(d)      ((uint64_t)((d) & 0xffffU))

#define VTD_PAGE_MASK        (~0xfffULL)
#define VTD_PTE_R            1ULL
#define VTD_PTE_W            2ULL
#define VTD_PASS_TT          (2ULL << 2)
#define VTD_MAX_IOVA         (1ULL << 48)
#define VTD_IOVA_BASE        0x100000ULL

struct vtd_requester {
    struct vtd_requester *next;
    uint32_t id;
};

struct vtd_iova {
    struct vtd_iova *next;
    uint64_t start, end;            /* inclusive */
};

struct vtd_domain {
    struct vtd_domain *next;
    uint16_t did;
    int owner;
    uint64_t pml4_pa;
    uint64_t *pml4;
    struct vtd_requester *requesters;
    struct vtd_iova *iova;
};

struct vtd {
    volatile uint8_t *regs;
    uintptr_t base;
    uint16_t segment;
    uint64_t *root;
    uint64_t root_pa;
    uint64_t *pass_ctx;
    uint64_t pass_pa;
    uint64_t identity_pa;
    uint32_t cap;
    uint32_t ecap;
    int ready;
    mutex_t lock;
    struct vtd_domain *domains;
    uint16_t next_did;
    uint64_t fault_count;
};

static struct vtd g_vtd;
static const struct iommu_ops intel_vtd_ops;

extern void *arch_device_map_mmio(uint64_t pa, size_t length, uint32_t flags);
extern void udelay(unsigned usecs);

static inline uint32_t vtd_read32(uint32_t off)
{
    return *(volatile uint32_t *)(g_vtd.regs + off);
}

static inline uint64_t vtd_read64(uint32_t off)
{
    return *(volatile uint64_t *)(g_vtd.regs + off);
}

static inline void vtd_write32(uint32_t off, uint32_t value)
{
    *(volatile uint32_t *)(g_vtd.regs + off) = value;
    __sync_synchronize();
}

static inline void vtd_write64(uint32_t off, uint64_t value)
{
    *(volatile uint64_t *)(g_vtd.regs + off) = value;
    __sync_synchronize();
}

static void vtd_flush_writes(void)
{
    __asm__ __volatile__("wbinvd" ::: "memory");
}

static uint64_t vtd_page_alloc(void)
{
    pfn_t pfn = pfa_alloc_page();
    if (pfn == PFN_NONE)
        return 0;
    void *page = pfn_to_virt(pfn);
    if (!page) {
        pfa_free_page(pfn);
        return 0;
    }
    memset(page, 0, PAGE_SIZE);
    return pfn_to_phys(pfn);
}

static uint64_t *vtd_virt(uint64_t pa)
{
    pfn_t pfn = phys_to_pfn(pa & VTD_PAGE_MASK);
    return pfn == PFN_NONE ? NULL : pfn_to_virt(pfn);
}

static int vtd_wait_ccmd(void)
{
    for (unsigned i = 0; i < 100000; i++) {
        if (!(vtd_read64(VTD_CCMD_REG) & VTD_CCMD_ICC))
            return 0;
        udelay(1);
    }
    return -ETIMEDOUT;
}

static int vtd_flush_context(uint32_t requester, uint16_t did, int global)
{
    uint64_t cmd = VTD_CCMD_ICC;
    cmd |= global ? VTD_CCMD_GLOBAL_INVL : VTD_CCMD_DEVICE_INVL;
    if (!global) {
        cmd |= VTD_CCMD_SID((uint16_t)requester);
        cmd |= VTD_CCMD_DID(did);
    }
    vtd_write64(VTD_CCMD_REG, cmd);
    return vtd_wait_ccmd();
}

static int vtd_flush_iotlb(uint16_t did)
{
    vtd_write64(VTD_CCMD_REG, VTD_CCMD_ICC | VTD_CCMD_DOMAIN_INVL |
                               VTD_CCMD_DID(did));
    return vtd_wait_ccmd();
}

static uint64_t *vtd_next_table(uint64_t *table, unsigned index, int alloc)
{
    uint64_t entry = table[index];
    if (entry & VTD_PTE_R)
        return vtd_virt(entry);
    if (!alloc)
        return NULL;
    uint64_t pa = vtd_page_alloc();
    if (!pa)
        return NULL;
    table[index] = pa | VTD_PTE_R | VTD_PTE_W;
    return vtd_virt(pa);
}

static struct vtd_domain *vtd_find_domain(int owner)
{
    for (struct vtd_domain *d = g_vtd.domains; d; d = d->next)
        if (d->owner == owner)
            return d;
    return NULL;
}

static int vtd_domain_has_requester(const struct vtd_domain *domain,
                                    uint32_t pci_id)
{
    for (const struct vtd_requester *r = domain->requesters; r; r = r->next)
        if (r->id == pci_id)
            return 1;
    return 0;
}

static struct vtd_domain *vtd_create_domain(int owner)
{
    struct vtd_domain *d = kcalloc(1, sizeof(*d));
    if (!d)
        return NULL;
    uint64_t pa = vtd_page_alloc();
    if (!pa) {
        kfree(d);
        return NULL;
    }
    d->pml4 = vtd_virt(pa);
    if (!d->pml4) {
        pfa_free_page(phys_to_pfn(pa));
        kfree(d);
        return NULL;
    }
    d->pml4_pa = pa;
    d->did = g_vtd.next_did++;
    if (!d->did)
        d->did = g_vtd.next_did++;
    d->owner = owner;
    d->next = g_vtd.domains;
    g_vtd.domains = d;
    return d;
}

static uint64_t *vtd_bus_context(uint8_t bus, int private_copy)
{
    uint64_t *root = g_vtd.root;
    uint64_t entry = root[bus * 2];
    if ((entry & VTD_PTE_R) && (entry & VTD_PAGE_MASK) != g_vtd.pass_pa)
        return vtd_virt(entry);
    if (!private_copy)
        return g_vtd.pass_ctx;
    uint64_t pa = vtd_page_alloc();
    if (!pa)
        return NULL;
    uint64_t *table = vtd_virt(pa);
    if (!table)
        return NULL;
    memcpy(table, g_vtd.pass_ctx, PAGE_SIZE);
    root[bus * 2] = pa | VTD_PTE_R;
    root[bus * 2 + 1] = 0;
    vtd_flush_writes();
    (void)vtd_flush_context(0, 0, 1);
    return table;
}

static int vtd_attach_device(uint32_t pci_id, int owner)
{
    if (!g_vtd.ready ||
        !iommu_pci_id_matches_segment(g_vtd.segment, pci_id))
        return -EOPNOTSUPP;
    uint16_t requester = iommu_pci_id_requester(pci_id);
    uint8_t bus = requester >> 8;
    uint8_t devfn = requester & 0xff;
    int ret = 0;
    mutex_lock(&g_vtd.lock);
    struct vtd_domain *domain = vtd_find_domain(owner);
    if (!domain)
        domain = vtd_create_domain(owner);
    if (!domain) {
        ret = -ENOMEM;
        goto out;
    }
    if (!vtd_domain_has_requester(domain, pci_id)) {
        struct vtd_requester *r = kmalloc(sizeof(*r));
        if (!r) {
            ret = -ENOMEM;
            goto out;
        }
        r->id = pci_id;
        r->next = domain->requesters;
        domain->requesters = r;
    }
    uint64_t *ctx = vtd_bus_context(bus, 1);
    if (!ctx) {
        ret = -ENOMEM;
        goto out;
    }
    ctx[devfn * 2] = (domain->pml4_pa & VTD_PAGE_MASK) | VTD_PTE_R;
    ctx[devfn * 2 + 1] = 2ULL | (((uint64_t)domain->did & 0xffffU) << 8);
    vtd_flush_writes();
    ret = vtd_flush_context(pci_id, domain->did, 0);
    if (!ret)
        ret = vtd_flush_iotlb(domain->did);
out:
    mutex_unlock(&g_vtd.lock);
    return ret;
}

static int vtd_detach_device(uint32_t pci_id, int owner)
{
    if (!g_vtd.ready ||
        !iommu_pci_id_matches_segment(g_vtd.segment, pci_id))
        return -EOPNOTSUPP;
    uint16_t requester = iommu_pci_id_requester(pci_id);
    int ret = -ENODEV;
    mutex_lock(&g_vtd.lock);
    struct vtd_domain *domain = vtd_find_domain(owner);
    if (!domain)
        goto out;
    for (struct vtd_requester **at = &domain->requesters; *at;
         at = &(*at)->next) {
        if ((*at)->id != pci_id)
            continue;
        struct vtd_requester *dead = *at;
        *at = dead->next;
        kfree(dead);
        break;
    }
    uint64_t *ctx = vtd_bus_context(requester >> 8, 0);
    if (ctx) {
        ctx[(requester & 0xff) * 2] = (g_vtd.identity_pa & VTD_PAGE_MASK) |
                                      VTD_PTE_R;
        ctx[(requester & 0xff) * 2 + 1] = 2;
    }
    vtd_flush_writes();
    (void)vtd_flush_context(pci_id, domain->did, 0);
    ret = 0;
out:
    mutex_unlock(&g_vtd.lock);
    return ret;
}

static int vtd_iova_reserve(struct vtd_domain *domain, uint64_t bytes,
                            uint64_t *out)
{
    uint64_t at = VTD_IOVA_BASE;
    struct vtd_iova *prev = NULL;
    for (struct vtd_iova *used = domain->iova; used; used = used->next) {
        if (used->start >= at + bytes)
            break;
        if (used->end + 1 > at)
            at = used->end + 1;
        prev = used;
    }
    if (at > VTD_MAX_IOVA || bytes > VTD_MAX_IOVA - at)
        return -ENOSPC;
    struct vtd_iova *range = kmalloc(sizeof(*range));
    if (!range)
        return -ENOMEM;
    range->start = at;
    range->end = at + bytes - 1;
    if (prev) {
        range->next = prev->next;
        prev->next = range;
    } else {
        range->next = domain->iova;
        domain->iova = range;
    }
    *out = at;
    return 0;
}

static void vtd_iova_release(struct vtd_domain *domain, uint64_t start,
                             uint64_t end)
{
    for (struct vtd_iova **at = &domain->iova; *at; at = &(*at)->next) {
        if ((*at)->start == start && (*at)->end == end) {
            struct vtd_iova *dead = *at;
            *at = dead->next;
            kfree(dead);
            return;
        }
    }
}

static int vtd_clear_mapping(struct vtd_domain *domain, uint64_t iova,
                             uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint64_t va = iova + (uint64_t)i * PAGE_SIZE;
        uint64_t entry = domain->pml4[(va >> 39) & 511];
        uint64_t *pdpt = (entry & VTD_PTE_R) ? vtd_virt(entry) : NULL;
        entry = pdpt ? pdpt[(va >> 30) & 511] : 0;
        uint64_t *pd = (entry & VTD_PTE_R) ? vtd_virt(entry) : NULL;
        entry = pd ? pd[(va >> 21) & 511] : 0;
        uint64_t *pt = (entry & VTD_PTE_R) ? vtd_virt(entry) : NULL;
        if (pt)
            pt[(va >> 12) & 511] = 0;
    }
    return 0;
}

static int vtd_map_pages(uint32_t pci_id, int owner, const pfn_t *pages,
                         uint32_t count, uint64_t *iova)
{
    if (!g_vtd.ready ||
        !iommu_pci_id_matches_segment(g_vtd.segment, pci_id))
        return -EOPNOTSUPP;
    if (!pages || !count || !iova)
        return -EINVAL;
    uint64_t base = 0;
    int ret = 0;
    mutex_lock(&g_vtd.lock);
    struct vtd_domain *domain = vtd_find_domain(owner);
    if (!domain || !vtd_domain_has_requester(domain, pci_id)) {
        ret = -ENODEV;
        goto out;
    }
    ret = vtd_iova_reserve(domain, (uint64_t)count * PAGE_SIZE, &base);
    if (ret)
        goto out;
    uint32_t mapped = 0;
    for (; mapped < count; mapped++) {
        uint64_t va = base + (uint64_t)mapped * PAGE_SIZE;
        uint64_t pa = pfn_to_phys(pages[mapped]);
        if (pa == (uint64_t)-1 || (pa & (PAGE_SIZE - 1))) {
            ret = -EINVAL;
            break;
        }
        uint64_t *pdpt = vtd_next_table(domain->pml4, (va >> 39) & 511, 1);
        uint64_t *pd = pdpt ? vtd_next_table(pdpt, (va >> 30) & 511, 1) : NULL;
        uint64_t *pt = pd ? vtd_next_table(pd, (va >> 21) & 511, 1) : NULL;
        if (!pt) {
            ret = -ENOMEM;
            break;
        }
        unsigned index = (va >> 12) & 511;
        if (pt[index] & VTD_PTE_R) {
            ret = -EEXIST;
            break;
        }
        pt[index] = (pa & VTD_PAGE_MASK) | VTD_PTE_R | VTD_PTE_W;
    }
    if (ret) {
        (void)vtd_clear_mapping(domain, base, mapped);
        vtd_iova_release(domain, base, base + (uint64_t)count * PAGE_SIZE - 1);
        goto out;
    }
    vtd_flush_writes();
    ret = vtd_flush_iotlb(domain->did);
    if (!ret)
        *iova = base;
    else
        vtd_iova_release(domain, base,
                         base + (uint64_t)count * PAGE_SIZE - 1);
out:
    mutex_unlock(&g_vtd.lock);
    return ret;
}

static int vtd_unmap_pages(uint32_t pci_id, int owner, uint64_t iova,
                           uint32_t count)
{
    if (!g_vtd.ready ||
        !iommu_pci_id_matches_segment(g_vtd.segment, pci_id))
        return -EOPNOTSUPP;
    if (!count)
        return -EINVAL;
    int ret = 0;
    mutex_lock(&g_vtd.lock);
    struct vtd_domain *domain = vtd_find_domain(owner);
    if (!domain || !vtd_domain_has_requester(domain, pci_id)) {
        ret = -ENODEV;
        goto out;
    }
    (void)vtd_clear_mapping(domain, iova, count);
    vtd_iova_release(domain, iova, iova + (uint64_t)count * PAGE_SIZE - 1);
    vtd_flush_writes();
    ret = vtd_flush_iotlb(domain->did);
out:
    mutex_unlock(&g_vtd.lock);
    return ret;
}

static int vtd_fault_poll(uint32_t pci_id, int owner,
                          struct iommu_fault *fault)
{
    (void)owner;
    if (!g_vtd.ready ||
        !iommu_pci_id_matches_segment(g_vtd.segment, pci_id))
        return -EOPNOTSUPP;
    if (!fault)
        return -EINVAL;
    uint32_t status = vtd_read32(VTD_FSTS_REG);
    if (!(status & 3U)) {
        *fault = (struct iommu_fault){0};
        return 0;
    }
    uint64_t iova = vtd_read32(VTD_FEADDR_REG) |
                    ((uint64_t)vtd_read32(VTD_FEUADDR_REG) << 32);
    fault->count = ++g_vtd.fault_count;
    fault->iova = iova & ~0xfffULL;
    fault->cause = vtd_read32(VTD_FEDATA_REG);
    fault->blocked = 1;
    vtd_write32(VTD_FSTS_REG, status & 3U);
    return 0;
}

/* ---- kernel-owned DMA domains (SDK / in-kernel PCI drivers) ---- */

struct vtd_kernel_domain {
    device_t *device;
    uint32_t pci_id;
    int owner;
    bool attached;
};

static int g_vtd_native_owner = -1;
/* A kernel domain is attached outside g_vtd.lock (attach takes it itself), so
 * reserve the requester here to keep two domain_alloc() callers from stealing
 * each other's context entry in that window. */
static uint32_t g_vtd_kernel_requester[(1U << 16) / 32U];

static bool vtd_kernel_reserved(uint16_t requester)
{
    return (g_vtd_kernel_requester[requester / 32U] &
            (1U << (requester % 32U))) != 0;
}

static void vtd_kernel_reserve(uint16_t requester, bool reserved)
{
    if (reserved)
        g_vtd_kernel_requester[requester / 32U] |= 1U << (requester % 32U);
    else
        g_vtd_kernel_requester[requester / 32U] &= ~(1U << (requester % 32U));
}

static void vtd_free_table(uint64_t pa, int level)
{
    uint64_t *table = vtd_virt(pa);
    if (!table)
        return;
    if (level > 0) {
        for (unsigned i = 0; i < 512; i++)
            if (table[i] & VTD_PTE_R)
                vtd_free_table(table[i] & VTD_PAGE_MASK, level - 1);
    }
    pfa_free_page(phys_to_pfn(pa & VTD_PAGE_MASK));
}

static void vtd_destroy_domain(int owner)
{
    struct vtd_domain **link = &g_vtd.domains;
    while (*link && (*link)->owner != owner)
        link = &(*link)->next;
    struct vtd_domain *domain = *link;
    if (!domain)
        return;
    *link = domain->next;
    while (domain->requesters) {
        struct vtd_requester *dead = domain->requesters;
        domain->requesters = dead->next;
        kfree(dead);
    }
    while (domain->iova) {
        struct vtd_iova *dead = domain->iova;
        domain->iova = dead->next;
        kfree(dead);
    }
    vtd_free_table(domain->pml4_pa, 3);
    kfree(domain);
}

static bool vtd_requester_in_use(uint32_t pci_id)
{
    for (struct vtd_domain *domain = g_vtd.domains; domain; domain = domain->next)
        if (vtd_domain_has_requester(domain, pci_id))
            return true;
    return false;
}

static int vtd_kernel_map(void *opaque, uint64_t physical,
                          enum driver_dma_direction direction,
                          uint64_t *address, bool *needs_unmap)
{
    (void)direction;
    struct vtd_kernel_domain *context = opaque;
    if (!address || (physical & (PAGE_SIZE - 1)))
        return -EINVAL;
    pfn_t pfn = phys_to_pfn(physical);
    if (pfn == PFN_NONE)
        return -EINVAL;
    uint64_t iova = 0;
    int ret = vtd_map_pages(context->pci_id, context->owner, &pfn, 1, &iova);
    if (ret)
        return ret;
    *address = iova;
    if (needs_unmap)
        *needs_unmap = true;
    return 0;
}

static int vtd_kernel_unmap(void *opaque, uint64_t address,
                            enum driver_dma_direction direction)
{
    (void)direction;
    struct vtd_kernel_domain *context = opaque;
    return vtd_unmap_pages(context->pci_id, context->owner, address, 1);
}

static int vtd_kernel_deactivate(void *opaque)
{
    struct vtd_kernel_domain *context = opaque;
    if (pci_cfg_read16(context->device, 0x04) & 4)
        return -EBUSY;
    if (!context->attached)
        return 0;
    int ret = vtd_detach_device(context->pci_id, context->owner);
    if (!ret)
        context->attached = false;
    return ret;
}

static void vtd_kernel_release(void *opaque)
{
    struct vtd_kernel_domain *context = opaque;
    if (!context)
        return;
    if (context->attached)
        (void)vtd_detach_device(context->pci_id, context->owner);
    mutex_lock(&g_vtd.lock);
    vtd_destroy_domain(context->owner);
    vtd_kernel_reserve(iommu_pci_id_requester(context->pci_id), false);
    mutex_unlock(&g_vtd.lock);
    kfree(context);
}

static int vtd_domain_alloc(struct device *dev, struct driver_dma_domain **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!dev)
        return -EINVAL;
    if (!g_vtd.ready)
        return -ENODEV;
    if (dev->user_owned)
        return -EBUSY;
    uint16_t segment = 0;
    unsigned bus, slot, function;
    int ret = pci_device_location_segment(dev, &segment, &bus, &slot,
                                          &function);
    if (ret)
        return ret;
    if (segment != g_vtd.segment)
        return -EOPNOTSUPP;
    if (bus > 255 || slot > 31 || function > 7)
        return -EINVAL;
    uint16_t requester = (uint16_t)((bus << 8) | (slot << 3) | function);
    uint32_t pci_id = iommu_pci_id(segment, requester);
    if (pci_cfg_read16(dev, 0x04) & 4)
        return -EBUSY;

    struct vtd_kernel_domain *context = kcalloc(1, sizeof(*context));
    if (!context)
        return -ENOMEM;
    mutex_lock(&g_vtd.lock);
    if (vtd_requester_in_use(pci_id) || vtd_kernel_reserved(requester)) {
        mutex_unlock(&g_vtd.lock);
        kfree(context);
        return -EBUSY;
    }
    if (g_vtd_native_owner == (int)0x80000000U) {
        mutex_unlock(&g_vtd.lock);
        kfree(context);
        return -ENOSPC;
    }
    vtd_kernel_reserve(requester, true);
    context->owner = --g_vtd_native_owner;
    context->pci_id = pci_id;
    context->device = dev;
    mutex_unlock(&g_vtd.lock);

    ret = vtd_attach_device(pci_id, context->owner);
    if (ret) {
        mutex_lock(&g_vtd.lock);
        vtd_destroy_domain(context->owner);
        vtd_kernel_reserve(requester, false);
        mutex_unlock(&g_vtd.lock);
        kfree(context);
        return ret;
    }
    context->attached = true;

    const struct driver_dma_managed_ops ops = {
        .map_page = vtd_kernel_map,
        .unmap_page = vtd_kernel_unmap,
        .deactivate = vtd_kernel_deactivate,
        .release = vtd_kernel_release,
    };
    struct driver_dma_domain *domain = NULL;
    ret = driver_dma_domain_create_managed(dev, &ops, context, &domain);
    if (ret) {
        (void)vtd_detach_device(pci_id, context->owner);
        mutex_lock(&g_vtd.lock);
        vtd_destroy_domain(context->owner);
        vtd_kernel_reserve(requester, false);
        mutex_unlock(&g_vtd.lock);
        kfree(context);
        return ret;
    }
    *out = domain;
    return 0;
}

static bool vtd_routes(uint32_t pci_id)
{
    return g_vtd.ready &&
           iommu_pci_id_matches_segment(g_vtd.segment, pci_id);
}

static const struct iommu_ops intel_vtd_ops = {
    .name = "intel-vtd",
    .routes = vtd_routes,
    .attach_device = vtd_attach_device,
    .detach_device = vtd_detach_device,
    .map_pages = vtd_map_pages,
    .unmap_pages = vtd_unmap_pages,
    .fault_poll = vtd_fault_poll,
    .domain_alloc = vtd_domain_alloc,
};

static int vtd_parse_dmar(uint64_t *base, uint16_t *segment)
{
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return -ENODEV;
    acpi_table_t table;
    if (acpi_table_find(acpi, "DMAR", 0, &table) != ACPI_OK)
        return -ENODEV;
    int found = -ENODEV;
    for (size_t off = 48; off + 4 <= table.length;) {
        uint64_t type = 0, length = 0;
        acpi_table_read(&table, off, 2, &type);
        acpi_table_read(&table, off + 2, 2, &length);
        if (length < 4 || off + length > table.length)
            break;
        if (type == 0 && length >= 16) {
            uint64_t address = 0, unit_segment = 0;
            acpi_table_read(&table, off + 8, 8, &address);
            acpi_table_read(&table, off + 6, 2, &unit_segment);
            if (address) {
                *base = address;
                *segment = (uint16_t)unit_segment;
                found = 0;
                break;
            }
        }
        off += length;
    }
    acpi_table_release(acpi, &table);
    return found;
}

int intel_vtd_init(void)
{
    if (g_vtd.ready)
        return 0;
    uint64_t base = 0;
    uint16_t segment = 0;
    if (vtd_parse_dmar(&base, &segment) < 0)
        return -ENODEV;
    void *regs = arch_device_map_mmio(base, 0x1000, 0);
    if (!regs)
        return -ENOMEM;
    memset(&g_vtd, 0, sizeof(g_vtd));
    g_vtd.regs = regs;
    g_vtd.base = (uintptr_t)base;
    g_vtd.segment = segment;
    mutex_init(&g_vtd.lock);
    g_vtd.cap = vtd_read32(VTD_CAP_REG);
    g_vtd.ecap = vtd_read32(VTD_ECAP_REG);
    uint32_t sagaw = (g_vtd.cap >> 8) & 0x1fU;
    if (!(sagaw & (1U << 2))) {
        klog_event(KLOG_WARN, NULL, "[WARN] VT-d: no 48-bit AGAW support (CAP=0x%x)\n", g_vtd.cap);
        return -EOPNOTSUPP;
    }
    uint64_t root_pa = vtd_page_alloc();
    uint64_t pass_pa = vtd_page_alloc();
    uint64_t identity_pa = vtd_page_alloc();
    uint64_t pdpt_pa = vtd_page_alloc();
    if (!root_pa || !pass_pa || !identity_pa || !pdpt_pa)
        return -ENOMEM;
    g_vtd.root = vtd_virt(root_pa);
    g_vtd.pass_ctx = vtd_virt(pass_pa);
    uint64_t *identity = vtd_virt(identity_pa);
    uint64_t *pdpt = vtd_virt(pdpt_pa);
    if (!g_vtd.root || !g_vtd.pass_ctx || !identity || !pdpt)
        return -ENOMEM;
    /* Identity translation for unaudited devices: 512 x 1 GiB blocks cover
     * the 39-bit physical aperture.  QEMU's VT-d model rejects TT=pass-through
     * context entries, and an explicit identity table has the same effect for
     * legacy DMA while keeping every context on the translated path. */
    for (unsigned i = 0; i < 512; i++)
        pdpt[i] = ((uint64_t)i << 30) | VTD_PTE_R | VTD_PTE_W |
                  (1ULL << 7);
    identity[0] = (pdpt_pa & VTD_PAGE_MASK) | VTD_PTE_R | VTD_PTE_W;
    g_vtd.root_pa = root_pa;
    g_vtd.pass_pa = pass_pa;
    g_vtd.identity_pa = identity_pa;
    for (unsigned devfn = 0; devfn < 256; devfn++) {
        g_vtd.pass_ctx[devfn * 2] = (identity_pa & VTD_PAGE_MASK) | VTD_PTE_R;
        g_vtd.pass_ctx[devfn * 2 + 1] = 2; /* AGAW: 48-bit */
    }
    for (unsigned bus = 0; bus < 256; bus++) {
        g_vtd.root[bus * 2] = pass_pa | VTD_PTE_R;
        g_vtd.root[bus * 2 + 1] = 0;
    }
    vtd_flush_writes();
    uint32_t before = vtd_read32(VTD_GSTS_REG);
    if (before & VTD_GSTS_TES) {
        klog_event(KLOG_WARN, NULL, "[WARN] VT-d: translation already enabled by firmware; not taking over\n");
        return -EBUSY;
    }
    vtd_write64(VTD_RTADDR_REG, root_pa);
    vtd_write32(VTD_GCMD_REG, vtd_read32(VTD_GCMD_REG) | VTD_GCMD_SRTP);
    for (unsigned i = 0; i < 100000; i++) {
        if (vtd_read32(VTD_GSTS_REG) & VTD_GSTS_RTPS)
            break;
        udelay(1);
    }
    vtd_write32(VTD_GCMD_REG, vtd_read32(VTD_GCMD_REG) | VTD_GCMD_TE);
    for (unsigned i = 0; i < 100000; i++) {
        if (vtd_read32(VTD_GSTS_REG) & VTD_GSTS_TES)
            break;
        udelay(1);
    }
    if (!(vtd_read32(VTD_GSTS_REG) & VTD_GSTS_TES)) {
        klog_event(KLOG_WARN, NULL, "[WARN] VT-d: translation enable timeout\n");
        return -EIO;
    }
    g_vtd.ready = 1;
    int ret = iommu_register_provider(&intel_vtd_ops);
    if (ret && ret != -EEXIST)
        return ret;
    klog_event(KLOG_INFO, NULL, "VT-d: DMA remapping at 0x%lx (CAP=0x%x ECAP=0x%x)\n",
               (unsigned long)base, g_vtd.cap, g_vtd.ecap);
    return 0;
}
#endif /* CONFIG_X86_64 */
