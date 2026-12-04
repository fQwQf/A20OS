/* SPDX-License-Identifier: Apache-2.0
 *
 * Generic ARM SMMUv3 DMA-remapping provider.
 *
 * Firmware discovery is ACPI IORT: every PCI root-complex ID mapping that
 * targets an SMMUv3 node becomes a route, and the mapping's output range gives
 * the StreamID handed to the SMMU.  The stream table starts with BYPASS STEs
 * so devices no driver has attached keep the firmware's DMA view; attaching an
 * owner replaces only that StreamID with a stage-1 translation STE backed by a
 * private four-level IOVA page table and a linear context descriptor.
 *
 * Command queue invalidations are synchronous: CFGI_STE after an STE change,
 * TLBI_NH_ASID after a page-table change, each followed by CMD_SYNC.  Events
 * are drained from the event queue by fault_poll().
 */
#ifdef CONFIG_AARCH64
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
#include "cpu.h"

#define SMMU_IDR0               0x000
#define SMMU_IDR1               0x004
#define SMMU_IDR5               0x014
#define SMMU_CR0                0x020
#define SMMU_CR0ACK             0x024
#define SMMU_CR1                0x028
#define SMMU_CR2                0x02c
#define SMMU_GBPA               0x044
#define SMMU_IRQ_CTRL           0x050
#define SMMU_GERROR             0x060
#define SMMU_GERRORN            0x064
#define SMMU_STRTAB_BASE        0x080
#define SMMU_STRTAB_BASE_CFG    0x088
#define SMMU_CMDQ_BASE          0x090
#define SMMU_CMDQ_PROD          0x098
#define SMMU_CMDQ_CONS          0x09c
#define SMMU_EVTQ_BASE          0x0a0
#define SMMU_EVTQ_PROD          0x0a8
#define SMMU_EVTQ_CONS          0x0ac

#define SMMU_CR0_SMMUEN         (1U << 0)
#define SMMU_CR0_EVTQEN         (1U << 2)
#define SMMU_CR0_CMDQEN         (1U << 3)
#define SMMU_GBPA_UPDATE        (1U << 31)
#define SMMU_GBPA_ABORT         (1U << 20)
#define SMMU_CR1_WB_ISH         0xd75U
#define SMMU_CR2_PTM_RECINVSID  6U
#define SMMU_GERROR_ERR_MASK    0x1fdU
#define SMMU_CMDQ_CONS_ERR      (0x7fU << 24)

#define SMMU_Q_ENTRY_LOG2       4U
#define SMMU_Q_ENTRIES          (1U << SMMU_Q_ENTRY_LOG2)
#define SMMU_CMDQ_BYTES         (SMMU_Q_ENTRIES * 16U)
#define SMMU_EVTQ_BYTES         (SMMU_Q_ENTRIES * 32U)
#define SMMU_Q_BASE_RWA         (1ULL << 62)
#define SMMU_Q_BASE_ADDR_MASK   0x000ffffffffffe0ULL

#define SMMU_STRTAB_SPLIT       8U
#define SMMU_L2_STES            (1U << SMMU_STRTAB_SPLIT)
#define SMMU_L2_BYTES           (SMMU_L2_STES * 64U)
#define SMMU_MAX_SID_BITS       19U

#define SMMU_CMD_CFGI_STE       0x03U
#define SMMU_CMD_CFGI_ALL       0x04U
#define SMMU_CMD_TLBI_NH_ASID   0x11U
#define SMMU_CMD_TLBI_NSNH_ALL  0x30U
#define SMMU_CMD_SYNC           0x46U
#define SMMU_CMD_SYNC_SEV       (2ULL << 12)
#define SMMU_CMD_SYNC_ISH       (3ULL << 22)
#define SMMU_CMD_SYNC_OIWB      (0xfULL << 24)

#define SMMU_STE_V              (1ULL << 0)
#define SMMU_STE_CFG_BYPASS     (4ULL << 1)
#define SMMU_STE_CFG_S1         (5ULL << 1)
#define SMMU_STE_S1CTXPTR_MASK  0x000fffffffffffc0ULL
#define SMMU_STE_1_S1DSS_SSID0  (2ULL << 0)
#define SMMU_STE_1_S1CIR_WBRA   (3ULL << 2)
#define SMMU_STE_1_S1COR_WBRA   (3ULL << 4)
#define SMMU_STE_1_S1CSH_ISH    (3ULL << 6)

#define SMMU_CD_V               (1ULL << 31)
#define SMMU_CD_AA64            (1ULL << 41)
#define SMMU_CD_R               (1ULL << 45)
#define SMMU_CD_A               (1ULL << 46)
#define SMMU_CD_ASET            (1ULL << 47)
#define SMMU_CD_EPD1            (1ULL << 30)
#define SMMU_CD_T0SZ_48         16ULL
#define SMMU_CD_TG0_4K          (0ULL << 6)
#define SMMU_CD_IRGN0_WBWA      (1ULL << 8)
#define SMMU_CD_ORGN0_WBWA      (1ULL << 10)
#define SMMU_CD_SH0_IS          (3ULL << 12)
#define SMMU_CD_IPS(ips)        ((uint64_t)(ips) << 32)
#define SMMU_CD_ASID(a)         ((uint64_t)(a) << 48)
#define SMMU_CD_TTB0_MASK       0x000FFFFFFFFFFFF0ULL
#define SMMU_MAIR_DEFAULT       (0x44ULL | (0xffULL << 8) | (0x04ULL << 16))

#define SMMU_PTE_TABLE          (3ULL << 0)
#define SMMU_PTE_PAGE           (3ULL << 0)
#define SMMU_PTE_AF             (1ULL << 10)
#define SMMU_PTE_SH_IS          (3ULL << 8)
#define SMMU_PTE_AP_UNPRIV      (1ULL << 6)
#define SMMU_PTE_ATTR_NORMAL    (1ULL << 2)
#define SMMU_PTE_XN             (3ULL << 53)
#define SMMU_PAGE_MASK          (~0xfffULL)
#define SMMU_MAX_IOVA           (1ULL << 48)
#define SMMU_IOVA_BASE          0x100000ULL

#define SMMU_MAX_ROUTES         32U

struct smmu_route {
    uint16_t segment;
    uint32_t input_base;
    uint32_t id_count;
    uint32_t output_base;
    uint8_t single;
};

struct smmu_requester {
    struct smmu_requester *next;
    uint32_t requester;         /* segment << 16 | RID */
    uint16_t sid;
};

struct smmu_iova {
    struct smmu_iova *next;
    uint64_t start, end;
};

struct smmu_domain {
    struct smmu_domain *next;
    int owner;
    uint16_t asid;
    uint64_t cd_pa;
    uint64_t *cd;
    uint64_t ttbr_pa;
    uint64_t *ttbr;
    struct smmu_requester *requesters;
    struct smmu_iova *iova;
};

struct smmu_v3 {
    volatile uint8_t *regs;
    volatile uint8_t *page1;
    uintptr_t base;
    uint32_t idr0, idr1, idr5;
    uint32_t sid_bits;
    int ready;
    mutex_t lock;

    uint64_t l1_pa;
    uint64_t *l1;
    uint32_t l1_count;
    uint64_t bypass_pa;
    uint64_t *bypass;
    int linear;
    uint64_t linear_pa;
    uint64_t *linear_stes;

    uint64_t cmdq_pa;
    uint64_t *cmdq;
    uint32_t cmd_prod;
    uint64_t evtq_pa;
    uint64_t *evtq;

    struct smmu_route routes[SMMU_MAX_ROUTES];
    uint32_t route_count;
    struct smmu_domain *domains;
    uint16_t next_asid;
    uint64_t fault_count;
};

static struct smmu_v3 g_smmu;
static const struct iommu_ops arm_smmu_v3_ops;

extern void *arch_device_map_mmio(uint64_t pa, size_t length, uint32_t flags);
extern void udelay(unsigned usecs);

static inline uint32_t smmu_read32(uint32_t off)
{
    return *(volatile uint32_t *)(g_smmu.regs + off);
}

static inline void smmu_write32(uint32_t off, uint32_t value)
{
    *(volatile uint32_t *)(g_smmu.regs + off) = value;
    __sync_synchronize();
}

static inline uint64_t smmu_read64(uint32_t off)
{
    return *(volatile uint64_t *)(g_smmu.regs + off);
}

static inline void smmu_write64(uint32_t off, uint64_t value)
{
    *(volatile uint64_t *)(g_smmu.regs + off) = value;
    __sync_synchronize();
}

static uint64_t smmu_alloc(size_t bytes, void **virt)
{
    unsigned order = 0;
    while ((PAGE_SIZE << order) < bytes)
        order++;
    pfn_t pfn = pfa_alloc((int)order);
    if (pfn == PFN_NONE)
        return 0;
    void *ptr = pfn_to_virt(pfn);
    if (!ptr) {
        pfa_free(pfn, (int)order);
        return 0;
    }
    memset(ptr, 0, PAGE_SIZE << order);
    arch_dma_sync_for_device(ptr, PAGE_SIZE << order);
    *virt = ptr;
    return pfn_to_phys(pfn);
}

static uint64_t *smmu_phys_to_virt(uint64_t pa)
{
    pfn_t pfn = phys_to_pfn(pa & SMMU_PAGE_MASK);
    return pfn == PFN_NONE ? NULL : pfn_to_virt(pfn);
}

static int smmu_wait_reg(uint32_t off, uint32_t mask, uint32_t expected)
{
    for (unsigned i = 0; i < 200000; i++) {
        if ((smmu_read32(off) & mask) == expected)
            return 0;
        udelay(1);
    }
    return -ETIMEDOUT;
}

static int smmu_set_cr0(uint32_t value)
{
    smmu_write32(SMMU_CR0, value);
    return smmu_wait_reg(SMMU_CR0ACK, 0xffffffffU, value);
}

static int smmu_gbpa_update(uint32_t set, uint32_t clear)
{
    if (smmu_wait_reg(SMMU_GBPA, SMMU_GBPA_UPDATE, 0))
        return -ETIMEDOUT;
    uint32_t value = smmu_read32(SMMU_GBPA);
    value &= ~clear;
    value |= set;
    smmu_write32(SMMU_GBPA, value);
    return smmu_wait_reg(SMMU_GBPA, SMMU_GBPA_UPDATE, 0);
}

static int smmu_cmdq_wait(uint32_t prod)
{
    for (unsigned i = 0; i < 200000; i++) {
        uint32_t cons = smmu_read32(SMMU_CMDQ_CONS);
        uint32_t error = smmu_read32(SMMU_GERROR);
        uint32_t ack = smmu_read32(SMMU_GERRORN);
        if ((cons & SMMU_CMDQ_CONS_ERR) || ((error ^ ack) & SMMU_GERROR_ERR_MASK))
            return -EIO;
        if (cons == prod)
            return 0;
        udelay(1);
    }
    return -ETIMEDOUT;
}

static int smmu_cmd(uint64_t cmd0, uint64_t cmd1)
{
    uint32_t mask = SMMU_Q_ENTRIES - 1;
    uint32_t prod = g_smmu.cmd_prod;
    uint64_t *entry = g_smmu.cmdq + (prod & mask) * 2;
    entry[0] = cmd0;
    entry[1] = cmd1;
    arch_dma_sync_for_device(entry, 16);
    prod = (prod + 1) & ((SMMU_Q_ENTRIES << 1) - 1);
    g_smmu.cmd_prod = prod;
    smmu_write32(SMMU_CMDQ_PROD, prod);
    return smmu_cmdq_wait(prod);
}

static int smmu_cmd_sync(void)
{
    return smmu_cmd(SMMU_CMD_SYNC | SMMU_CMD_SYNC_SEV |
                    SMMU_CMD_SYNC_ISH | SMMU_CMD_SYNC_OIWB, 0);
}

static int smmu_cfgi_all(void)
{
    int ret = smmu_cmd(SMMU_CMD_CFGI_ALL, 31);
    return ret ? ret : smmu_cmd_sync();
}

static int smmu_cfgi_ste(uint16_t sid)
{
    int ret = smmu_cmd(SMMU_CMD_CFGI_STE | ((uint64_t)sid << 32), 1);
    return ret ? ret : smmu_cmd_sync();
}

static int smmu_tlbi_asid(uint16_t asid)
{
    int ret = smmu_cmd(SMMU_CMD_TLBI_NH_ASID | ((uint64_t)asid << 48), 0);
    return ret ? ret : smmu_cmd_sync();
}

static int smmu_tlbi_all(void)
{
    int ret = smmu_cmd(SMMU_CMD_TLBI_NSNH_ALL, 0);
    return ret ? ret : smmu_cmd_sync();
}

static int smmu_route_lookup(uint32_t pci_id, uint16_t *sid)
{
    uint16_t segment = (uint16_t)(pci_id >> 16);
    uint32_t requester = pci_id & 0xffffU;
    for (uint32_t i = 0; i < g_smmu.route_count; i++) {
        const struct smmu_route *route = &g_smmu.routes[i];
        if (route->segment != segment ||
            requester < route->input_base ||
            requester - route->input_base >= route->id_count)
            continue;
        uint32_t out = route->single
                           ? route->output_base
                           : route->output_base +
                                 (requester - route->input_base);
        if (out >= (1U << g_smmu.sid_bits))
            return -ERANGE;
        *sid = (uint16_t)out;
        return 0;
    }
    return -ENODEV;
}

static void smmu_make_bypass(uint64_t *ste)
{
    memset(ste, 0, 64);
    ste[0] = SMMU_STE_V | SMMU_STE_CFG_BYPASS;
}

static uint64_t *smmu_ste_ptr(uint16_t sid, int alloc)
{
    if (g_smmu.linear)
        return g_smmu.linear_stes + (uint64_t)sid * 8U;
    if (sid >= g_smmu.l1_count * SMMU_L2_STES)
        return NULL;
    uint32_t group = sid / SMMU_L2_STES;
    uint32_t index = sid % SMMU_L2_STES;
    uint64_t entry = g_smmu.l1[group];
    uint64_t l2_pa = entry & SMMU_STE_S1CTXPTR_MASK;
    if (!l2_pa) {
        if (!alloc)
            return NULL;
        void *l2;
        uint64_t pa = smmu_alloc(SMMU_L2_BYTES, &l2);
        if (!pa)
            return NULL;
        memcpy(l2, g_smmu.bypass, SMMU_L2_BYTES);
        arch_dma_sync_for_device(l2, SMMU_L2_BYTES);
        g_smmu.l1[group] = pa | (SMMU_STRTAB_SPLIT + 1);
        arch_dma_sync_for_device(&g_smmu.l1[group], 8);
        l2_pa = pa;
    }
    uint64_t *l2 = smmu_phys_to_virt(l2_pa);
    return l2 ? l2 + (uint64_t)index * 8U : NULL;
}

static void smmu_build_cd(struct smmu_domain *domain)
{
    unsigned ips = g_smmu.idr5 & 7U;
    if (ips > 5U)
        ips = 5U;
    memset(domain->cd, 0, PAGE_SIZE);
    domain->cd[0] = SMMU_CD_T0SZ_48 | SMMU_CD_TG0_4K |
                    SMMU_CD_IRGN0_WBWA | SMMU_CD_ORGN0_WBWA |
                    SMMU_CD_SH0_IS | SMMU_CD_EPD1 | SMMU_CD_V |
                    SMMU_CD_IPS(ips) | SMMU_CD_AA64 | SMMU_CD_R |
                    SMMU_CD_A | SMMU_CD_ASET | SMMU_CD_ASID(domain->asid);
    domain->cd[1] = domain->ttbr_pa & SMMU_CD_TTB0_MASK;
    domain->cd[3] = SMMU_MAIR_DEFAULT;
    arch_dma_sync_for_device(domain->cd, PAGE_SIZE);
}

static int smmu_write_ste(uint16_t sid, const uint64_t *values)
{
    uint64_t *ste = smmu_ste_ptr(sid, 1);
    if (!ste) {
        /* A lazily allocated L2 table changed the L1 entry: invalidate all. */
        return -ENOMEM;
    }
    memcpy(ste, values, 64);
    arch_dma_sync_for_device(ste, 64);
    int ret = smmu_cfgi_ste(sid);
    return ret ? ret : smmu_cfgi_all();
}

static int smmu_attach_device(uint32_t pci_id, int owner)
{
    if (!g_smmu.ready || !owner)
        return -EOPNOTSUPP;
    uint16_t sid;
    int ret = smmu_route_lookup(pci_id, &sid);
    if (ret)
        return ret;
    mutex_lock(&g_smmu.lock);
    for (struct smmu_domain *other = g_smmu.domains; other; other = other->next) {
        if (other->owner == owner)
            continue;
        for (struct smmu_requester *r = other->requesters; r; r = r->next) {
            if (r->requester == pci_id) {
                mutex_unlock(&g_smmu.lock);
                return -EBUSY;
            }
        }
    }
    struct smmu_domain *domain = NULL;
    for (struct smmu_domain *d = g_smmu.domains; d; d = d->next)
        if (d->owner == owner) { domain = d; break; }
    if (!domain) {
        domain = kcalloc(1, sizeof(*domain));
        if (!domain) { ret = -ENOMEM; goto out; }
        void *cd;
        uint64_t cd_pa = smmu_alloc(PAGE_SIZE, &cd);
        void *ttbr;
        uint64_t ttbr_pa = smmu_alloc(PAGE_SIZE, &ttbr);
        if (!cd_pa || !ttbr_pa) {
            if (cd_pa)
                pfa_free_page(phys_to_pfn(cd_pa & SMMU_PAGE_MASK));
            if (ttbr_pa)
                pfa_free_page(phys_to_pfn(ttbr_pa & SMMU_PAGE_MASK));
            kfree(domain);
            ret = -ENOMEM;
            goto out;
        }
        domain->owner = owner;
        domain->cd = cd;
        domain->cd_pa = cd_pa;
        domain->ttbr = ttbr;
        domain->ttbr_pa = ttbr_pa;
        domain->asid = g_smmu.next_asid++;
        if (!domain->asid)
            domain->asid = g_smmu.next_asid++;
        if (!(g_smmu.idr0 & (1U << 12)))
            domain->asid &= 0xffU;
        if (!domain->asid)
            domain->asid = 1;
        smmu_build_cd(domain);
        domain->next = g_smmu.domains;
        g_smmu.domains = domain;
    }
    int present = 0;
    for (struct smmu_requester *r = domain->requesters; r; r = r->next)
        if (r->requester == pci_id) { present = 1; break; }
    if (!present) {
        struct smmu_requester *r = kmalloc(sizeof(*r));
        if (!r) { ret = -ENOMEM; goto out; }
        r->requester = pci_id;
        r->sid = sid;
        r->next = domain->requesters;
        domain->requesters = r;
    }
    uint64_t ste[8];
    memset(ste, 0, sizeof(ste));
    ste[0] = SMMU_STE_V | SMMU_STE_CFG_S1 |
             (domain->cd_pa & SMMU_STE_S1CTXPTR_MASK);
    /* No S1STALLD: a stalled fault needs a RESUME fabric that this provider
     * does not implement, and QEMU rejects the configuration outright. */
    ste[1] = SMMU_STE_1_S1DSS_SSID0 | SMMU_STE_1_S1CIR_WBRA |
             SMMU_STE_1_S1COR_WBRA | SMMU_STE_1_S1CSH_ISH;
    ret = smmu_write_ste(sid, ste);
    if (ret && !present) {
        /* The STE still bypasses; do not leave a half-attached requester in
         * the domain's map/unmap membership set. */
        for (struct smmu_requester **at = &domain->requesters; *at;
             at = &(*at)->next) {
            if ((*at)->requester != pci_id)
                continue;
            struct smmu_requester *dead = *at;
            *at = dead->next;
            kfree(dead);
            break;
        }
    }
out:
    mutex_unlock(&g_smmu.lock);
    return ret;
}

static struct smmu_domain *smmu_find_domain(int owner)
{
    for (struct smmu_domain *d = g_smmu.domains; d; d = d->next)
        if (d->owner == owner)
            return d;
    return NULL;
}

static int smmu_detach_device(uint32_t pci_id, int owner)
{
    if (!g_smmu.ready)
        return -EOPNOTSUPP;
    uint16_t sid;
    int ret = smmu_route_lookup(pci_id, &sid);
    if (ret)
        return ret;
    mutex_lock(&g_smmu.lock);
    struct smmu_domain *domain = smmu_find_domain(owner);
    ret = -ENODEV;
    if (!domain)
        goto out;
    for (struct smmu_requester **at = &domain->requesters; *at;
         at = &(*at)->next) {
        if ((*at)->requester != pci_id)
            continue;
        struct smmu_requester *dead = *at;
        *at = dead->next;
        kfree(dead);
        ret = 0;
        break;
    }
    if (ret)
        goto out;
    uint64_t bypass[8];
    smmu_make_bypass(bypass);
    ret = smmu_write_ste(sid, bypass);
out:
    mutex_unlock(&g_smmu.lock);
    return ret;
}

static uint64_t smmu_page_alloc(void)
{
    void *page;
    uint64_t pa = smmu_alloc(PAGE_SIZE, &page);
    (void)page;
    return pa;
}

static uint64_t *smmu_next_table(uint64_t *table, unsigned index)
{
    uint64_t entry = table[index];
    if (entry & SMMU_PTE_TABLE)
        return smmu_phys_to_virt(entry & SMMU_PAGE_MASK);
    uint64_t pa = smmu_page_alloc();
    if (!pa)
        return NULL;
    table[index] = pa | SMMU_PTE_TABLE;
    arch_dma_sync_for_device(&table[index], sizeof(table[index]));
    return smmu_phys_to_virt(pa);
}

static int smmu_iova_reserve(struct smmu_domain *domain, uint64_t bytes,
                             uint64_t *out)
{
    uint64_t at = SMMU_IOVA_BASE;
    struct smmu_iova *prev = NULL;
    for (struct smmu_iova *used = domain->iova; used; used = used->next) {
        if (used->start >= at + bytes)
            break;
        if (used->end + 1 > at)
            at = used->end + 1;
        prev = used;
    }
    if (at > SMMU_MAX_IOVA || bytes > SMMU_MAX_IOVA - at)
        return -ENOSPC;
    struct smmu_iova *range = kmalloc(sizeof(*range));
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

static void smmu_iova_release(struct smmu_domain *domain, uint64_t start,
                              uint64_t end)
{
    for (struct smmu_iova **at = &domain->iova; *at; at = &(*at)->next) {
        if ((*at)->start == start && (*at)->end == end) {
            struct smmu_iova *dead = *at;
            *at = dead->next;
            kfree(dead);
            return;
        }
    }
}

static void smmu_clear_mapping(struct smmu_domain *domain, uint64_t iova,
                               uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint64_t va = iova + (uint64_t)i * PAGE_SIZE;
        uint64_t *l1 = (uint64_t *)domain->ttbr;
        uint64_t entry = l1[(va >> 39) & 511];
        uint64_t *l2 = (entry & SMMU_PTE_TABLE)
                           ? smmu_phys_to_virt(entry & SMMU_PAGE_MASK) : NULL;
        entry = l2 ? l2[(va >> 30) & 511] : 0;
        uint64_t *l3 = (entry & SMMU_PTE_TABLE)
                           ? smmu_phys_to_virt(entry & SMMU_PAGE_MASK) : NULL;
        entry = l3 ? l3[(va >> 21) & 511] : 0;
        uint64_t *pt = (entry & SMMU_PTE_TABLE)
                           ? smmu_phys_to_virt(entry & SMMU_PAGE_MASK) : NULL;
        if (pt) {
            pt[(va >> 12) & 511] = 0;
            arch_dma_sync_for_device(&pt[(va >> 12) & 511], sizeof(uint64_t));
        }
    }
}

static int smmu_map_pages(uint32_t pci_id, int owner, const pfn_t *pages,
                          uint32_t count, uint64_t *iova)
{
    if (!g_smmu.ready || !pages || !count || !iova)
        return -EINVAL;
    uint64_t base = 0;
    int ret = 0;
    mutex_lock(&g_smmu.lock);
    struct smmu_domain *domain = smmu_find_domain(owner);
    if (!domain) { ret = -ENODEV; goto out; }
    int member = 0;
    for (struct smmu_requester *r = domain->requesters; r; r = r->next)
        if (r->requester == pci_id) { member = 1; break; }
    if (!member) { ret = -ENODEV; goto out; }
    ret = smmu_iova_reserve(domain, (uint64_t)count * PAGE_SIZE, &base);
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
        uint64_t *l2 = smmu_next_table(domain->ttbr, (va >> 39) & 511);
        uint64_t *l3 = l2 ? smmu_next_table(l2, (va >> 30) & 511) : NULL;
        uint64_t *pt = l3 ? smmu_next_table(l3, (va >> 21) & 511) : NULL;
        if (!pt) { ret = -ENOMEM; break; }
        unsigned index = (va >> 12) & 511;
        if (pt[index] & SMMU_PTE_PAGE) { ret = -EEXIST; break; }
        pt[index] = (pa & SMMU_PAGE_MASK) | SMMU_PTE_PAGE | SMMU_PTE_AF |
                    SMMU_PTE_SH_IS | SMMU_PTE_AP_UNPRIV |
                    SMMU_PTE_ATTR_NORMAL | SMMU_PTE_XN;
        arch_dma_sync_for_device(&pt[index], sizeof(pt[index]));
    }
    if (ret) {
        smmu_clear_mapping(domain, base, mapped);
        smmu_iova_release(domain, base,
                          base + (uint64_t)count * PAGE_SIZE - 1);
        goto out;
    }
    arch_dma_sync_for_device(domain->ttbr, PAGE_SIZE);
    ret = smmu_tlbi_asid(domain->asid);
    if (!ret) {
        *iova = base;
    } else {
        smmu_iova_release(domain, base,
                          base + (uint64_t)count * PAGE_SIZE - 1);
    }
out:
    mutex_unlock(&g_smmu.lock);
    return ret;
}

static int smmu_unmap_pages(uint32_t pci_id, int owner, uint64_t iova,
                            uint32_t count)
{
    if (!g_smmu.ready || !count)
        return -EINVAL;
    int ret = 0;
    mutex_lock(&g_smmu.lock);
    struct smmu_domain *domain = smmu_find_domain(owner);
    if (!domain) { ret = -ENODEV; goto out; }
    int member = 0;
    for (struct smmu_requester *r = domain->requesters; r; r = r->next)
        if (r->requester == pci_id) { member = 1; break; }
    if (!member) { ret = -ENODEV; goto out; }
    smmu_clear_mapping(domain, iova, count);
    arch_dma_sync_for_device(domain->ttbr, PAGE_SIZE);
    smmu_iova_release(domain, iova, iova + (uint64_t)count * PAGE_SIZE - 1);
    ret = smmu_tlbi_asid(domain->asid);
out:
    mutex_unlock(&g_smmu.lock);
    return ret;
}

static int smmu_fault_poll(uint32_t pci_id, int owner,
                           struct iommu_fault *fault)
{
    (void)pci_id;
    (void)owner;
    if (!g_smmu.ready || !fault || !g_smmu.page1 || !g_smmu.evtq)
        return -EINVAL;
    *fault = (struct iommu_fault){0};
    uint32_t head = *(volatile uint32_t *)(g_smmu.page1 + SMMU_EVTQ_CONS);
    uint32_t tail = *(volatile uint32_t *)(g_smmu.page1 + SMMU_EVTQ_PROD);
    while (head != tail) {
        uint64_t *event = g_smmu.evtq +
                          (head & (SMMU_Q_ENTRIES - 1)) * 4;
        arch_dma_sync_for_cpu(event, 32);
        uint32_t id = (uint32_t)(event[0] & 0xffU);
        if (id >= 0x10 && id <= 0x13) {
            fault->count++;
            fault->iova = event[2];
            fault->cause = id;
            fault->blocked = 1;
        }
        head = (head + 1) & ((SMMU_Q_ENTRIES << 1) - 1);
    }
    if (fault->count) {
        *(volatile uint32_t *)(g_smmu.page1 + SMMU_EVTQ_CONS) = head;
        __sync_synchronize();
        g_smmu.fault_count += fault->count;
    }
    return 0;
}

struct smmu_kernel_requester {
    struct smmu_kernel_requester *next;
    uint32_t pci_id;
};

struct smmu_kernel_domain {
    device_t *device;
    uint32_t pci_id;
    int owner;
    bool attached;
};

static int g_smmu_native_owner = -1;
static struct smmu_kernel_requester *g_smmu_kernel_requesters;

static bool smmu_kernel_reserved_locked(uint32_t pci_id)
{
    for (struct smmu_kernel_requester *r = g_smmu_kernel_requesters; r;
         r = r->next)
        if (r->pci_id == pci_id)
            return true;
    return false;
}

static void smmu_kernel_unreserve_locked(uint32_t pci_id)
{
    for (struct smmu_kernel_requester **at = &g_smmu_kernel_requesters; *at;
         at = &(*at)->next) {
        if ((*at)->pci_id != pci_id)
            continue;
        struct smmu_kernel_requester *dead = *at;
        *at = dead->next;
        kfree(dead);
        return;
    }
}

static void smmu_free_table(uint64_t pa, int level)
{
    uint64_t *table = smmu_phys_to_virt(pa);
    if (!table)
        return;
    if (level > 0) {
        for (unsigned i = 0; i < 512; i++)
            if (table[i] & SMMU_PTE_TABLE)
                smmu_free_table(table[i] & SMMU_PAGE_MASK, level - 1);
    }
    pfa_free_page(phys_to_pfn(pa & SMMU_PAGE_MASK));
}

static void smmu_destroy_domain(int owner)
{
    struct smmu_domain **link = &g_smmu.domains;
    while (*link && (*link)->owner != owner)
        link = &(*link)->next;
    struct smmu_domain *domain = *link;
    if (!domain)
        return;
    *link = domain->next;
    while (domain->requesters) {
        struct smmu_requester *dead = domain->requesters;
        domain->requesters = dead->next;
        kfree(dead);
    }
    while (domain->iova) {
        struct smmu_iova *dead = domain->iova;
        domain->iova = dead->next;
        kfree(dead);
    }
    if (domain->ttbr_pa)
        smmu_free_table(domain->ttbr_pa, 3);
    if (domain->cd_pa)
        pfa_free_page(phys_to_pfn(domain->cd_pa & SMMU_PAGE_MASK));
    kfree(domain);
}

static bool smmu_requester_in_use_locked(uint32_t pci_id)
{
    for (struct smmu_domain *d = g_smmu.domains; d; d = d->next)
        for (struct smmu_requester *r = d->requesters; r; r = r->next)
            if (r->requester == pci_id)
                return true;
    return false;
}

static int smmu_kernel_map(void *opaque, uint64_t physical,
                           enum driver_dma_direction direction,
                           uint64_t *address, bool *needs_unmap)
{
    (void)direction;
    struct smmu_kernel_domain *context = opaque;
    if (!address || (physical & (PAGE_SIZE - 1U)))
        return -EINVAL;
    pfn_t pfn = phys_to_pfn(physical);
    if (pfn == PFN_NONE)
        return -EINVAL;
    uint64_t iova = 0;
    int ret = smmu_map_pages(context->pci_id, context->owner, &pfn, 1, &iova);
    if (ret)
        return ret;
    *address = iova;
    if (needs_unmap)
        *needs_unmap = true;
    return 0;
}

static int smmu_kernel_unmap(void *opaque, uint64_t address,
                             enum driver_dma_direction direction)
{
    (void)direction;
    struct smmu_kernel_domain *context = opaque;
    return smmu_unmap_pages(context->pci_id, context->owner, address, 1);
}

static int smmu_kernel_deactivate(void *opaque)
{
    struct smmu_kernel_domain *context = opaque;
    if (pci_cfg_read16(context->device, 0x04) & 4)
        return -EBUSY;
    if (!context->attached)
        return 0;
    int ret = smmu_detach_device(context->pci_id, context->owner);
    if (!ret)
        context->attached = false;
    return ret;
}

static void smmu_kernel_release(void *opaque)
{
    struct smmu_kernel_domain *context = opaque;
    if (!context)
        return;
    if (context->attached)
        (void)smmu_detach_device(context->pci_id, context->owner);
    mutex_lock(&g_smmu.lock);
    smmu_destroy_domain(context->owner);
    smmu_kernel_unreserve_locked(context->pci_id);
    mutex_unlock(&g_smmu.lock);
    kfree(context);
}

static int smmu_domain_alloc(struct device *dev, struct driver_dma_domain **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!dev)
        return -EINVAL;
    if (!g_smmu.ready)
        return -ENODEV;
    if (dev->user_owned)
        return -EBUSY;
    uint16_t segment = 0;
    unsigned bus, slot, function;
    int ret = pci_device_location_segment(dev, &segment, &bus, &slot,
                                          &function);
    if (ret)
        return ret;
    if (bus > 255 || slot > 31 || function > 7)
        return -EINVAL;
    uint16_t requester = (uint16_t)((bus << 8) | (slot << 3) | function);
    uint32_t pci_id = iommu_pci_id(segment, requester);
    uint16_t sid = 0;
    ret = smmu_route_lookup(pci_id, &sid);
    if (ret)
        return ret;
    if (pci_cfg_read16(dev, 0x04) & 4)
        return -EBUSY;

    struct smmu_kernel_domain *context = kcalloc(1, sizeof(*context));
    struct smmu_kernel_requester *req = kcalloc(1, sizeof(*req));
    if (!context || !req) {
        kfree(context);
        kfree(req);
        return -ENOMEM;
    }
    mutex_lock(&g_smmu.lock);
    if (smmu_requester_in_use_locked(pci_id) ||
        smmu_kernel_reserved_locked(pci_id)) {
        mutex_unlock(&g_smmu.lock);
        kfree(context);
        kfree(req);
        return -EBUSY;
    }
    if (g_smmu_native_owner == (int)0x80000000U) {
        mutex_unlock(&g_smmu.lock);
        kfree(context);
        kfree(req);
        return -ENOSPC;
    }
    req->pci_id = pci_id;
    req->next = g_smmu_kernel_requesters;
    g_smmu_kernel_requesters = req;
    context->owner = --g_smmu_native_owner;
    context->pci_id = pci_id;
    context->device = dev;
    mutex_unlock(&g_smmu.lock);

    ret = smmu_attach_device(pci_id, context->owner);
    if (ret) {
        mutex_lock(&g_smmu.lock);
        smmu_destroy_domain(context->owner);
        smmu_kernel_unreserve_locked(pci_id);
        mutex_unlock(&g_smmu.lock);
        kfree(context);
        return ret;
    }
    context->attached = true;

    const struct driver_dma_managed_ops ops = {
        .map_page = smmu_kernel_map,
        .unmap_page = smmu_kernel_unmap,
        .deactivate = smmu_kernel_deactivate,
        .release = smmu_kernel_release,
    };
    struct driver_dma_domain *domain = NULL;
    ret = driver_dma_domain_create_managed(dev, &ops, context, &domain);
    if (ret) {
        (void)smmu_detach_device(pci_id, context->owner);
        mutex_lock(&g_smmu.lock);
        smmu_destroy_domain(context->owner);
        smmu_kernel_unreserve_locked(pci_id);
        mutex_unlock(&g_smmu.lock);
        kfree(context);
        return ret;
    }
    *out = domain;
    return 0;
}

static bool smmu_routes(uint32_t pci_id)
{
    uint16_t sid;
    return g_smmu.ready && smmu_route_lookup(pci_id, &sid) == 0;
}

static int smmu_iotlb_sync(uint32_t pci_id, int owner)
{
    (void)pci_id;
    (void)owner;
    if (!g_smmu.ready)
        return -EOPNOTSUPP;
    mutex_lock(&g_smmu.lock);
    int ret = smmu_tlbi_all();
    mutex_unlock(&g_smmu.lock);
    return ret;
}

static const struct iommu_ops arm_smmu_v3_ops = {
    .name = "arm-smmu-v3",
    .routes = smmu_routes,
    .attach_device = smmu_attach_device,
    .detach_device = smmu_detach_device,
    .map_pages = smmu_map_pages,
    .unmap_pages = smmu_unmap_pages,
    .fault_poll = smmu_fault_poll,
    .domain_alloc = smmu_domain_alloc,
    .iotlb_sync = smmu_iotlb_sync,
};

static int iort_read_u32(const acpi_table_t *table, size_t off, uint32_t *out)
{
    uint64_t value = 0;
    if (off + 4 > table->length)
        return -EINVAL;
    acpi_table_read(table, off, 4, &value);
    *out = (uint32_t)value;
    return 0;
}

static int iort_read_u64(const acpi_table_t *table, size_t off, uint64_t *out)
{
    if (off + 8 > table->length)
        return -EINVAL;
    return acpi_table_read(table, off, 8, out) == ACPI_OK ? 0 : -EINVAL;
}

static int iort_read_u16(const acpi_table_t *table, size_t off, uint16_t *out)
{
    uint64_t value = 0;
    if (off + 2 > table->length)
        return -EINVAL;
    if (acpi_table_read(table, off, 2, &value) != ACPI_OK)
        return -EINVAL;
    *out = (uint16_t)value;
    return 0;
}

/* Walk the ACPI IORT node array.  A PCI root-complex ID mapping that targets
 * the selected SMMUv3 node contributes one route; the SMMU's own ID mappings
 * are for MSI/ITS translation and are deliberately not treated as routes. */
static int smmu_parse_iort(const acpi_table_t *table, size_t smmu_node,
                           uint64_t *base, uint32_t *sid_bits)
{
    uint32_t node_count = 0, node_offset = 0;
    if (iort_read_u32(table, 36, &node_count) ||
        iort_read_u32(table, 40, &node_offset))
        return -EINVAL;
    if (node_offset < 44 || node_offset >= table->length)
        return -EINVAL;

    int selected = -1;
    size_t off = node_offset;
    for (uint32_t i = 0; i < node_count; i++) {
        if (off + 16 > table->length)
            return -EINVAL;
        uint8_t type = table->data[off];
        uint16_t length = 0;
        if (iort_read_u16(table, off + 1, &length) < 0)
            return -EINVAL;
        if (length < 16 || off + length > table->length)
            return -EINVAL;
        if (type == 0x04 && length >= 68) {
            uint64_t address = 0;
            iort_read_u64(table, off + 16, &address);
            if (address) {
                if (selected < 0) {
                    selected = (int)i;
                    *base = address;
                    smmu_node = off;
                }
            }
        }
        off += length;
    }
    if (selected < 0 || !smmu_node)
        return -ENODEV;

    *sid_bits = 0;
    off = node_offset;
    for (uint32_t i = 0; i < node_count; i++) {
        uint8_t type = table->data[off];
        uint16_t length = 0;
        if (iort_read_u16(table, off + 1, &length) < 0)
            return -EINVAL;
        uint32_t mapping_count = 0, mapping_offset = 0;
        iort_read_u32(table, off + 8, &mapping_count);
        iort_read_u32(table, off + 12, &mapping_offset);
        if (type == 0x02 && mapping_count && mapping_offset) {
            uint32_t segment = 0;
            iort_read_u32(table, off + 28, &segment);
            size_t map = off + mapping_offset;
            for (uint32_t m = 0; m < mapping_count; m++, map += 20) {
                if (map + 20 > off + length)
                    break;
                uint32_t input = 0, id_count = 0, output = 0, ref = 0;
                uint32_t flags = 0;
                iort_read_u32(table, map, &input);
                iort_read_u32(table, map + 4, &id_count);
                iort_read_u32(table, map + 8, &output);
                iort_read_u32(table, map + 12, &ref);
                iort_read_u32(table, map + 16, &flags);
                if (ref != smmu_node ||
                    g_smmu.route_count >= SMMU_MAX_ROUTES)
                    continue;
                struct smmu_route *route = &g_smmu.routes[g_smmu.route_count++];
                route->segment = (uint16_t)segment;
                route->input_base = input;
                /* IORT stores the number of IDs minus one. */
                route->id_count = id_count + 1U;
                route->output_base = output;
                route->single = (flags & 1U) != 0;
            }
        }
        off += length;
    }
    return g_smmu.route_count ? 0 : -ENODEV;
}

int arm_smmu_v3_init(void)
{
    if (g_smmu.ready)
        return 0;
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return -ENODEV;
    acpi_table_t table;
    if (acpi_table_find(acpi, "IORT", 0, &table) != ACPI_OK)
        return -ENODEV;

    uint64_t base = 0;
    uint32_t sid_bits = 0;
    memset(&g_smmu, 0, sizeof(g_smmu));
    int ret = smmu_parse_iort(&table, 0, &base, &sid_bits);
    acpi_table_release(acpi, &table);
    if (ret)
        return ret;

    void *regs = arch_device_map_mmio(base, 0x1000, 0);
    if (!regs)
        return -ENOMEM;
    g_smmu.regs = regs;
    g_smmu.base = (uintptr_t)base;
    g_smmu.page1 = arch_device_map_mmio(base + 0x10000, 0x1000, 0);
    mutex_init(&g_smmu.lock);
    g_smmu.idr0 = smmu_read32(SMMU_IDR0);
    g_smmu.idr1 = smmu_read32(SMMU_IDR1);
    g_smmu.idr5 = smmu_read32(SMMU_IDR5);
    g_smmu.sid_bits = g_smmu.idr1 & 0x3fU;
    if (sid_bits > g_smmu.sid_bits)
        g_smmu.sid_bits = sid_bits;
    if (!g_smmu.sid_bits || g_smmu.sid_bits > SMMU_MAX_SID_BITS)
        return -EOPNOTSUPP;
    if (!(g_smmu.idr0 & (1U << 1)) ||                /* stage 1 */
        ((g_smmu.idr0 >> 2) & 3U) < 2U ||            /* AArch64 tables */
        !(g_smmu.idr5 & (1U << 4)))                  /* 4 KiB granule */
        return -EOPNOTSUPP;
    if (g_smmu.idr1 & ((1U << 30) | (1U << 29)))     /* preset tables/queues */
        return -EBUSY;

    /* Command queue. */
    void *cmdq;
    g_smmu.cmdq_pa = smmu_alloc(SMMU_CMDQ_BYTES, &cmdq);
    if (!g_smmu.cmdq_pa)
        return -ENOMEM;
    g_smmu.cmdq = cmdq;
    /* Event queue is optional; some integrations expose only page 0. */
    if (g_smmu.page1) {
        void *evtq;
        g_smmu.evtq_pa = smmu_alloc(SMMU_EVTQ_BYTES, &evtq);
        if (g_smmu.evtq_pa)
            g_smmu.evtq = evtq;
    }

    /* Stream table: a shared BYPASS L2 template is enough until a StreamID is
     * attached, when it is replaced by a private copy. */
    if (((g_smmu.idr0 >> 27) & 3U) == 1U) {
        g_smmu.l1_count = 1U << (g_smmu.sid_bits > SMMU_STRTAB_SPLIT
                                     ? g_smmu.sid_bits - SMMU_STRTAB_SPLIT : 0);
        if (g_smmu.l1_count > (1U << 17))
            g_smmu.l1_count = 1U << 17;
        void *l1;
        g_smmu.l1_pa = smmu_alloc((size_t)g_smmu.l1_count * 8U, &l1);
        void *bypass;
        g_smmu.bypass_pa = smmu_alloc(SMMU_L2_BYTES, &bypass);
        if (!g_smmu.l1_pa || !g_smmu.bypass_pa)
            return -ENOMEM;
        g_smmu.l1 = l1;
        g_smmu.bypass = bypass;
        for (uint32_t i = 0; i < SMMU_L2_STES; i++)
            smmu_make_bypass(g_smmu.bypass + (uint64_t)i * 8U);
        arch_dma_sync_for_device(g_smmu.bypass, SMMU_L2_BYTES);
        for (uint32_t i = 0; i < g_smmu.l1_count; i++)
            g_smmu.l1[i] = g_smmu.bypass_pa | (SMMU_STRTAB_SPLIT + 1);
        arch_dma_sync_for_device(g_smmu.l1, (size_t)g_smmu.l1_count * 8U);
    } else {
        /* A linear table cannot use the shared-bypass trick and has to exist
         * in one physically contiguous allocation.  Refuse a table larger
         * than this allocator can serve instead of silently truncating SIDs. */
        if (g_smmu.sid_bits > 16U)
            return -EOPNOTSUPP;
        g_smmu.linear = 1;
        size_t bytes = ((size_t)1 << g_smmu.sid_bits) * 64U;
        void *stes;
        g_smmu.linear_pa = smmu_alloc(bytes, &stes);
        if (!g_smmu.linear_pa)
            return -ENOMEM;
        g_smmu.linear_stes = stes;
        for (size_t i = 0; i < ((size_t)1 << g_smmu.sid_bits); i++)
            smmu_make_bypass(g_smmu.linear_stes + i * 8U);
        arch_dma_sync_for_device(g_smmu.linear_stes, bytes);
    }

    /* Disable any inherited configuration before reprogramming it. */
    uint32_t cr0 = smmu_read32(SMMU_CR0);
    if (cr0 & SMMU_CR0_SMMUEN)
        (void)smmu_gbpa_update(SMMU_GBPA_ABORT, 0);
    ret = smmu_set_cr0(0);
    if (ret)
        return ret;
    smmu_write32(SMMU_CR1, SMMU_CR1_WB_ISH);
    smmu_write32(SMMU_CR2, SMMU_CR2_PTM_RECINVSID);

    if (g_smmu.linear) {
        smmu_write64(SMMU_STRTAB_BASE,
                     g_smmu.linear_pa | SMMU_Q_BASE_RWA);
        smmu_write32(SMMU_STRTAB_BASE_CFG, g_smmu.sid_bits);
    } else {
        uint32_t log2size = 0;
        while ((1U << log2size) < g_smmu.l1_count)
            log2size++;
        smmu_write64(SMMU_STRTAB_BASE, g_smmu.l1_pa | SMMU_Q_BASE_RWA);
        smmu_write32(SMMU_STRTAB_BASE_CFG,
                     (1U << 16) | (SMMU_STRTAB_SPLIT << 6) |
                         (log2size + SMMU_STRTAB_SPLIT));
    }
    smmu_write64(SMMU_CMDQ_BASE,
                 (g_smmu.cmdq_pa & SMMU_Q_BASE_ADDR_MASK) |
                     SMMU_Q_BASE_RWA | SMMU_Q_ENTRY_LOG2);
    smmu_write32(SMMU_CMDQ_PROD, 0);
    smmu_write32(SMMU_CMDQ_CONS, 0);
    ret = smmu_set_cr0(SMMU_CR0_CMDQEN);
    if (ret)
        return ret;
    ret = smmu_cfgi_all();
    if (ret)
        return ret;
    ret = smmu_tlbi_all();
    if (ret)
        return ret;

    if (g_smmu.evtq && g_smmu.page1) {
        smmu_write64(SMMU_EVTQ_BASE,
                     (g_smmu.evtq_pa & SMMU_Q_BASE_ADDR_MASK) |
                         SMMU_Q_BASE_RWA | SMMU_Q_ENTRY_LOG2);
        *(volatile uint32_t *)(g_smmu.page1 + SMMU_EVTQ_PROD) = 0;
        *(volatile uint32_t *)(g_smmu.page1 + SMMU_EVTQ_CONS) = 0;
        __sync_synchronize();
        ret = smmu_set_cr0(SMMU_CR0_CMDQEN | SMMU_CR0_EVTQEN);
        if (ret)
            return ret;
    }
    ret = smmu_gbpa_update(0, SMMU_GBPA_ABORT);
    if (ret)
        return ret;
    ret = smmu_set_cr0(SMMU_CR0_SMMUEN | SMMU_CR0_CMDQEN |
                       (g_smmu.evtq && g_smmu.page1 ? SMMU_CR0_EVTQEN : 0));
    if (ret)
        return ret;
    (void)smmu_read32(SMMU_GERRORN);

    g_smmu.next_asid = 1;
    g_smmu.ready = 1;
    ret = iommu_register_provider(&arm_smmu_v3_ops);
    if (ret && ret != -EEXIST)
        return ret;
    klog_event(KLOG_INFO, NULL, "SMMUv3: DMA remapping at 0x%lx routes=%u SID bits=%u\n",
               (unsigned long)base, g_smmu.route_count, g_smmu.sid_bits);
    return 0;
}
#endif /* CONFIG_AARCH64 */
