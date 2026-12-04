/* SPDX-License-Identifier: Apache-2.0
 *
 * AMD-Vi (AMD IOMMU) DMA-remapping provider.
 *
 * Mirrors the VT-d provider contract: the device table starts with identity
 * mappings for every requester, and only explicitly attached requesters get a
 * four-level IOVA page table and a private domain id.  Command-buffer
 * invalidations are synchronised with completion-wait commands.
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

#define AMD_MMIO_DEV_TABLE       0x0000
#define AMD_MMIO_CMD_BUF         0x0008
#define AMD_MMIO_EVT_BUF         0x0010
#define AMD_MMIO_CONTROL         0x0018
#define AMD_MMIO_CMD_HEAD        0x2000
#define AMD_MMIO_CMD_TAIL        0x2008
#define AMD_MMIO_EVT_HEAD        0x2010
#define AMD_MMIO_EVT_TAIL        0x2018

#define AMD_CONTROL_IOMMU_EN     (1ULL << 0)
#define AMD_CONTROL_EVT_LOG_EN   (1ULL << 2)
#define AMD_CONTROL_CMDBUF_EN    (1ULL << 12)

#define AMD_CMD_COMPL_WAIT       1
#define AMD_CMD_INV_DEV_ENTRY    2
#define AMD_CMD_INV_IOMMU_PAGES  3
#define AMD_CMD_COMPL_WAIT_STORE (1U << 0)

#define AMD_CMD_BUFFER_SIZE      8192U
#define AMD_EVT_BUFFER_SIZE      8192U
#define AMD_DTE_TABLE_ORDER      4       /* 64 KiB, 2048 DTEs */
#define AMD_DTE_TABLE_SIZE       (PAGE_SIZE << AMD_DTE_TABLE_ORDER)
#define AMD_DTE_COUNT            (AMD_DTE_TABLE_SIZE / 32U)

#define AMD_DTE_V                (1ULL << 0)
#define AMD_DTE_TV               (1ULL << 1)
#define AMD_DTE_MODE_4           (4ULL << 9)
#define AMD_DTE_IR               (1ULL << 61)
#define AMD_DTE_IW               (1ULL << 62)
#define AMD_PAGE_MASK            (~0xfffULL)
/* AMD IOMMU v1 page-table entries keep the present bit at 0 and the
 * permissions at 61/62, and encode the next walk level in bits 11:9. */
#define AMD_PTE_PRESENT          (1ULL << 0)
#define AMD_PTE_IR               (1ULL << 61)
#define AMD_PTE_IW               (1ULL << 62)
#define AMD_PTE_NEXT(level)      ((uint64_t)(level) << 9)
#define AMD_MAX_IOVA             (1ULL << 48)
#define AMD_IOVA_BASE            0x100000ULL

struct amd_dte {
    uint64_t data[4];
};

struct amd_requester {
    struct amd_requester *next;
    uint32_t id;
};

struct amd_iova {
    struct amd_iova *next;
    uint64_t start, end;
};

struct amd_domain {
    struct amd_domain *next;
    uint16_t domid;
    int owner;
    uint64_t pml4_pa;
    uint64_t *pml4;
    struct amd_requester *requesters;
    struct amd_iova *iova;
};

struct amd_vi {
    volatile uint8_t *regs;
    uintptr_t base;
    uint16_t segment;
    struct amd_dte *dte;
    uint64_t dte_pa;
    uint8_t *cmd_buf;
    uint64_t cmd_pa;
    uint32_t cmd_head, cmd_tail;
    uint8_t *evt_buf;
    uint64_t evt_pa;
    uint64_t *cmd_sem;
    uint64_t cmd_sem_pa;
    uint64_t cmd_sem_value;
    int ready;
    mutex_t lock;
    struct amd_domain *domains;
    uint16_t next_domid;
    uint64_t fault_count;
};

static struct amd_vi g_amd;
static const struct iommu_ops amd_vi_ops;

extern void *arch_device_map_mmio(uint64_t pa, size_t length, uint32_t flags);
extern void udelay(unsigned usecs);

static inline uint32_t amd_read32(uint32_t off)
{
    return *(volatile uint32_t *)(g_amd.regs + off);
}

static inline uint64_t amd_read64(uint32_t off)
{
    return *(volatile uint64_t *)(g_amd.regs + off);
}

static inline void amd_write32(uint32_t off, uint32_t value)
{
    *(volatile uint32_t *)(g_amd.regs + off) = value;
    __sync_synchronize();
}

static inline void amd_write64(uint32_t off, uint64_t value)
{
    *(volatile uint64_t *)(g_amd.regs + off) = value;
    __sync_synchronize();
}

static void amd_flush_writes(void)
{
    __asm__ __volatile__("wbinvd" ::: "memory");
}

static uint64_t amd_page_alloc(void)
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

static uint64_t *amd_virt(uint64_t pa)
{
    pfn_t pfn = phys_to_pfn(pa & AMD_PAGE_MASK);
    return pfn == PFN_NONE ? NULL : pfn_to_virt(pfn);
}

static int amd_queue_cmd(const uint32_t data[4])
{
    for (unsigned attempt = 0; attempt < 100000; attempt++) {
        uint32_t head = amd_read32(AMD_MMIO_CMD_HEAD);
        uint32_t next = (g_amd.cmd_tail + 16U) % AMD_CMD_BUFFER_SIZE;
        uint32_t left = (head - next) % AMD_CMD_BUFFER_SIZE;
        if (left > 0x20U)
            break;
        udelay(1);
        if (attempt == 99999)
            return -ETIMEDOUT;
    }
    memcpy(g_amd.cmd_buf + g_amd.cmd_tail, data, 16);
    __sync_synchronize();
    g_amd.cmd_tail = (g_amd.cmd_tail + 16U) % AMD_CMD_BUFFER_SIZE;
    amd_write32(AMD_MMIO_CMD_TAIL, g_amd.cmd_tail);
    return 0;
}

static int amd_completion_wait(void)
{
    uint64_t value = ++g_amd.cmd_sem_value;
    uint32_t cmd[4] = {
        (uint32_t)(g_amd.cmd_sem_pa & 0xffffffffU) | AMD_CMD_COMPL_WAIT_STORE,
        (uint32_t)(g_amd.cmd_sem_pa >> 32) |
            ((uint32_t)AMD_CMD_COMPL_WAIT << 28),
        (uint32_t)(value & 0xffffffffU),
        (uint32_t)(value >> 32),
    };
    int ret = amd_queue_cmd(cmd);
    if (ret)
        return ret;
    for (unsigned i = 0; i < 1000000; i++) {
        if (*(volatile uint64_t *)g_amd.cmd_sem >= value)
            return 0;
        udelay(1);
    }
    return -ETIMEDOUT;
}

static int amd_flush_dte(uint16_t devid)
{
    uint32_t cmd[4] = {devid, (uint32_t)AMD_CMD_INV_DEV_ENTRY << 28, 0, 0};
    int ret = amd_queue_cmd(cmd);
    return ret ? ret : amd_completion_wait();
}

static int amd_flush_pages(uint16_t domid, uint64_t iova)
{
    uint32_t cmd[4] = {
        0,
        (uint32_t)domid | ((uint32_t)AMD_CMD_INV_IOMMU_PAGES << 28),
        (uint32_t)(iova & 0xffffffffU),
        (uint32_t)(iova >> 32),
    };
    int ret = amd_queue_cmd(cmd);
    return ret ? ret : amd_completion_wait();
}

static uint64_t *amd_next_table(uint64_t *table, unsigned index,
                                unsigned next_level, int alloc)
{
    uint64_t entry = table[index];
    if (entry & AMD_PTE_PRESENT)
        return amd_virt(entry);
    if (!alloc)
        return NULL;
    uint64_t pa = amd_page_alloc();
    if (!pa)
        return NULL;
    table[index] = pa | AMD_PTE_PRESENT | AMD_PTE_IR | AMD_PTE_IW |
                   AMD_PTE_NEXT(next_level);
    return amd_virt(pa);
}

static struct amd_domain *amd_find_domain(int owner)
{
    for (struct amd_domain *d = g_amd.domains; d; d = d->next)
        if (d->owner == owner)
            return d;
    return NULL;
}

static int amd_has_requester(const struct amd_domain *domain, uint32_t id)
{
    for (const struct amd_requester *r = domain->requesters; r; r = r->next)
        if (r->id == id)
            return 1;
    return 0;
}

static struct amd_domain *amd_create_domain(int owner)
{
    struct amd_domain *d = kcalloc(1, sizeof(*d));
    if (!d)
        return NULL;
    uint64_t pa = amd_page_alloc();
    if (!pa) {
        kfree(d);
        return NULL;
    }
    d->pml4 = amd_virt(pa);
    if (!d->pml4) {
        pfa_free_page(phys_to_pfn(pa));
        kfree(d);
        return NULL;
    }
    d->pml4_pa = pa;
    d->domid = g_amd.next_domid++;
    if (!d->domid)
        d->domid = g_amd.next_domid++;
    d->owner = owner;
    d->next = g_amd.domains;
    g_amd.domains = d;
    return d;
}

static void amd_write_dte_pass(struct amd_dte *dte)
{
    memset(dte, 0, sizeof(*dte));
    dte->data[0] = AMD_DTE_V | AMD_DTE_TV | AMD_DTE_IR | AMD_DTE_IW;
}

static int amd_attach_device(uint32_t pci_id, int owner)
{
    if (!g_amd.ready ||
        !iommu_pci_id_matches_segment(g_amd.segment, pci_id))
        return -EOPNOTSUPP;
    uint16_t requester = iommu_pci_id_requester(pci_id);
    if (requester >= AMD_DTE_COUNT)
        return -ERANGE;
    int ret = 0;
    mutex_lock(&g_amd.lock);
    struct amd_domain *domain = amd_find_domain(owner);
    if (!domain)
        domain = amd_create_domain(owner);
    if (!domain) {
        ret = -ENOMEM;
        goto out;
    }
    if (!amd_has_requester(domain, pci_id)) {
        struct amd_requester *r = kmalloc(sizeof(*r));
        if (!r) {
            ret = -ENOMEM;
            goto out;
        }
        r->id = pci_id;
        r->next = domain->requesters;
        domain->requesters = r;
    }
    struct amd_dte *dte = &g_amd.dte[requester];
    memset(dte, 0, sizeof(*dte));
    dte->data[0] = AMD_DTE_V | AMD_DTE_TV | AMD_DTE_MODE_4 |
                   (domain->pml4_pa & AMD_PAGE_MASK) | AMD_DTE_IR |
                   AMD_DTE_IW;
    dte->data[1] = domain->domid;
    amd_flush_writes();
    ret = amd_flush_dte(requester);
    if (!ret)
        ret = amd_flush_pages(domain->domid, 0);
out:
    mutex_unlock(&g_amd.lock);
    return ret;
}

static int amd_detach_device(uint32_t pci_id, int owner)
{
    if (!g_amd.ready ||
        !iommu_pci_id_matches_segment(g_amd.segment, pci_id))
        return -EOPNOTSUPP;
    uint16_t requester = iommu_pci_id_requester(pci_id);
    if (requester >= AMD_DTE_COUNT)
        return -ERANGE;
    int ret = -ENODEV;
    mutex_lock(&g_amd.lock);
    struct amd_domain *domain = amd_find_domain(owner);
    if (!domain)
        goto out;
    for (struct amd_requester **at = &domain->requesters; *at;
         at = &(*at)->next) {
        if ((*at)->id != pci_id)
            continue;
        struct amd_requester *dead = *at;
        *at = dead->next;
        kfree(dead);
        break;
    }
    amd_write_dte_pass(&g_amd.dte[requester]);
    amd_flush_writes();
    (void)amd_flush_dte(requester);
    ret = 0;
out:
    mutex_unlock(&g_amd.lock);
    return ret;
}

static int amd_iova_reserve(struct amd_domain *domain, uint64_t bytes,
                            uint64_t *out)
{
    uint64_t at = AMD_IOVA_BASE;
    struct amd_iova *prev = NULL;
    for (struct amd_iova *used = domain->iova; used; used = used->next) {
        if (used->start >= at + bytes)
            break;
        if (used->end + 1 > at)
            at = used->end + 1;
        prev = used;
    }
    if (at > AMD_MAX_IOVA || bytes > AMD_MAX_IOVA - at)
        return -ENOSPC;
    struct amd_iova *range = kmalloc(sizeof(*range));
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

static void amd_iova_release(struct amd_domain *domain, uint64_t start,
                             uint64_t end)
{
    for (struct amd_iova **at = &domain->iova; *at; at = &(*at)->next) {
        if ((*at)->start == start && (*at)->end == end) {
            struct amd_iova *dead = *at;
            *at = dead->next;
            kfree(dead);
            return;
        }
    }
}

static void amd_clear_mapping(struct amd_domain *domain, uint64_t iova,
                              uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint64_t va = iova + (uint64_t)i * PAGE_SIZE;
        uint64_t entry = domain->pml4[(va >> 39) & 511];
        uint64_t *pdpt = (entry & AMD_PTE_PRESENT) ? amd_virt(entry) : NULL;
        entry = pdpt ? pdpt[(va >> 30) & 511] : 0;
        uint64_t *pd = (entry & AMD_PTE_PRESENT) ? amd_virt(entry) : NULL;
        entry = pd ? pd[(va >> 21) & 511] : 0;
        uint64_t *pt = (entry & AMD_PTE_PRESENT) ? amd_virt(entry) : NULL;
        if (pt)
            pt[(va >> 12) & 511] = 0;
    }
}

static int amd_map_pages(uint32_t pci_id, int owner, const pfn_t *pages,
                         uint32_t count, uint64_t *iova)
{
    if (!g_amd.ready ||
        !iommu_pci_id_matches_segment(g_amd.segment, pci_id))
        return -EOPNOTSUPP;
    if (!pages || !count || !iova)
        return -EINVAL;
    uint64_t base = 0;
    int ret = 0;
    mutex_lock(&g_amd.lock);
    struct amd_domain *domain = amd_find_domain(owner);
    if (!domain || !amd_has_requester(domain, pci_id)) {
        ret = -ENODEV;
        goto out;
    }
    ret = amd_iova_reserve(domain, (uint64_t)count * PAGE_SIZE, &base);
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
        uint64_t *pdpt = amd_next_table(domain->pml4, (va >> 39) & 511, 3, 1);
        uint64_t *pd =
            pdpt ? amd_next_table(pdpt, (va >> 30) & 511, 2, 1) : NULL;
        uint64_t *pt =
            pd ? amd_next_table(pd, (va >> 21) & 511, 1, 1) : NULL;
        if (!pt) {
            ret = -ENOMEM;
            break;
        }
        unsigned index = (va >> 12) & 511;
        if (pt[index] & AMD_PTE_PRESENT) {
            ret = -EEXIST;
            break;
        }
        pt[index] = (pa & AMD_PAGE_MASK) | AMD_PTE_PRESENT | AMD_PTE_IR |
                    AMD_PTE_IW;
    }
    if (ret) {
        amd_clear_mapping(domain, base, mapped);
        amd_iova_release(domain, base, base + (uint64_t)count * PAGE_SIZE - 1);
        goto out;
    }
    amd_flush_writes();
    ret = amd_flush_pages(domain->domid, base);
    if (!ret)
        *iova = base;
    else
        amd_iova_release(domain, base,
                         base + (uint64_t)count * PAGE_SIZE - 1);
out:
    mutex_unlock(&g_amd.lock);
    return ret;
}

static int amd_unmap_pages(uint32_t pci_id, int owner, uint64_t iova,
                           uint32_t count)
{
    if (!g_amd.ready ||
        !iommu_pci_id_matches_segment(g_amd.segment, pci_id))
        return -EOPNOTSUPP;
    if (!count)
        return -EINVAL;
    int ret = 0;
    mutex_lock(&g_amd.lock);
    struct amd_domain *domain = amd_find_domain(owner);
    if (!domain || !amd_has_requester(domain, pci_id)) {
        ret = -ENODEV;
        goto out;
    }
    amd_clear_mapping(domain, iova, count);
    amd_iova_release(domain, iova, iova + (uint64_t)count * PAGE_SIZE - 1);
    amd_flush_writes();
    ret = amd_flush_pages(domain->domid, iova);
out:
    mutex_unlock(&g_amd.lock);
    return ret;
}

static int amd_fault_poll(uint32_t pci_id, int owner,
                          struct iommu_fault *fault)
{
    (void)owner;
    if (!g_amd.ready ||
        !iommu_pci_id_matches_segment(g_amd.segment, pci_id))
        return -EOPNOTSUPP;
    if (!fault)
        return -EINVAL;
    *fault = (struct iommu_fault){0};
    uint32_t head = amd_read32(AMD_MMIO_EVT_HEAD);
    uint32_t tail = amd_read32(AMD_MMIO_EVT_TAIL);
    while (head != tail) {
        uint32_t event[4];
        memcpy(event, g_amd.evt_buf + head, sizeof(event));
        uint32_t type = (event[1] >> 28) & 0xf;
        if (type) {
            fault->count++;
            fault->iova = ((uint64_t)event[3] << 32) | event[2];
            fault->blocked = 1;
        }
        head = (head + 16U) % AMD_EVT_BUFFER_SIZE;
    }
    if (fault->count) {
        g_amd.fault_count += fault->count;
        amd_write32(AMD_MMIO_EVT_HEAD, head);
    }
    return 0;
}

/* ---- kernel-owned DMA domains (SDK / in-kernel PCI drivers) ---- */

struct amd_kernel_domain {
    device_t *device;
    uint32_t pci_id;
    int owner;
    bool attached;
};

static int g_amd_native_owner = -1;
/* A kernel domain is attached outside g_amd.lock (attach takes it itself), so
 * reserve the requester here to keep two domain_alloc() callers from stealing
 * each other's DTE in that window. */
static uint8_t g_amd_kernel_requester[AMD_DTE_COUNT];

static void amd_free_table(uint64_t pa, int level)
{
    uint64_t *table = amd_virt(pa);
    if (!table)
        return;
    if (level > 0) {
        for (unsigned i = 0; i < 512; i++)
            if (table[i] & AMD_PTE_PRESENT)
                amd_free_table(table[i] & AMD_PAGE_MASK, level - 1);
    }
    pfa_free_page(phys_to_pfn(pa & AMD_PAGE_MASK));
}

static void amd_destroy_domain(int owner)
{
    struct amd_domain **link = &g_amd.domains;
    while (*link && (*link)->owner != owner)
        link = &(*link)->next;
    struct amd_domain *domain = *link;
    if (!domain)
        return;
    *link = domain->next;
    while (domain->requesters) {
        struct amd_requester *dead = domain->requesters;
        domain->requesters = dead->next;
        kfree(dead);
    }
    while (domain->iova) {
        struct amd_iova *dead = domain->iova;
        domain->iova = dead->next;
        kfree(dead);
    }
    amd_free_table(domain->pml4_pa, 3);
    kfree(domain);
}

static bool amd_requester_in_use(uint32_t pci_id)
{
    for (struct amd_domain *domain = g_amd.domains; domain; domain = domain->next)
        if (amd_has_requester(domain, pci_id))
            return true;
    return false;
}

static int amd_kernel_map(void *opaque, uint64_t physical,
                          enum driver_dma_direction direction,
                          uint64_t *address, bool *needs_unmap)
{
    (void)direction;
    struct amd_kernel_domain *context = opaque;
    if (!address || (physical & (PAGE_SIZE - 1)))
        return -EINVAL;
    pfn_t pfn = phys_to_pfn(physical);
    if (pfn == PFN_NONE)
        return -EINVAL;
    uint64_t iova = 0;
    int ret = amd_map_pages(context->pci_id, context->owner, &pfn, 1, &iova);
    if (ret)
        return ret;
    *address = iova;
    if (needs_unmap)
        *needs_unmap = true;
    return 0;
}

static int amd_kernel_unmap(void *opaque, uint64_t address,
                            enum driver_dma_direction direction)
{
    (void)direction;
    struct amd_kernel_domain *context = opaque;
    return amd_unmap_pages(context->pci_id, context->owner, address, 1);
}

static int amd_kernel_deactivate(void *opaque)
{
    struct amd_kernel_domain *context = opaque;
    /* The driver must stop DMA and clear bus mastering before the domain can
     * be detached; the caller keeps the handle for a retry otherwise. */
    if (pci_cfg_read16(context->device, 0x04) & 4)
        return -EBUSY;
    if (!context->attached)
        return 0;
    int ret = amd_detach_device(context->pci_id, context->owner);
    if (!ret)
        context->attached = false;
    return ret;
}

static void amd_kernel_release(void *opaque)
{
    struct amd_kernel_domain *context = opaque;
    if (!context)
        return;
    if (context->attached)
        (void)amd_detach_device(context->pci_id, context->owner);
    mutex_lock(&g_amd.lock);
    amd_destroy_domain(context->owner);
    uint16_t requester = iommu_pci_id_requester(context->pci_id);
    if (requester < AMD_DTE_COUNT)
        g_amd_kernel_requester[requester] = 0;
    mutex_unlock(&g_amd.lock);
    kfree(context);
}

static int amd_domain_alloc(struct device *dev, struct driver_dma_domain **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!dev)
        return -EINVAL;
    if (!g_amd.ready)
        return -ENODEV;
    if (dev->user_owned)
        return -EBUSY;
    uint16_t segment = 0;
    unsigned bus, slot, function;
    int ret = pci_device_location_segment(dev, &segment, &bus, &slot,
                                          &function);
    if (ret)
        return ret;
    if (segment != g_amd.segment)
        return -EOPNOTSUPP;
    if (bus > 255 || slot > 31 || function > 7)
        return -EINVAL;
    uint16_t requester = (uint16_t)((bus << 8) | (slot << 3) | function);
    if (requester >= AMD_DTE_COUNT)
        return -ERANGE;
    uint32_t pci_id = iommu_pci_id(segment, requester);
    if (pci_cfg_read16(dev, 0x04) & 4)
        return -EBUSY;

    struct amd_kernel_domain *context = kcalloc(1, sizeof(*context));
    if (!context)
        return -ENOMEM;
    mutex_lock(&g_amd.lock);
    if (amd_requester_in_use(pci_id) || g_amd_kernel_requester[requester]) {
        mutex_unlock(&g_amd.lock);
        kfree(context);
        return -EBUSY;
    }
    if (g_amd_native_owner == (int)0x80000000U) {
        mutex_unlock(&g_amd.lock);
        kfree(context);
        return -ENOSPC;
    }
    g_amd_kernel_requester[requester] = 1;
    context->owner = --g_amd_native_owner;
    context->pci_id = pci_id;
    context->device = dev;
    mutex_unlock(&g_amd.lock);

    ret = amd_attach_device(pci_id, context->owner);
    if (ret) {
        mutex_lock(&g_amd.lock);
        amd_destroy_domain(context->owner);
        g_amd_kernel_requester[requester] = 0;
        mutex_unlock(&g_amd.lock);
        kfree(context);
        return ret;
    }
    context->attached = true;

    const struct driver_dma_managed_ops ops = {
        .map_page = amd_kernel_map,
        .unmap_page = amd_kernel_unmap,
        .deactivate = amd_kernel_deactivate,
        .release = amd_kernel_release,
    };
    struct driver_dma_domain *domain = NULL;
    ret = driver_dma_domain_create_managed(dev, &ops, context, &domain);
    if (ret) {
        (void)amd_detach_device(pci_id, context->owner);
        mutex_lock(&g_amd.lock);
        amd_destroy_domain(context->owner);
        g_amd_kernel_requester[requester] = 0;
        mutex_unlock(&g_amd.lock);
        kfree(context);
        return ret;
    }
    *out = domain;
    return 0;
}

static bool amd_routes(uint32_t pci_id)
{
    return g_amd.ready &&
           iommu_pci_id_matches_segment(g_amd.segment, pci_id);
}

static const struct iommu_ops amd_vi_ops = {
    .name = "amd-vi",
    .routes = amd_routes,
    .attach_device = amd_attach_device,
    .detach_device = amd_detach_device,
    .map_pages = amd_map_pages,
    .unmap_pages = amd_unmap_pages,
    .fault_poll = amd_fault_poll,
    .domain_alloc = amd_domain_alloc,
};

static int amd_parse_ivrs(uint64_t *base, uint16_t *segment)
{
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return -ENODEV;
    acpi_table_t table;
    if (acpi_table_find(acpi, "IVRS", 0, &table) != ACPI_OK)
        return -ENODEV;
    int found = -ENODEV;
    for (size_t off = 48; off + 24 <= table.length;) {
        uint64_t type = 0, length = 0;
        acpi_table_read(&table, off, 1, &type);
        acpi_table_read(&table, off + 2, 2, &length);
        if (length < 24 || off + length > table.length)
            break;
        if ((type == 0x10 || type == 0x11 || type == 0x40 ||
             type == 0x41 || type == 0x42) && length >= 24) {
            uint64_t address = 0, unit_segment = 0;
            acpi_table_read(&table, off + 8, 8, &address);
            acpi_table_read(&table, off + 16, 2, &unit_segment);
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

int amd_vi_init(void)
{
    if (g_amd.ready)
        return 0;
    uint64_t base = 0;
    uint16_t segment = 0;
    if (amd_parse_ivrs(&base, &segment) < 0)
        return -ENODEV;
    void *regs = arch_device_map_mmio(base, 0x4000, 0);
    if (!regs)
        return -ENOMEM;
    memset(&g_amd, 0, sizeof(g_amd));
    g_amd.regs = regs;
    g_amd.base = (uintptr_t)base;
    g_amd.segment = segment;
    mutex_init(&g_amd.lock);

    pfn_t dte_pfn = pfa_alloc(AMD_DTE_TABLE_ORDER);
    if (dte_pfn == PFN_NONE)
        return -ENOMEM;
    g_amd.dte = pfn_to_virt(dte_pfn);
    if (!g_amd.dte)
        return -ENOMEM;
    g_amd.dte_pa = pfn_to_phys(dte_pfn);
    for (unsigned i = 0; i < AMD_DTE_COUNT; i++)
        amd_write_dte_pass(&g_amd.dte[i]);

    pfn_t cmd_pfn = pfa_alloc(1);
    pfn_t evt_pfn = pfa_alloc(1);
    pfn_t sem_pfn = pfa_alloc_page();
    if (cmd_pfn == PFN_NONE || evt_pfn == PFN_NONE || sem_pfn == PFN_NONE)
        return -ENOMEM;
    g_amd.cmd_buf = pfn_to_virt(cmd_pfn);
    g_amd.evt_buf = pfn_to_virt(evt_pfn);
    g_amd.cmd_sem = pfn_to_virt(sem_pfn);
    if (!g_amd.cmd_buf || !g_amd.evt_buf || !g_amd.cmd_sem)
        return -ENOMEM;
    g_amd.cmd_pa = pfn_to_phys(cmd_pfn);
    g_amd.evt_pa = pfn_to_phys(evt_pfn);
    g_amd.cmd_sem_pa = pfn_to_phys(sem_pfn);
    memset(g_amd.cmd_buf, 0, AMD_CMD_BUFFER_SIZE);
    memset(g_amd.evt_buf, 0, AMD_EVT_BUFFER_SIZE);
    memset(g_amd.cmd_sem, 0, PAGE_SIZE);
    g_amd.cmd_head = 0;
    g_amd.cmd_tail = 0;

    uint64_t dte_base = g_amd.dte_pa | ((AMD_DTE_TABLE_SIZE >> 12) - 1);
    amd_write64(AMD_MMIO_DEV_TABLE, dte_base);
    amd_write64(AMD_MMIO_CMD_BUF, g_amd.cmd_pa | (9ULL << 56));
    amd_write64(AMD_MMIO_EVT_BUF, g_amd.evt_pa | (9ULL << 56));
    amd_write32(AMD_MMIO_CMD_HEAD, 0);
    amd_write32(AMD_MMIO_CMD_TAIL, 0);
    amd_write32(AMD_MMIO_EVT_HEAD, 0);
    amd_write32(AMD_MMIO_EVT_TAIL, 0);
    uint64_t control = amd_read64(AMD_MMIO_CONTROL);
    control |= AMD_CONTROL_CMDBUF_EN | AMD_CONTROL_EVT_LOG_EN |
               AMD_CONTROL_IOMMU_EN;
    amd_write64(AMD_MMIO_CONTROL, control);
    amd_flush_writes();
    g_amd.ready = 1;
    int ret = iommu_register_provider(&amd_vi_ops);
    if (ret && ret != -EEXIST)
        return ret;
    klog_event(KLOG_INFO, NULL, "AMD-Vi: DMA remapping at 0x%lx DTEs=%u\n",
               (unsigned long)base, AMD_DTE_COUNT);
    return 0;
}
#endif /* CONFIG_X86_64 */
