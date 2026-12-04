/*
 * RISC-V IOMMU PCI driver.
 *
 * QEMU 10 exposes riscv-iommu-pci (vendor 1b36/device 0014).  This
 * driver assigns the BAR, then performs a full software-init of the
 * device per the RISC-V IOMMU spec 1.0 / QEMU implementation:
 *
 *   - allocates DDT page, per-device DC page, command queue and fault
 *     queue;
 *   - programs CQB/FQB/DDTP;
 *   - enables CQ and FQ (CQCSR/FQCSR);
 *   - installs passthrough contexts by default so existing PCI DMA keeps
 *     working;
 *   - verifies queue-on and DDTP completion, then reports the IOMMU
 *     as enabled with observable queue registers.
 *   - provides one fail-closed per-device domain for a user driver, including
 *     IOVA map/unmap, context/IOTLB invalidation and fault-queue cleanup;
 *   - exports cumulative domain/map/fault counters via riscv_iommu_get_stats()
 *     for /proc/a20/iommu.
 */
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/pci_hal.h"
#include "drivers/iommu/riscv_iommu.h"
#include "drivers/iommu/riscv_iommu_internal.h"
#include "drivers/iommu.h"
#include "drivers/dma/dma_mapping.h"
#include "drivers/iommu/iova.h"
#include "drivers/core/fence.h"
#include "core/errno.h"
#include "mm/slab.h"
#include "core/panic.h"
#include "drivers/tests/runtime_test.h"
#include "mm/frame.h"
#include "mm/vmo.h"
#include "core/defs.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/string.h"

#define RISCV_IOMMU_VENDOR 0x1b36u
#define RISCV_IOMMU_DEVICE 0x0014u

/* Register map (QEMU hw/riscv/riscv-iommu-bits.h). */
#define IOMMU_REG_CAP       0x0000u  /* 64-bit */
#define IOMMU_REG_FCTL      0x0008u
#define IOMMU_REG_DDTP      0x0010u  /* 64-bit */
#define IOMMU_REG_CQB       0x0018u  /* 64-bit */
#define IOMMU_REG_CQH       0x0020u
#define IOMMU_REG_CQT       0x0024u
#define IOMMU_REG_FQB       0x0028u  /* 64-bit */
#define IOMMU_REG_FQH       0x0030u
#define IOMMU_REG_FQT       0x0034u
#define IOMMU_REG_CQCSR     0x0048u
#define IOMMU_REG_FQCSR     0x004cu
#define IOMMU_REG_TR_REQ_IOVA 0x0258u /* 64-bit */
#define IOMMU_REG_TR_REQ_CTL  0x0260u /* 64-bit */
#define IOMMU_REG_TR_RESPONSE 0x0268u /* 64-bit */

#define IOMMU_TR_CTL_GO      (1ull << 0)
#define IOMMU_TR_CTL_NW      (1ull << 3)
#define IOMMU_TR_RESP_FAULT  (1ull << 0)
#define IOMMU_TR_RESP_PPN    0x3ffffffffffc00ull

#define IOMMU_DDTP_MODE_1LVL 2u
#define IOMMU_DDTP_BUSY     (1u << 4)
#define IOMMU_PPN_SHIFT     10u
#define IOMMU_PPN_MASK      0x3ffffffffffc00ull
#define IOMMU_LOG2SZ_MASK   0x1fu

#define IOMMU_QUEUE_ENABLE  (1u << 0)
#define IOMMU_QUEUE_ACTIVE  (1u << 16)
#define IOMMU_QUEUE_BUSY    (1u << 17)
#define IOMMU_QUEUE_ERROR    ((1u << 8) | (1u << 9) | (1u << 10))
#define IOMMU_FQ_ERROR       ((1u << 8) | (1u << 9))

#define IOMMU_CAP_SV39      (1ull << 9)
#define IOMMU_CAP_MSI_FLAT  (1ull << 22)

/* DDTE / DC formats. */
#define DDTE_VALID          (1ull << 0)
#define DC_TC_V             (1ull << 0)
#define DC_FSC_MODE_SV39    8ull
#define DC_FSC_MODE_SHIFT   60ull
/* TA.PSCID tags translation-cache entries.  With a bare G-stage the cache key
 * is (tag, GSCID, PSCID, IOVA); leaving PSCID zero for every device makes two
 * domains that map the same IOVA share each other's cached translation.  Each
 * claimed device therefore gets its own PSCID (1..IOMMU_USER_DOMAINS). */
#define DC_TA_PSCID_SHIFT   12ull

/* SV39 page-table entry bits. */
#define IOMMU_PTE_V         (1ull << 0)
#define IOMMU_PTE_R         (1ull << 1)
#define IOMMU_PTE_W         (1ull << 2)
#define IOMMU_PTE_U         (1ull << 4)
#define IOMMU_PTE_A         (1ull << 6)
#define IOMMU_PTE_D         (1ull << 7)
#define IOMMU_PTE_PPN_SHIFT 10ull

/* IOVA chosen for the translation-domain probe: 0x10000000. */
#define IOMMU_PROBE_IOVA    0x10000000ull
#define IOMMU_PROBE_BAD_IOVA 0x20000000ull

#define IOMMU_CQ_LOGSZ       7u   /* 2^(7+1) * 16 bytes = 4 KiB */
#define IOMMU_FQ_LOGSZ       6u   /* 2^(6+1) * 32 bytes = 4 KiB */
#define IOMMU_CQ_MASK        ((1u << (IOMMU_CQ_LOGSZ + 1)) - 1)
#define IOMMU_FQ_MASK        ((1u << (IOMMU_FQ_LOGSZ + 1)) - 1)

#define IOMMU_CMD_IOTINVAL   1ull
#define IOMMU_CMD_IOFENCE    2ull
#define IOMMU_CMD_IODIR      3ull
#define IOMMU_CMD_IODIR_DV   (1ull << 33)
#define IOMMU_CMD_DID_SHIFT  40u

#define IOMMU_USER_IOVA      0x01000000ull
#define IOMMU_USER_MAX_PAGES 512u

static const device_id_t riscv_iommu_ids[] = {
    { RISCV_IOMMU_VENDOR, RISCV_IOMMU_DEVICE, VENDOR_ANY, DEVICE_ANY, 0 },
    { 0, 0, 0, 0, 0 }
};

static uint64_t g_iommu_base;
static uint16_t g_iommu_segment;
static uint8_t *g_iommu_ddt;
static uint64_t *g_iommu_cq;
static uint64_t *g_iommu_fq;
static uint32_t g_iommu_dc_stride;
static uint32_t g_iommu_cq_tail;
static int g_iommu_ready;
static spinlock_t g_iommu_cq_lock = SPINLOCK_INIT;
static spinlock_t g_iommu_domain_lock = SPINLOCK_INIT;

typedef struct iommu_user_domain {
    uint16_t devid;
    int owner_pid;
    int active;
    int blocked;
    int claim_failed;
    device_t *native_device; /* pinned by its managed DMA domain */
    device_t *requester_device; /* pinned by reservation, for every owner */
    pci_requester_reservation_t *reservation;
    int isolation_error;
    bool isolated;
    uint32_t fault_queue_error;
    pfn_t root_pfn;
    pfn_t l1_pfn;
    pfn_t l0_pfn;
    uint64_t *l0;
    uint32_t mapped_count;
    struct iova_allocator iova;
    uint64_t iova_bitmap[(IOMMU_USER_MAX_PAGES + 63u) / 64u];
    /* User refs per IOVA; PFN_NONE for RAM retained by a native mapping. */
    pfn_t pinned[IOMMU_USER_MAX_PAGES];
    uint64_t fault_count;
    uint32_t last_cause;
    uint64_t last_iova;
} iommu_user_domain_t;

/* One translation domain per claimed device.  A domain is owned by the
 * (devid, pid) pair that claimed it; different devices may be owned by
 * different processes at the same time, and each has its own page table, so
 * their IOVA spaces are independent.  The table is small and fixed: a user
 * driver claims a device, not an unbounded number of them. */
#define IOMMU_USER_DOMAINS 8

static iommu_user_domain_t g_user_domains[IOMMU_USER_DOMAINS];
static riscv_iommu_stats_t g_iommu_stats;
static unsigned g_native_owner_serial;

/* Caller holds g_iommu_domain_lock. */
static iommu_user_domain_t *iommu_domain_for(uint16_t devid, int owner_pid)
{
    for (unsigned i = 0; i < IOMMU_USER_DOMAINS; i++) {
        iommu_user_domain_t *d = &g_user_domains[i];
        if (d->active == 1 && d->devid == devid && d->owner_pid == owner_pid)
            return d;
    }
    return NULL;
}

/* Every live domain for a device, regardless of owner.  The fault queue is a
 * single hardware queue shared by all devices, so a drain started by one
 * owner still has to attribute records belonging to another. */
static iommu_user_domain_t *iommu_domain_by_devid(uint16_t devid)
{
    for (unsigned i = 0; i < IOMMU_USER_DOMAINS; i++) {
        iommu_user_domain_t *d = &g_user_domains[i];
        if (d->active == 1 && d->devid == devid)
            return d;
    }
    return NULL;
}

void riscv_iommu_get_stats(riscv_iommu_stats_t *out)
{
    if (!out)
        return;
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    *out = g_iommu_stats;
    out->enabled = g_iommu_ready;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
}

static uint32_t iommu_read32(uint32_t off)
{
    if (!g_iommu_base)
        return 0;
    return readl((const volatile void *)(uintptr_t)(g_iommu_base + off));
}

static void iommu_write32(uint32_t off, uint32_t val)
{
    if (!g_iommu_base)
        return;
    writel(val, (volatile void *)(uintptr_t)(g_iommu_base + off));
}

static uint64_t iommu_read64(uint32_t off)
{
    return (uint64_t)iommu_read32(off) |
           ((uint64_t)iommu_read32(off + 4) << 32);
}

static void iommu_write64(uint32_t off, uint64_t val)
{
    iommu_write32(off, (uint32_t)val);
    iommu_write32(off + 4, (uint32_t)(val >> 32));
}

static uint64_t *iommu_dc(uint16_t devid)
{
    if (!g_iommu_ddt || !g_iommu_dc_stride ||
        (uint32_t)devid >= 4096u / g_iommu_dc_stride)
        return NULL;
    return (uint64_t *)(g_iommu_ddt + (uint32_t)devid * g_iommu_dc_stride);
}

static int iommu_cmd(uint64_t dword0, uint64_t dword1)
{
    if (!g_iommu_cq)
        return -1;
    uint64_t flags = spin_lock_irqsave(&g_iommu_cq_lock);
    if (iommu_read32(IOMMU_REG_CQCSR) & IOMMU_QUEUE_ERROR) {
        spin_unlock_irqrestore(&g_iommu_cq_lock, flags);
        return -1;
    }
    uint32_t tail = g_iommu_cq_tail & IOMMU_CQ_MASK;
    uint32_t next = (tail + 1) & IOMMU_CQ_MASK;
    if ((iommu_read32(IOMMU_REG_CQH) & IOMMU_CQ_MASK) == next) {
        spin_unlock_irqrestore(&g_iommu_cq_lock, flags);
        return -1;
    }
    g_iommu_cq[tail * 2] = dword0;
    g_iommu_cq[tail * 2 + 1] = dword1;
    wmb();
    /* Ownership transfers on publication, not on observed completion. A
     * timed-out command may still be consumed later; never overwrite its
     * slot on retry. Queue-full admission protects all outstanding slots. */
    g_iommu_cq_tail = next;
    iommu_write32(IOMMU_REG_CQT, next);
    int done = 0;
    for (unsigned i = 0; i < 1000000; i++) {
        if ((iommu_read32(IOMMU_REG_CQH) & IOMMU_CQ_MASK) == next) {
            done = 1;
            break;
        }
    }
    uint32_t csr = iommu_read32(IOMMU_REG_CQCSR);
    if (!done || (csr & IOMMU_QUEUE_ERROR))
        kerr("[IOMMU] command failed op=0x%lx head=%u tail=%u csr=0x%x\n",
             (unsigned long)dword0,
             iommu_read32(IOMMU_REG_CQH) & IOMMU_CQ_MASK, next, csr);
    spin_unlock_irqrestore(&g_iommu_cq_lock, flags);
    return done && !(csr & IOMMU_QUEUE_ERROR) ? 0 : -1;
}

static int iommu_sync_context(uint16_t devid)
{
    if (iommu_cmd(IOMMU_CMD_IODIR | IOMMU_CMD_IODIR_DV |
                  ((uint64_t)devid << IOMMU_CMD_DID_SHIFT), 0) < 0)
        return -1;
    if (iommu_cmd(IOMMU_CMD_IOTINVAL, 0) < 0)
        return -1;
    return iommu_cmd(IOMMU_CMD_IOFENCE, 0);
}

static int iommu_context_block(uint16_t devid)
{
    uint64_t *dc = iommu_dc(devid);
    if (!dc)
        return -1;
    dc[0] = 0;
    wmb();
    return iommu_sync_context(devid);
}

static int iommu_context_translate(uint16_t devid, uint64_t root_phys,
                                   uint32_t pscid)
{
    uint64_t *dc = iommu_dc(devid);
    if (!dc || !pscid || iommu_context_block(devid) < 0)
        return -1;
    dc[1] = 0; /* iohgatp: BARE */
    dc[2] = (uint64_t)pscid << DC_TA_PSCID_SHIFT;
    dc[3] = (DC_FSC_MODE_SV39 << DC_FSC_MODE_SHIFT) | (root_phys >> 12);
    if (g_iommu_dc_stride == 64)
        memset(&dc[4], 0, 4 * sizeof(uint64_t));
    wmb();
    dc[0] = DC_TC_V;
    wmb();
    return iommu_sync_context(devid);
}

/*
 * Install a translating device context (SV39, one mapped page) for
 * devid 0 in the 1LVL DDT (32-byte base-format DC at offset 0) and
 * verify the translation with the TR_REQ debug interface: the mapped
 * IOVA must resolve to the expected physical page and an unmapped
 * IOVA must fault — hardware-observable enforcement.
 */
static int riscv_iommu_verify_translation(void)
{
    pfn_t root_pfn = pfa_alloc_page();
    pfn_t l1_pfn = pfa_alloc_page();
    pfn_t l0_pfn = pfa_alloc_page();
    pfn_t data_pfn = pfa_alloc_page();
    if (root_pfn == PFN_NONE || l1_pfn == PFN_NONE ||
        l0_pfn == PFN_NONE || data_pfn == PFN_NONE)
        return -1;

    uint64_t *root = pfn_to_virt(root_pfn);
    uint64_t *l1 = pfn_to_virt(l1_pfn);
    uint64_t *l0 = pfn_to_virt(l0_pfn);
    uint8_t *data = pfn_to_virt(data_pfn);
    memset(root, 0, 4096);
    memset(l1, 0, 4096);
    memset(l0, 0, 4096);
    memset(data, 0, 4096);

    uint64_t root_phys = pfn_to_phys(root_pfn);
    uint64_t l1_phys = pfn_to_phys(l1_pfn);
    uint64_t l0_phys = pfn_to_phys(l0_pfn);
    uint64_t data_phys = pfn_to_phys(data_pfn);

    /* Map IOMMU_PROBE_IOVA (0x10000000) -> data page.
     * SV39 vpn[2:0] = 0 / 0x80 / 0 for that IOVA. */
    l0[0] = (data_phys >> 12) << IOMMU_PTE_PPN_SHIFT |
            IOMMU_PTE_V | IOMMU_PTE_R | IOMMU_PTE_W | IOMMU_PTE_U |
            IOMMU_PTE_A | IOMMU_PTE_D;
    l1[0x80] = (l0_phys >> 12) << IOMMU_PTE_PPN_SHIFT | IOMMU_PTE_V;
    root[0] = (l1_phys >> 12) << IOMMU_PTE_PPN_SHIFT | IOMMU_PTE_V;
    klog_event(KLOG_INFO, "IOMMU", "pt root@0x%lx l1@0x%lx l0@0x%lx data@0x%lx ptes: "
               "r0=0x%08lx%08lx l1[0x80]=0x%08lx%08lx l0[0]=0x%08lx%08lx\n",
               (unsigned long)root_phys, (unsigned long)l1_phys,
               (unsigned long)l0_phys, (unsigned long)data_phys,
               (unsigned long)(root[0] >> 32), (unsigned long)(uint32_t)root[0],
               (unsigned long)(l1[0x80] >> 32), (unsigned long)(uint32_t)l1[0x80],
               (unsigned long)(l0[0] >> 32), (unsigned long)(uint32_t)l0[0]);

    /* Translating device context for devid 0 (SV39, no process context). */
    if (iommu_context_translate(0, root_phys, IOMMU_USER_DOMAINS + 1) < 0)
        return -1;

    /* TR_REQ: mapped IOVA must translate to data_phys (RO request). */
    iommu_write64(IOMMU_REG_TR_REQ_IOVA, IOMMU_PROBE_IOVA);
    iommu_write64(IOMMU_REG_TR_REQ_CTL,
                  IOMMU_TR_CTL_GO | IOMMU_TR_CTL_NW);
    uint64_t resp = iommu_read64(IOMMU_REG_TR_RESPONSE);
    /* Spec 1.0: TR_RESPONSE.PPN is bits [53:10] holding ppn << 10.
     * QEMU <= 10.0 stores (ppn & field_mask) without the shift (fixed on
     * master by set_field()).  The unshifted encoding is accepted only when
     * CONFIG_IOMMU_TRRESP_LEGACY_PPN is set, so the exception is explicit and
     * can be dropped once the required QEMU baseline no longer needs it. */
    uint64_t expect_field = (data_phys >> 2) & IOMMU_TR_RESP_PPN;
    uint64_t legacy_field = (data_phys >> 12) & IOMMU_TR_RESP_PPN;
    uint64_t got_field = resp & IOMMU_TR_RESP_PPN;
#ifdef CONFIG_IOMMU_TRRESP_LEGACY_PPN
    int legacy_ok = (got_field == legacy_field);
#else
    int legacy_ok = 0;
#endif
    klog_event(KLOG_INFO, "IOMMU", "TR_REQ mapped iova=0x%lx -> field=0x%08lx%08lx "
               "(expected 0x%08lx%08lx) fault=%u raw=0x%08lx%08lx\n",
               (unsigned long)IOMMU_PROBE_IOVA,
               (unsigned long)(got_field >> 32), (unsigned long)(uint32_t)got_field,
               (unsigned long)(expect_field >> 32), (unsigned long)(uint32_t)expect_field,
               !!(resp & IOMMU_TR_RESP_FAULT),
               (unsigned long)(resp >> 32), (unsigned long)(uint32_t)resp);
    if ((resp & IOMMU_TR_RESP_FAULT) ||
        (got_field != expect_field && !legacy_ok)) {
        klog_event(KLOG_ERR, "IOMMU", "TR_REQ mapped translation mismatch\n");
        return -1;
    }
    if (legacy_ok && got_field != expect_field)
        klog_event(KLOG_INFO, "IOMMU", "TR_REQ uses legacy (QEMU <= 10.0) PPN encoding\n");

    /* TR_REQ: unmapped IOVA must be rejected by the hardware. */
    iommu_write64(IOMMU_REG_TR_REQ_IOVA, IOMMU_PROBE_BAD_IOVA);
    iommu_write64(IOMMU_REG_TR_REQ_CTL,
                  IOMMU_TR_CTL_GO | IOMMU_TR_CTL_NW);
    uint64_t resp2 = iommu_read64(IOMMU_REG_TR_RESPONSE);
    klog_event(KLOG_INFO, "IOMMU", "TR_REQ unmapped iova=0x%lx -> fault=%u cause=%lu\n",
               (unsigned long)IOMMU_PROBE_BAD_IOVA,
               !!(resp2 & IOMMU_TR_RESP_FAULT),
               (unsigned long)((resp2 >> 10) & 0xfff));
    if (!(resp2 & IOMMU_TR_RESP_FAULT)) {
        klog_event(KLOG_ERR, "IOMMU", "TR_REQ unmapped IOVA was not rejected\n");
        return -1;
    }

    klog_event(KLOG_INFO, "IOMMU", "translation domain verified (SV39, 1 page mapped, "
               "unmapped rejected)\n");
    return 0;
}

const struct iommu_ops riscv_iommu_pci_ops;

static int riscv_iommu_probe(device_t *dev)
{
    if (!dev)
        return -1;
    unsigned bus, slot, function;
    if (pci_device_location_segment(dev, &g_iommu_segment, &bus, &slot,
                                    &function) < 0)
        return -ENODEV;
    if (pci_enable_and_assign_bars(dev) != 0) {
        klog_event(KLOG_ERR, "IOMMU", "%s: BAR setup failed\n", dev->name);
        return -1;
    }
    resource_t *bar = pci_get_bar_resource(dev, 0);
    if (!bar || bar->type != RES_MMIO || bar->start >= bar->end)
        return -1;
    g_iommu_base = (uintptr_t)pci_map_bar(dev, 0);
    if (!g_iommu_base) return -EIO;
    klog_event(KLOG_INFO, "IOMMU", "riscv-iommu: BAR0=0x%lx..0x%lx\n",
               (unsigned long)bar->start, (unsigned long)bar->end);

    uint64_t cap = iommu_read64(IOMMU_REG_CAP);
    uint32_t fctl = iommu_read32(IOMMU_REG_FCTL);
    klog_event(KLOG_INFO, "IOMMU", "capabilities=0x%08lx%08lx features=0x%08x (version=%u)\n",
               (unsigned long)(cap >> 32), (unsigned long)(uint32_t)cap,
               fctl, (unsigned)(cap & 0xff));
    if (!(cap & IOMMU_CAP_SV39)) {
        klog_event(KLOG_ERR, "IOMMU", "SV39 translation is unavailable\n");
        return -1;
    }

    /* A previous failed probe may have left translation and queues running
     * with non-zero head/tail indices; the queue head/tail registers only
     * reset on an off->on transition.  Disable translation and both queues
     * first and wait for the hardware to go quiescent. */
    iommu_write64(IOMMU_REG_DDTP, 0);
    iommu_write32(IOMMU_REG_CQCSR, 0);
    iommu_write32(IOMMU_REG_FQCSR, 0);
    int quiesced = 0;
    for (unsigned i = 0; i < 1000000; i++) {
        if (!(iommu_read32(IOMMU_REG_CQCSR) &
              (IOMMU_QUEUE_ACTIVE | IOMMU_QUEUE_BUSY)) &&
            !(iommu_read32(IOMMU_REG_FQCSR) &
              (IOMMU_QUEUE_ACTIVE | IOMMU_QUEUE_BUSY))) {
            quiesced = 1;
            break;
        }
    }
    if (!quiesced) {
        klog_event(KLOG_ERR, "IOMMU", "queues did not quiesce; aborting probe\n");
        return -1;
    }

    /* Allocate DDT (doubles as the DC array in 1LVL mode), CQ, FQ. */
    pfn_t ddt_pfn = pfa_alloc_page();
    pfn_t cq_pfn = pfa_alloc_page();
    pfn_t fq_pfn = pfa_alloc_page();
    if (ddt_pfn == PFN_NONE || cq_pfn == PFN_NONE || fq_pfn == PFN_NONE) {
        klog_event(KLOG_ERR, "IOMMU", "page allocation failed\n");
        return -1;
    }
    void *ddt_va = pfn_to_virt(ddt_pfn);
    void *cq_va = pfn_to_virt(cq_pfn);
    void *fq_va = pfn_to_virt(fq_pfn);
    memset(ddt_va, 0, 4096);
    memset(cq_va, 0, 4096);
    memset(fq_va, 0, 4096);

    uint64_t ddt_phys = pfn_to_phys(ddt_pfn);
    uint64_t cq_phys = pfn_to_phys(cq_pfn);
    uint64_t fq_phys = pfn_to_phys(fq_pfn);

    /* MSI_FLAT selects the 64-byte extended DC; otherwise DCs are 32 bytes.
     * Start every representable requester in BARE mode to preserve existing
     * kernel PCI drivers.  A user-owned requester is changed to translating
     * mode before bus mastering is enabled for its process. */
    g_iommu_dc_stride = (cap & IOMMU_CAP_MSI_FLAT) ? 64u : 32u;
    for (uint32_t off = 0; off < 4096; off += g_iommu_dc_stride)
        *(uint64_t *)((uint8_t *)ddt_va + off) = DC_TC_V;

    g_iommu_ddt = ddt_va;
    g_iommu_cq = cq_va;
    g_iommu_fq = fq_va;
    g_iommu_cq_tail = 0;

    /* Program the queues. */
    iommu_write64(IOMMU_REG_CQB,
                  IOMMU_CQ_LOGSZ | ((cq_phys >> 12) << IOMMU_PPN_SHIFT));
    iommu_write32(IOMMU_REG_CQH, 0);
    iommu_write32(IOMMU_REG_CQT, 0);
    iommu_write64(IOMMU_REG_FQB,
                  IOMMU_FQ_LOGSZ | ((fq_phys >> 12) << IOMMU_PPN_SHIFT));
    iommu_write32(IOMMU_REG_FQH, 0);
    iommu_write32(IOMMU_REG_FQT, 0);

    /* DDT pointer: this is the "enable" switch. */
    iommu_write64(IOMMU_REG_DDTP,
                  IOMMU_DDTP_MODE_1LVL | ((ddt_phys >> 12) << IOMMU_PPN_SHIFT));

    /* Enable queues. */
    iommu_write32(IOMMU_REG_CQCSR, IOMMU_QUEUE_ENABLE);
    iommu_write32(IOMMU_REG_FQCSR, IOMMU_QUEUE_ENABLE);

    uint32_t cqcsr = iommu_read32(IOMMU_REG_CQCSR);
    uint32_t fqcsr = iommu_read32(IOMMU_REG_FQCSR);
    uint64_t ddtp = iommu_read64(IOMMU_REG_DDTP);
    klog_event(KLOG_INFO, "IOMMU", "enabled: cqcsr=0x%08x fqcsr=0x%08x ddtp=0x%08lx%08lx\n",
               cqcsr, fqcsr,
               (unsigned long)(ddtp >> 32), (unsigned long)(uint32_t)ddtp);

    if (!(cqcsr & IOMMU_QUEUE_ACTIVE) || !(fqcsr & IOMMU_QUEUE_ACTIVE) ||
        (ddtp & IOMMU_DDTP_BUSY)) {
        klog_event(KLOG_ERR, "IOMMU", "enable failed (cqon=%u fqon=%u busy=%u)\n",
                   !!(cqcsr & IOMMU_QUEUE_ACTIVE),
                   !!(fqcsr & IOMMU_QUEUE_ACTIVE),
                   !!(ddtp & IOMMU_DDTP_BUSY));
        return -1;
    }

    klog_event(KLOG_INFO, "IOMMU", "hardware initialized: DDT@0x%lx CQ@0x%lx FQ@0x%lx\n",
               (unsigned long)ddt_phys,
               (unsigned long)cq_phys, (unsigned long)fq_phys);

    /* Hardware-observable baseline; the runtime API below uses the same
     * context and page-table format for the real PCI requester ID. */
    if (riscv_iommu_verify_translation() != 0) {
        klog_event(KLOG_ERR, "IOMMU", "translation verification failed\n");
        return -1;
    }
    g_iommu_ready = 1;
    int reg_ret = iommu_register_provider(&riscv_iommu_pci_ops);
    if (reg_ret && reg_ret != -EEXIST) {
        g_iommu_ready = 0;
        return reg_ret;
    }
    return 0;
}

/* Caller holds discovery through admission, hardware publication and rollback.
 * No allocation or requester lease operation runs under the domain spinlock. */
static int domain_claim_locked(uint16_t devid, int owner_pid, device_t *device)
{
    if (!g_iommu_ready) return -ENODEV;
    if (!owner_pid) return -EINVAL;
    if (!iommu_dc(devid)) return -EOPNOTSUPP;
    if (iommu_read32(IOMMU_REG_FQCSR) & IOMMU_FQ_ERROR) return -EIO;

retry:
    ; /* a label precedes a statement in C99 */
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *existing = iommu_domain_for(devid, owner_pid);
    if (existing) {
        if (existing->requester_device != device) {
            spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
            return -ESTALE; /* Re-enumeration never refreshes an old claim. */
        }
        int failed = existing->claim_failed;
        int blocked = existing->blocked;
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        if (failed) {
            if (riscv_iommu_domain_release(devid, owner_pid) < 0)
                return -EIO;
            goto retry;
        }
        return blocked ? -EIO : 0; /* only healthy claims are idempotent */
    }
    for (unsigned i = 0; i < IOMMU_USER_DOMAINS; i++) {
        if (g_user_domains[i].active != 0 && g_user_domains[i].devid == devid) {
            spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
            return -EBUSY;               /* already owned by someone else */
        }
    }
    iommu_user_domain_t *d = NULL;
    for (unsigned i = 0; i < IOMMU_USER_DOMAINS; i++) {
        if (g_user_domains[i].active == 0) {
            d = &g_user_domains[i];
            break;
        }
    }
    if (!d) {
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -ENOSPC;
    }
    d->active = -1;                     /* reserved; not usable until DC is live */
    d->devid = devid;
    d->owner_pid = owner_pid;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);

    pci_requester_reservation_t *reservation = NULL;
    int ret = pci_requester_reserve_segment(device, g_iommu_segment, &devid,
                                            1, &reservation);
    if (ret) {
        flags = spin_lock_irqsave(&g_iommu_domain_lock);
        memset(d, 0, sizeof(*d));
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return ret;
    }
    /* The user path used to clear BME before checking shared ownership.
     * Admit the requester first so a rejected claim cannot stop another owner. */
    if (owner_pid > 0) {
        uint32_t command = pci_cfg_read32(device, 4);
        if (command == ~(uint32_t)0) ret = -EIO;
        else {
            pci_cfg_write16(device, 4, command & ~4U);
            if (pci_cfg_read16(device, 4) & 4) ret = -EIO;
        }
        if (ret) {
            flags = spin_lock_irqsave(&g_iommu_domain_lock);
            memset(d, 0, sizeof(*d));
            spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
            pci_requester_release(reservation);
            return ret;
        }
    }
    d->reservation = reservation;
    d->requester_device = device;
    pfn_t root_pfn = pfa_alloc_page();
    pfn_t l1_pfn = pfa_alloc_page();
    pfn_t l0_pfn = pfa_alloc_page();
    if (root_pfn == PFN_NONE || l1_pfn == PFN_NONE || l0_pfn == PFN_NONE) {
        if (root_pfn != PFN_NONE) pfa_free_page(root_pfn);
        if (l1_pfn != PFN_NONE) pfa_free_page(l1_pfn);
        if (l0_pfn != PFN_NONE) pfa_free_page(l0_pfn);
        flags = spin_lock_irqsave(&g_iommu_domain_lock);
        memset(d, 0, sizeof(*d));
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        pci_requester_release(reservation);
        return -ENOMEM;
    }

    uint64_t *root = pfn_to_virt(root_pfn);
    uint64_t *l1 = pfn_to_virt(l1_pfn);
    uint64_t *l0 = pfn_to_virt(l0_pfn);
    memset(root, 0, PAGE_SIZE);
    memset(l1, 0, PAGE_SIZE);
    memset(l0, 0, PAGE_SIZE);
    uint32_t vpn2 = (uint32_t)((IOMMU_USER_IOVA >> 30) & 0x1ff);
    uint32_t vpn1 = (uint32_t)((IOMMU_USER_IOVA >> 21) & 0x1ff);
    root[vpn2] = ((uint64_t)pfn_to_phys(l1_pfn) >> 12)
                 << IOMMU_PTE_PPN_SHIFT | IOMMU_PTE_V;
    l1[vpn1] = ((uint64_t)pfn_to_phys(l0_pfn) >> 12)
               << IOMMU_PTE_PPN_SHIFT | IOMMU_PTE_V;
    wmb();

    /* Record ownership before publishing a context that can reference these
     * page tables. Failed context invalidation is not permission to free them. */
    flags = spin_lock_irqsave(&g_iommu_domain_lock);
    d->root_pfn = root_pfn;
    d->l1_pfn = l1_pfn;
    d->l0_pfn = l0_pfn;
    d->l0 = l0;
    (void)iova_allocator_init(&d->iova, IOMMU_USER_IOVA,
                              IOMMU_USER_MAX_PAGES, d->iova_bitmap,
                              PAGE_SIZE);
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    uint32_t pscid = (uint32_t)(d - g_user_domains) + 1U;
    if (iommu_context_translate(devid, pfn_to_phys(root_pfn), pscid) < 0) {
        int safe = iommu_context_block(devid) == 0;
        flags = spin_lock_irqsave(&g_iommu_domain_lock);
        if (safe)
            memset(d, 0, sizeof(*d));
        else {
            d->active = 1;
            d->blocked = d->claim_failed = 1;
        }
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        if (safe) {
            pfa_free_page(root_pfn);
            pfa_free_page(l1_pfn);
            pfa_free_page(l0_pfn);
            pci_requester_release(reservation);
        }
        return -EIO;
    }

    flags = spin_lock_irqsave(&g_iommu_domain_lock);
    d->active = 1;
    g_iommu_stats.domains_claimed++;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    klog_event(KLOG_INFO, "IOMMU", "user domain attached did=%u owner=%d\n",
               devid, owner_pid);
    return 0;
}

static int domain_claim(uint16_t devid, int owner_pid)
{
    driver_discovery_begin();
    device_t *device = NULL;
    int ret = pci_device_find_get(g_iommu_segment, devid, &device);
    if (!ret) ret = domain_claim_locked(devid, owner_pid, device);
    device_put(device);
    driver_discovery_end();
    return ret;
}

int riscv_iommu_domain_claim(uint16_t devid, int owner_pid)
{
    return owner_pid > 0 && !domain_claim(devid, owner_pid) ? 0 : -1;
}

static int domain_map_pages(uint16_t devid, int owner_pid, const pfn_t *pages,
                        uint32_t npages, uint64_t *out_iova, bool *needs_unmap,
                        enum driver_dma_direction direction)
{
    if (!out_iova)
        return -1;
    *out_iova = 0;
    *needs_unmap = false;
    if (!pages || !npages || npages > IOMMU_USER_MAX_PAGES)
        return -1;
    for (uint32_t i = 0; i < npages; i++)
        if (!pfn_valid(pages[i]))
            return -1;
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *d = iommu_domain_for(devid, owner_pid);
    if (!d || d->blocked) {
        g_iommu_stats.map_failures++;
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }
    uint64_t iova = 0;
    if (iova_alloc(&d->iova, npages, 1, &iova) < 0) {
        g_iommu_stats.map_failures++;
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }
    uint32_t first = (uint32_t)((iova - IOMMU_USER_IOVA) / PAGE_SIZE);
    for (uint32_t i = 0; i < npages; i++) {
        /* Native mapping owns either frame refs or an entire order-N buffer.
         * Never frame_get its allocation tails. User quarantine owns its own
         * order-0 refs because that API has no returned cleanup handle. */
        if (!d->native_device) frame_get(pages[i]);
        d->pinned[first + i] = d->native_device ? PFN_NONE : pages[i];
        d->l0[first + i] = ((uint64_t)pfn_to_phys(pages[i]) >> 12)
                           << IOMMU_PTE_PPN_SHIFT |
                           IOMMU_PTE_V | IOMMU_PTE_R | IOMMU_PTE_U | IOMMU_PTE_A |
                           (direction == DRIVER_DMA_TO_DEVICE ? 0 : IOMMU_PTE_W | IOMMU_PTE_D);
    }
    d->mapped_count += npages;
    g_iommu_stats.mapped_pages += npages;
    *out_iova = iova;
    *needs_unmap = true;
    wmb();
    if (iommu_cmd(IOMMU_CMD_IOTINVAL, 0) < 0 ||
        iommu_cmd(IOMMU_CMD_IOFENCE, 0) < 0) {
        for (uint32_t i = 0; i < npages; i++)
            d->l0[first + i] = 0;
        wmb();
        /* Hardware may have cached these PTEs before the command timed out.
         * Keep the slots and pins until successful domain block/release. */
        d->blocked = 1;
        g_iommu_stats.map_failures++;
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }
    g_iommu_stats.maps++;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    return 0;
}

static int domain_map(uint16_t devid, int owner_pid, uint64_t phys,
                      uint32_t npages, uint64_t *out_iova, bool *needs_unmap,
                      enum driver_dma_direction direction)
{
    if (!out_iova)
        return -1;
    *out_iova = 0;
    *needs_unmap = false;
    if (!npages || npages > IOMMU_USER_MAX_PAGES ||
        (phys & (PAGE_SIZE - 1)) ||
        phys > ~(uint64_t)0 - ((uint64_t)npages * PAGE_SIZE - 1))
        return -1;
    pfn_t pages[IOMMU_USER_MAX_PAGES];
    for (uint32_t i = 0; i < npages; i++) {
        uint64_t pa = phys + (uint64_t)i * PAGE_SIZE;
        pages[i] = phys_to_pfn(pa);
        if (!pfn_valid(pages[i]) || pfn_to_phys(pages[i]) != pa)
            return -1;
    }
    return domain_map_pages(devid, owner_pid, pages, npages, out_iova,
                            needs_unmap, direction);
}

int riscv_iommu_domain_map(uint16_t devid, int owner_pid, uint64_t phys,
                           uint32_t npages, uint64_t *out_iova)
{
    if (owner_pid <= 0) {
        if (out_iova) *out_iova = 0;
        return -1; /* Native translations belong to their mapping handles. */
    }
    bool pending;
    int ret = domain_map(devid, owner_pid, phys, npages, out_iova, &pending,
                           DRIVER_DMA_BIDIRECTIONAL);
    if (ret && out_iova)
        *out_iova = 0; /* Legacy API owns quarantine internally on failure. */
    return ret;
}

static int domain_unmap(uint16_t devid, int owner_pid, uint64_t iova,
                             uint32_t npages)
{
    if (!npages || npages > IOMMU_USER_MAX_PAGES || iova < IOMMU_USER_IOVA ||
        ((iova - IOMMU_USER_IOVA) & (PAGE_SIZE - 1)) ||
        (iova - IOMMU_USER_IOVA) / PAGE_SIZE > IOMMU_USER_MAX_PAGES - npages)
        return -1;
    uint32_t first = (uint32_t)((iova - IOMMU_USER_IOVA) / PAGE_SIZE);
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *d = iommu_domain_for(devid, owner_pid);
    if (!d || !iova_range_allocated(&d->iova, iova, npages)) {
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }
    for (uint32_t i = 0; i < npages; i++)
        d->l0[first + i] = 0;
    wmb();
    int r = iommu_cmd(IOMMU_CMD_IOTINVAL, 0) < 0 ||
            iommu_cmd(IOMMU_CMD_IOFENCE, 0) < 0 ? -1 : 0;
    if (r == 0) {
        (void)iova_free(&d->iova, iova, npages);
        d->mapped_count -= npages;
        g_iommu_stats.unmaps++;
        g_iommu_stats.mapped_pages -= npages;
        for (uint32_t i = 0; i < npages; i++)
            if (d->pinned[first + i] != PFN_NONE) {
                frame_put(d->pinned[first + i]);
                d->pinned[first + i] = PFN_NONE;
            }
    }
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    return r;
}

int riscv_iommu_domain_unmap(uint16_t devid, int owner_pid, uint64_t iova,
                             uint32_t npages)
{
    return owner_pid > 0 ? domain_unmap(devid, owner_pid, iova, npages) : -1;
}

/* Drain the shared fault queue and attribute each record to the domain that
 * owns its device.  A drain is triggered by one owner's get_info(), but the
 * records are not filtered by that owner: the queue is per IOMMU, so a record
 * for device B can be at the head when owner A polls.  Attributing it to A (or
 * discarding it) would leave B running with a stale translation and no report,
 * which is the opposite of fail-closed. */
int riscv_iommu_domain_fault(uint16_t devid, int owner_pid,
                            uint64_t *count, uint32_t *cause,
                            uint64_t *iova, int *blocked)
{
    struct {
        uint16_t devid;
        uint32_t cause;
        uint64_t iova;
    } events[IOMMU_USER_DOMAINS];
    unsigned n_events = 0;

    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *d = iommu_domain_for(devid, owner_pid);
    if (!d) {
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }

    uint32_t head = iommu_read32(IOMMU_REG_FQH) & IOMMU_FQ_MASK;
    uint32_t tail = iommu_read32(IOMMU_REG_FQT) & IOMMU_FQ_MASK;
    while (head != tail) {
        rmb();
        uint64_t *record = &g_iommu_fq[head * 4];
        uint64_t hdr = record[0];
        uint16_t record_devid = (uint16_t)(hdr >> 40);
        g_iommu_stats.fault_records++;
        iommu_user_domain_t *owner = iommu_domain_by_devid(record_devid);
        if (owner) {
            owner->fault_count++;
            owner->last_cause = (uint32_t)(hdr & 0xfff);
            owner->last_iova = record[2];
            g_iommu_stats.faults++;
            g_iommu_stats.last_fault_devid = record_devid;
            g_iommu_stats.last_fault_cause = owner->last_cause;
            g_iommu_stats.last_fault_iova = owner->last_iova;
            g_iommu_stats.last_fault_owner = owner->owner_pid;
            if (!owner->blocked) {
                owner->blocked = 1;
                g_iommu_stats.blocked_events++;
                if (n_events < IOMMU_USER_DOMAINS) {
                    events[n_events].devid = record_devid;
                    events[n_events].cause = owner->last_cause;
                    events[n_events].iova = owner->last_iova;
                    n_events++;
                }
            }
        }
        head = (head + 1) & IOMMU_FQ_MASK;
    }
    iommu_write32(IOMMU_REG_FQH, head);
    uint32_t queue_error = iommu_read32(IOMMU_REG_FQCSR) & IOMMU_FQ_ERROR;
    if (queue_error) {
        for (unsigned i = 0; i < IOMMU_USER_DOMAINS; i++) {
            iommu_user_domain_t *owner = &g_user_domains[i];
            if (owner->active != 1)
                continue;
            owner->fault_queue_error |= queue_error;
            if (!owner->blocked) g_iommu_stats.blocked_events++;
            owner->blocked = 1; /* Records may be missing: isolate every owner. */
        }
    }
    /* Keep ownership stable through hardware enforcement. Releasing the lock
     * first could apply an old fault to a newly claimed requester. Retry any
     * failed isolation even when this poll consumed no new FQ records. */
    for (unsigned i = 0; i < IOMMU_USER_DOMAINS; i++) {
        iommu_user_domain_t *owner = &g_user_domains[i];
        if (owner->active != 1 || (!owner->fault_count && !owner->fault_queue_error) ||
            !owner->blocked || owner->isolated)
            continue;
        int disabled;
        if (owner->native_device) {
            uint16_t command = pci_cfg_read16(owner->native_device, 4);
            pci_cfg_write16(owner->native_device, 4, command & ~4U);
            disabled = (pci_cfg_read16(owner->native_device, 4) & 4) ? -1 : 0;
        } else {
            disabled = pci_user_device_bus_master_segment(
                g_iommu_segment, owner->devid, 0);
        }
        int invalidated = iommu_context_block(owner->devid);
        owner->isolation_error = disabled || invalidated ? -EIO : 0;
        owner->isolated = owner->isolation_error == 0;
    }
    if (count) *count = d->fault_count;
    if (cause) *cause = d->last_cause;
    if (iova) *iova = d->last_iova;
    if (blocked) *blocked = d->blocked;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);

    for (unsigned i = 0; i < n_events; i++) {
        klog_event(KLOG_INFO, "IOMMU", "DMA fault blocked did=%u cause=%u iova=0x%lx\n",
                   events[i].devid, events[i].cause,
                   (unsigned long)events[i].iova);
    }
    return 0;
}

/* Native shutdown transfers the lease to its managed context: final release
 * runs outside the mapper mutex, avoiding discovery <-> domain lock inversion.
 * User teardown holds discovery and releases the lease here. */
static int domain_detach(uint16_t devid, int owner_pid,
                            pci_requester_reservation_t **retained)
{
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *d = iommu_domain_for(devid, owner_pid);
    if (!d) {
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }
    d->active = -1;
    pfn_t root_pfn = d->root_pfn;
    pfn_t l1_pfn = d->l1_pfn;
    pfn_t l0_pfn = d->l0_pfn;
    uint32_t mapped = d->mapped_count;
    pci_requester_reservation_t *reservation = d->reservation;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);

    if (iommu_context_block(devid) < 0) {
        flags = spin_lock_irqsave(&g_iommu_domain_lock);
        d->active = 1;
        d->blocked = 1;
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        return -1;
    }
    for (unsigned i = 0; i < IOMMU_USER_MAX_PAGES; i++)
        if (d->pinned[i] != PFN_NONE)
            frame_put(d->pinned[i]);
    pfa_free_page(root_pfn);
    pfa_free_page(l1_pfn);
    pfa_free_page(l0_pfn);
    flags = spin_lock_irqsave(&g_iommu_domain_lock);
    g_iommu_stats.domains_released++;
    g_iommu_stats.mapped_pages = g_iommu_stats.mapped_pages >= mapped
                                 ? g_iommu_stats.mapped_pages - mapped : 0;
    memset(d, 0, sizeof(*d));
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    if (retained) *retained = reservation;
    else pci_requester_release(reservation); /* Confirmed invalidation. */
    klog_event(KLOG_INFO, "IOMMU", "user domain released did=%u owner=%d\n",
               devid, owner_pid);
    return 0;
}

int riscv_iommu_domain_release(uint16_t devid, int owner_pid)
{
    if (owner_pid <= 0) return -1; /* Native ownership belongs to its handle. */
    driver_discovery_begin();
    int ret = domain_detach(devid, owner_pid, NULL);
    driver_discovery_end();
    return ret;
}

struct native_iommu_context {
    device_t *device; /* retained by the managed domain */
    uint16_t devid;
    int owner;
    pci_requester_reservation_t *reservation; /* after successful deactivate */
};

static int native_map(void *opaque, uint64_t physical,
                        enum driver_dma_direction direction, uint64_t *address,
                        bool *needs_unmap)
{
    struct native_iommu_context *context = opaque;
    return domain_map(context->devid, context->owner, physical, 1, address,
                        needs_unmap, direction) ? -EIO : 0;
}

static int native_unmap(void *opaque, uint64_t address,
                          enum driver_dma_direction direction)
{
    (void)direction;
    struct native_iommu_context *context = opaque;
    return domain_unmap(context->devid, context->owner, address, 1)
           ? -EIO : 0;
}

static int native_deactivate(void *opaque)
{
    struct native_iommu_context *context = opaque;
    if (pci_cfg_read16(context->device, 0x04) & 4)
        return -EBUSY; /* Caller must stop DMA and disable bus mastering. */
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    bool present = iommu_domain_for(context->devid, context->owner) != NULL;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    if (!present)
        return 0; /* A failed claim may have left no hardware resources. */
    return domain_detach(context->devid, context->owner, &context->reservation) ? -EIO : 0;
}

static void native_release(void *opaque)
{
    struct native_iommu_context *context = opaque;
    pci_requester_release(context->reservation);
    kfree(context);
}

static int native_create(device_t *device, struct driver_dma_domain **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!device)
        return -EINVAL;
    if (!g_iommu_ready)
        return -ENODEV;
    if (device->user_owned)
        return -EBUSY;
    unsigned bus, slot, function;
    uint16_t segment = 0;
    int ret = pci_device_location_segment(device, &segment, &bus, &slot,
                                          &function);
    if (ret)
        return ret;
    if (segment != g_iommu_segment)
        return -EOPNOTSUPP;
    if (bus > 255 || slot > 31 || function > 7)
        return -EINVAL;
    uint16_t devid = (bus << 8) | (slot << 3) | function;
    if (!iommu_dc(devid)) return -EOPNOTSUPP;
    device_t *published = NULL;
    ret = pci_device_find_get(g_iommu_segment, devid, &published);
    if (!ret && published != device) ret = -ESTALE;
    device_put(published);
    if (ret) return ret;
    if (pci_cfg_read16(device, 0x04) & 4)
        return -EBUSY;
    struct native_iommu_context *context = kmalloc(sizeof(*context));
    if (!context)
        return -ENOMEM;
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    if (g_native_owner_serial == 0x7fffffffU) {
        spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
        kfree(context);
        return -ENOSPC;
    }
    int owner = -(int)++g_native_owner_serial;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    *context = (struct native_iommu_context){.device=device, .devid=devid, .owner=owner};
    const struct driver_dma_managed_ops ops = {
        native_map, native_unmap, native_deactivate, native_release,
    };
    struct driver_dma_domain *domain;
    ret = driver_dma_domain_create_managed(device, &ops, context, &domain);
    if (ret) {
        kfree(context);
        return ret;
    }
    int claimed = domain_claim(devid, owner);
    flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *hardware = iommu_domain_for(devid, owner);
    if (hardware) {
        hardware->native_device = device;
        hardware->isolated = false;
    }
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    if (claimed) {
        /* Even a failed claim can leave hardware referencing page tables.
         * Preserve a closed managed handle if cleanup cannot be confirmed. */
        if (driver_dma_domain_shutdown(domain))
            *out = domain;
        else
            driver_dma_domain_put(domain);
        return claimed;
    }
    *out = domain;
    return 0;
}

int riscv_iommu_dma_domain_create(device_t *device, struct driver_dma_domain **out)
{
    driver_discovery_begin();
    int ret = native_create(device, out);
    driver_discovery_end();
    return ret;
}

static bool riscv_iommu_routes(uint32_t pci_id)
{
    /* Keep the pre-existing "provider present, attach will validate ready
     * state" contract; only the segment key becomes strict. */
    return iommu_pci_id_matches_segment(g_iommu_segment, pci_id);
}

static int user_attach_device(uint32_t pci_id, int owner)
{
    if (!riscv_iommu_routes(pci_id) || owner <= 0) return -EINVAL;
    uint16_t requester = (uint16_t)pci_id;
    int ret = domain_claim(requester, owner);
    if (!ret) return 0;
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    bool retained = iommu_domain_for(requester, owner) != NULL;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    return retained ? -EINPROGRESS : ret;
}

static int user_detach_device(uint32_t pci_id, int owner)
{
    if (!riscv_iommu_routes(pci_id)) return -EINVAL;
    return riscv_iommu_domain_release((uint16_t)pci_id, owner);
}

static int user_map_pages(uint32_t pci_id, int owner, const pfn_t *pages,
                          uint32_t count, uint64_t *iova)
{
    if (!iova) return -EINVAL;
    *iova = 0;
    if (!riscv_iommu_routes(pci_id) || owner <= 0) return -EINVAL;
    bool pending;
    int ret = domain_map_pages((uint16_t)pci_id, owner, pages, count, iova,
                               &pending, DRIVER_DMA_BIDIRECTIONAL);
    if (ret) *iova = 0;
    return ret && pending ? -EINPROGRESS : ret;
}

static int user_unmap_pages(uint32_t pci_id, int owner, uint64_t iova, uint32_t count)
{
    if (!riscv_iommu_routes(pci_id)) return -EINVAL;
    return riscv_iommu_domain_unmap((uint16_t)pci_id, owner, iova, count);
}

static int user_fault_poll(uint32_t pci_id, int owner, struct iommu_fault *fault)
{
    if (!riscv_iommu_routes(pci_id) || !fault) return -EINVAL;
    return riscv_iommu_domain_fault((uint16_t)pci_id, owner, &fault->count, &fault->cause,
                                     &fault->iova, &fault->blocked);
}

const struct iommu_ops riscv_iommu_pci_ops = {
    .name = "riscv-iommu",
    .routes = riscv_iommu_routes,
    .attach_device = user_attach_device,
    .detach_device = user_detach_device,
    .map_pages = user_map_pages,
    .unmap_pages = user_unmap_pages,
    .fault_poll = user_fault_poll,
    .domain_alloc = riscv_iommu_dma_domain_create,
};

int riscv_iommu_native_identity(device_t *device, uint16_t *devid, int *owner)
{
    if (!device || !devid || !owner)
        return -EINVAL;
    if (!g_iommu_ready)
        return -ENODEV;
    uint16_t segment = 0;
    unsigned bus, slot, function;
    int ret = pci_device_location_segment(device, &segment, &bus, &slot,
                                          &function);
    if (ret)
        return ret;
    if (segment != g_iommu_segment)
        return -EOPNOTSUPP;
    if (bus > 255 || slot > 31 || function > 7)
        return -EINVAL;
    *devid = (bus << 8) | (slot << 3) | function;
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *hardware = iommu_domain_by_devid(*devid);
    *owner = hardware && hardware->native_device == device ? hardware->owner_pid : 0;
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    return *owner < 0 ? 0 : -ENODEV;
}

int riscv_iommu_fault_poll_owned(device_t *device, int expected_owner,
                                 struct riscv_iommu_dma_fault *out)
{
    if (!out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    uint16_t devid;
    int owner;
    int ret = riscv_iommu_native_identity(device, &devid, &owner);
    if (ret)
        return ret;
    if (expected_owner && expected_owner != owner)
        return -ENODEV;
    if (riscv_iommu_domain_fault(devid, owner, NULL, NULL, NULL, NULL))
        return -ENODEV;
    uint64_t flags = spin_lock_irqsave(&g_iommu_domain_lock);
    iommu_user_domain_t *hardware = iommu_domain_for(devid, owner);
    if (hardware && hardware->native_device == device) {
        *out = (struct riscv_iommu_dma_fault){
            hardware->fault_count, hardware->last_iova, hardware->last_cause, hardware->fault_queue_error,
            hardware->isolation_error, hardware->blocked != 0, hardware->isolated,
        };
        ret = 0;
    } else {
        ret = -ENODEV;
    }
    spin_unlock_irqrestore(&g_iommu_domain_lock, flags);
    return ret;
}

int riscv_iommu_dma_fault_poll(device_t *device, struct riscv_iommu_dma_fault *out)
{
    return riscv_iommu_fault_poll_owned(device, 0, out);
}

#if defined(CONFIG_DRIVER_RUNTIME_TEST) || !defined(A20_KERNEL_BUILD)
static uint64_t native_test_translation(uint16_t devid, uint64_t address, bool read)
{
    iommu_write64(IOMMU_REG_TR_REQ_IOVA, address);
    /* DID is [63:40]. Publish the high half before the low GO doorbell. */
    iommu_write32(IOMMU_REG_TR_REQ_CTL + 4, (uint32_t)devid << 8);
    iommu_write32(IOMMU_REG_TR_REQ_CTL, IOMMU_TR_CTL_GO | (read ? IOMMU_TR_CTL_NW : 0));
    for (unsigned i = 0; i < 1000000; i++)
        if (!(iommu_read32(IOMMU_REG_TR_REQ_CTL) & IOMMU_TR_CTL_GO))
            return iommu_read64(IOMMU_REG_TR_RESPONSE);
    panic("DRIVER_IOMMU_NATIVE: translation timeout");
}

/* EDU DMA uses a timer. Bound both elapsed time and iterations; timeout is a
 * fail-stop test result and must never proceed to free active DMA storage. */
static void native_test_edu_transfer(volatile uint8_t *bar, uint64_t source,
                                      uint64_t destination, bool to_ram)
{
    if (readl(bar + 0x98) & 1)
        panic("DRIVER_IOMMU_NATIVE: EDU unexpectedly busy (pins retained)");
    writel((uint32_t)(source >> 32), bar + 0x84);
    writel((uint32_t)source, bar + 0x80);
    writel((uint32_t)(destination >> 32), bar + 0x8c);
    writel((uint32_t)destination, bar + 0x88);
    writel(128, bar + 0x90);
    writel(0, bar + 0x94);
    wmb();
    writel(to_ram ? 3 : 1, bar + 0x98);
    uint64_t start = clock_get_ticks();
    uint64_t budget = 2 * clock_ticks_per_sec();
    for (unsigned i = 0; i < 20000000; i++) {
        if (!(readl(bar + 0x98) & 1))
            return;
        if (clock_get_ticks() - start >= budget)
            break;
    }
    panic("DRIVER_IOMMU_NATIVE: EDU DMA timeout (pins retained)");
}

struct native_watch_test {
    struct driver_fence *done;
    struct riscv_iommu_dma_fault fault;
};

static void native_test_fault_callback(void *opaque, int status,
                                       const struct riscv_iommu_dma_fault *fault)
{
    struct native_watch_test *test = opaque;
    test->fault = *fault;
    int error = status ? status : fault->isolated && !fault->isolation_error ? 0 : -EIO;
    (void)driver_fence_signal(test->done, error);
}

static void native_test_edu_roundtrip(device_t *device, struct driver_dma_domain *domain)
{
#define DMA_CHECK(test) do { if (!(test)) \
    panic("DRIVER_IOMMU_NATIVE: DMA FAIL line=%d: %s", __LINE__, #test); } while (0)
    volatile uint8_t *bar = pci_map_bar(device, 0);
    DMA_CHECK(bar);
    /* Keep the actual order-4 allocation through the mapping, without ever
     * treating its tails as independent frames. EDU crosses the IOVA page
     * boundary after the allocator caller has dropped its buffer reference. */
    struct driver_dma_buffer *buffer;
    struct driver_dma_mapping *buffer_mapping;
    DMA_CHECK(!driver_dma_buffer_create(device, PAGE_SIZE + 33, 65536, &buffer));
    uint8_t *bytes = driver_dma_buffer_data(buffer);
    uint64_t physical = driver_dma_buffer_address(buffer), buffer_address, buffer_next;
    DMA_CHECK(!(physical & 65535U));
    memset(bytes, 0xcc, 2 * PAGE_SIZE); /* Includes the explicitly exposed final-page padding. */
    for (unsigned i = 0; i < 128; i++) bytes[PAGE_SIZE - 64 + i] = (uint8_t)(i * 31U + 7U);
    DMA_CHECK(!driver_dma_map_buffer(domain, buffer, DRIVER_DMA_BIDIRECTIONAL, &buffer_mapping));
    DMA_CHECK(driver_dma_mapping_count(buffer_mapping) == 2);
    DMA_CHECK(!driver_dma_page_address(buffer_mapping, 0, &buffer_address));
    DMA_CHECK(!driver_dma_page_address(buffer_mapping, 1, &buffer_next));
    DMA_CHECK(buffer_next == buffer_address + PAGE_SIZE && buffer_address != physical);
    driver_dma_buffer_put(buffer);
    uint16_t saved_command = pci_cfg_read16(device, 4);
    pci_cfg_write16(device, 4, saved_command | 4U);
    native_test_edu_transfer(bar, buffer_address + PAGE_SIZE - 64, 0x40000, false);
    DMA_CHECK(!driver_dma_mapping_sync_for_cpu(buffer_mapping));
    memset(bytes + PAGE_SIZE - 64, 0, 128);
    DMA_CHECK(!driver_dma_mapping_sync_for_device(buffer_mapping));
    native_test_edu_transfer(bar, 0x40000, buffer_address + PAGE_SIZE - 64, true);
    DMA_CHECK(!driver_dma_mapping_sync_for_cpu(buffer_mapping));
    for (unsigned i = 0; i < 2 * PAGE_SIZE; i++) {
        uint8_t expected = i >= PAGE_SIZE - 64 && i < PAGE_SIZE + 64
                           ? (uint8_t)((i - (PAGE_SIZE - 64)) * 31U + 7U) : 0xcc;
        DMA_CHECK(bytes[i] == expected);
    }
    pci_cfg_write16(device, 4, saved_command & ~4U);
    DMA_CHECK(!(pci_cfg_read16(device, 4) & 4U));
    DMA_CHECK(!driver_dma_try_unmap_pages(&buffer_mapping) && !buffer_mapping);
    klog_event(KLOG_INFO, NULL, "DRIVER_IOMMU_BUFFER: PASS high_order=1 iova=1 dma=1 retained=1\n");

    for (unsigned kind = 0; kind < 3; kind++) {
        struct vmo *vmo;
        if (kind == 2) DMA_CHECK(!vmo_create_resident(3 * PAGE_SIZE, NULL, &vmo));
        else if (kind == 1) DMA_CHECK(!vmo_create_contiguous(3 * PAGE_SIZE, &vmo));
        else vmo = vmo_create(VMO_ANONYMOUS, 3 * PAGE_SIZE, 0);
        DMA_CHECK(vmo);
        if (kind == 2) {
            DMA_CHECK(vmo_peek_page(vmo, 1) != PFN_NONE && vmo_peek_page(vmo, 2) != PFN_NONE);
            DMA_CHECK(vmo_resize(vmo, 0) == -EOPNOTSUPP);
        }
        pfn_t vmo_first = vmo_get_page(vmo, 1), vmo_second = vmo_get_page(vmo, 2);
        DMA_CHECK(vmo_first != PFN_NONE && vmo_second != PFN_NONE);
        uint8_t *vmo_data[2] = {pfn_to_virt(vmo_first), pfn_to_virt(vmo_second)};
        memset(vmo_data[0], 0xcc, PAGE_SIZE);memset(vmo_data[1], 0xcc, PAGE_SIZE);
        for (unsigned i = 0; i < 128; i++)
            vmo_data[i < 64 ? 0 : 1][i < 64 ? PAGE_SIZE - 64 + i : i - 64] = (uint8_t)(i * 19U + 3U);
        struct driver_dma_mapping *vmo_mapping;
        int vmo_result = kind == 2 ?
            driver_dma_map_owned_vmo(domain, vmo, 1, 2, DRIVER_DMA_BIDIRECTIONAL, &vmo_mapping) :
            driver_dma_map_vmo(domain, vmo, 1, 2, DRIVER_DMA_BIDIRECTIONAL, &vmo_mapping);
        DMA_CHECK(!vmo_result);
        uint64_t vmo_address, vmo_next;
        DMA_CHECK(!driver_dma_page_address(vmo_mapping, 0, &vmo_address));
        DMA_CHECK(!driver_dma_page_address(vmo_mapping, 1, &vmo_next) && vmo_next == vmo_address + PAGE_SIZE);
        DMA_CHECK(vmo_address != pfn_to_phys(vmo_first) && vmo_next != pfn_to_phys(vmo_second));
        vmo_release(vmo); /* Drop the caller's reference before real DMA. */
        /* The resident mapping owns the original object, not just its selected
         * frames. Snapshot variants above still demonstrate independent pins. */
        if (kind == 2) {
            DMA_CHECK(vmo_peek_page(vmo, 0) != PFN_NONE);
            DMA_CHECK(vmo_peek_page(vmo, 1) == vmo_first && vmo_peek_page(vmo, 2) == vmo_second);
        }
        uint16_t vmo_command = pci_cfg_read16(device, 4);
        pci_cfg_write16(device, 4, vmo_command | 4U);
        native_test_edu_transfer(bar, vmo_address + PAGE_SIZE - 64, 0x40000, false);
        DMA_CHECK(!driver_dma_mapping_sync_for_cpu(vmo_mapping));
        memset(vmo_data[0] + PAGE_SIZE - 64, 0, 64);memset(vmo_data[1], 0, 64);
        DMA_CHECK(!driver_dma_mapping_sync_for_device(vmo_mapping));
        native_test_edu_transfer(bar, 0x40000, vmo_address + PAGE_SIZE - 64, true);
        DMA_CHECK(!driver_dma_mapping_sync_for_cpu(vmo_mapping));
        for (unsigned i = 0; i < 128; i++)
            DMA_CHECK(vmo_data[i < 64 ? 0 : 1][i < 64 ? PAGE_SIZE - 64 + i : i - 64] == (uint8_t)(i * 19U + 3U));
        for (unsigned i = 0; i < PAGE_SIZE - 64; i++) DMA_CHECK(vmo_data[0][i] == 0xcc);
        for (unsigned i = 64; i < PAGE_SIZE; i++) DMA_CHECK(vmo_data[1][i] == 0xcc);
        pci_cfg_write16(device, 4, vmo_command & ~4U);
        DMA_CHECK(!(pci_cfg_read16(device, 4) & 4U));
        DMA_CHECK(!driver_dma_try_unmap_pages(&vmo_mapping) && !vmo_mapping);
        if (kind == 2)
            klog_event(KLOG_INFO, NULL,
                       "DRIVER_IOMMU_RESIDENT_VMO: PASS canonical=1 fixed=1 dma=1 lifetime=1 owner=1\n");
        else if (kind == 1)
            klog_event(KLOG_INFO, NULL,
                       "DRIVER_IOMMU_CONTIGUOUS_VMO: PASS canonical=1 offset=1 dma=1 lifetime=1\n");
        else
            klog_event(KLOG_INFO, NULL, "DRIVER_IOMMU_VMO: PASS snapshot=1 offset=1 dma=1 lifetime=1\n");
    }


    pfn_t pages[2], gap;
    pages[0] = pfa_alloc_page(); gap = pfa_alloc_page(); pages[1] = pfa_alloc_page();
    DMA_CHECK(pages[0] != PFN_NONE && pages[1] != PFN_NONE && gap != PFN_NONE);
    if (pfn_to_phys(pages[1]) == pfn_to_phys(pages[0]) + PAGE_SIZE) {
        pfn_t swap = pages[1]; pages[1] = gap; gap = swap;
    }
    DMA_CHECK(pfn_to_phys(pages[1]) != pfn_to_phys(pages[0]) + PAGE_SIZE);
    uint8_t *first = pfn_to_virt(pages[0]), *second = pfn_to_virt(pages[1]);
    uint8_t *guard = pfn_to_virt(gap);
    memset(first, 0xcc, PAGE_SIZE); memset(second, 0xcc, PAGE_SIZE);
    memset(guard, 0x5a, PAGE_SIZE);
    for (unsigned i = 0; i < 128; i++) {
        uint8_t value = (uint8_t)(0xa5 ^ (i * 17));
        if (i < 64) first[PAGE_SIZE - 64 + i] = value;
        else second[i - 64] = value;
    }
    struct driver_dma_mapping *mapping;
    DMA_CHECK(!driver_dma_map_pages(domain, pages, 2, DRIVER_DMA_BIDIRECTIONAL, &mapping));
    uint64_t address, next;
    DMA_CHECK(!driver_dma_page_address(mapping, 0, &address));
    DMA_CHECK(!driver_dma_page_address(mapping, 1, &next) && next == address + PAGE_SIZE);
    DMA_CHECK(address != pfn_to_phys(pages[0]) && next != pfn_to_phys(pages[1]));
    frame_put(pages[0]); frame_put(pages[1]); /* Mapping owns the RAM refs. */
    uint16_t command = pci_cfg_read16(device, 4);
    pci_cfg_write16(device, 4, command | 4);
    native_test_edu_transfer(bar, address + PAGE_SIZE - 64, 0x40000, false);
    DMA_CHECK(!driver_dma_mapping_sync_for_cpu(mapping));
    memset(first + PAGE_SIZE - 64, 0, 64); memset(second, 0, 64);
    DMA_CHECK(!driver_dma_mapping_sync_for_device(mapping));
    native_test_edu_transfer(bar, 0x40000, address + PAGE_SIZE - 64, true);
    DMA_CHECK(!driver_dma_mapping_sync_for_cpu(mapping));
    for (unsigned i = 0; i < 128; i++)
        DMA_CHECK((i < 64 ? first[PAGE_SIZE - 64 + i] : second[i - 64]) == (uint8_t)(0xa5 ^ (i * 17)));
    for (unsigned i = 0; i < PAGE_SIZE; i++) {
        DMA_CHECK(guard[i] == 0x5a);
        if (i < PAGE_SIZE - 64) DMA_CHECK(first[i] == 0xcc);
        if (i >= 64) DMA_CHECK(second[i] == 0xcc);
    }
    pci_cfg_write16(device, 4, command & ~4U);
    /* Keep test-owned guard references over the negative DMA attempt. Even
     * a stale-translation regression must not corrupt reallocated RAM. */
    frame_get(pages[0]); frame_get(pages[1]);
    DMA_CHECK(!driver_dma_try_unmap_pages(&mapping) && !mapping);
    memset(first, 0x3c, PAGE_SIZE); memset(second, 0x3c, PAGE_SIZE);
    dma_sync_for_device(first, PAGE_SIZE); dma_sync_for_device(second, PAGE_SIZE);
    uint32_t before_fault = iommu_read32(IOMMU_REG_FQT);
    pci_cfg_write16(device, 4, command | 4);
    native_test_edu_transfer(bar, 0x40000, address + PAGE_SIZE - 64, true);
    DMA_CHECK(iommu_read32(IOMMU_REG_FQT) != before_fault);
    struct native_watch_test test = {.done=driver_fence_create()};
    DMA_CHECK(test.done);
    driver_fence_get(test.done); /* Producer lives until watch stop drains it. */
    struct riscv_iommu_dma_watch *watch;
    uint64_t period = clock_ticks_per_sec() / 100;
    DMA_CHECK(!riscv_iommu_dma_watch_start(device, period ? period : 1,
                native_test_fault_callback, &test, &watch));
    DMA_CHECK(!driver_fence_wait(test.done, clock_get_ticks() + 2 * clock_ticks_per_sec(), false));
    DMA_CHECK(!riscv_iommu_dma_watch_stop(&watch, clock_get_ticks() + 2 * clock_ticks_per_sec()));
    struct riscv_iommu_dma_fault fault = test.fault;
    driver_fence_put(test.done); driver_fence_put(test.done);
    DMA_CHECK(fault.count && fault.cause == 15 && fault.blocked && fault.isolated);
    DMA_CHECK(!fault.queue_error && !fault.isolation_error);
    DMA_CHECK(fault.address >= address && fault.address < next + PAGE_SIZE);
    DMA_CHECK(!(pci_cfg_read16(device, 4) & 4));
    DMA_CHECK(driver_dma_map_pages(domain, &gap, 1, DRIVER_DMA_TO_DEVICE, &mapping) == -EIO);
    DMA_CHECK(!mapping);
    dma_sync_for_cpu(first, PAGE_SIZE); dma_sync_for_cpu(second, PAGE_SIZE);
    for (unsigned i = 0; i < PAGE_SIZE; i++)
        DMA_CHECK(first[i] == 0x3c && second[i] == 0x3c && guard[i] == 0x5a);
    frame_put(pages[0]); frame_put(pages[1]);
    frame_put(gap);
#undef DMA_CHECK
}

void driver_iommu_native_selftest(void)
{
#define IOMMU_CHECK(test) do { if (!(test)) \
    panic("DRIVER_IOMMU_NATIVE: FAIL line=%d: %s", __LINE__, #test); } while (0)
    pci_user_device_info_t info;
    IOMMU_CHECK(!pci_user_device_find(0x1234, 0x11e8, &info));
    device_t *device = device_find_get_by_mmio(info.bar0_phys);
    IOMMU_CHECK(device && !device->drv && !device->user_owned);
    uint16_t command = pci_cfg_read16(device, 4);
    pci_cfg_write16(device, 4, command & ~4U);
    struct driver_dma_domain *domain = NULL;
    pci_requester_reservation_t *reservation = NULL;
    uint64_t before_context = iommu_dc(info.devid)[0];
    IOMMU_CHECK(!pci_requester_reserve(device, 0, &info.devid, 1, &reservation));
    IOMMU_CHECK(riscv_iommu_dma_domain_create(device, &domain) == -EBUSY && !domain);
    IOMMU_CHECK(riscv_iommu_domain_claim(info.devid, 0x10000) < 0);
    IOMMU_CHECK(iommu_dc(info.devid)[0] == before_context);
    pci_requester_release(reservation);
    IOMMU_CHECK(!riscv_iommu_dma_domain_create(device, &domain));
    IOMMU_CHECK(pci_requester_reserve(device, 0, &info.devid, 1, &reservation) == -EBUSY);
    IOMMU_CHECK(!reservation && riscv_iommu_domain_claim(info.devid, 0x10000) < 0);
    pfn_t pages[2] = {pfa_alloc_page(), pfa_alloc_page()};
    IOMMU_CHECK(pages[0] != PFN_NONE && pages[1] != PFN_NONE);
    uint64_t physical[2] = {pfn_to_phys(pages[0]), pfn_to_phys(pages[1])};
    struct driver_dma_mapping *mapping;
    IOMMU_CHECK(!driver_dma_map_pages(domain, pages, 2, DRIVER_DMA_TO_DEVICE, &mapping));
    frame_put(pages[0]); frame_put(pages[1]);
    uint64_t address = 0;
    for (unsigned i = 0; i < 2; i++) {
        IOMMU_CHECK(!driver_dma_page_address(mapping, i, &address));
        IOMMU_CHECK(address != physical[i]);
        uint64_t response = native_test_translation(info.devid, address, true);
        uint64_t ppn = response & IOMMU_TR_RESP_PPN;
        bool matches = ppn == ((physical[i] >> 2) & IOMMU_TR_RESP_PPN);
#ifdef CONFIG_IOMMU_TRRESP_LEGACY_PPN
        matches |= ppn == ((physical[i] >> 12) & IOMMU_TR_RESP_PPN);
#endif
        IOMMU_CHECK(!(response & IOMMU_TR_RESP_FAULT) && matches);
        IOMMU_CHECK(native_test_translation(info.devid, address, false) & IOMMU_TR_RESP_FAULT);
    }
    IOMMU_CHECK(!driver_dma_try_unmap_pages(&mapping) && !mapping);
    IOMMU_CHECK(native_test_translation(info.devid, address, true) & IOMMU_TR_RESP_FAULT);
    native_test_edu_roundtrip(device, domain);
    IOMMU_CHECK(!driver_dma_domain_shutdown(domain));
    IOMMU_CHECK(native_test_translation(info.devid, address, true) & IOMMU_TR_RESP_FAULT);
    IOMMU_CHECK(pci_requester_reserve(device, 0, &info.devid, 1, &reservation) == -EBUSY);
    driver_dma_domain_put(domain);
    IOMMU_CHECK(!pci_requester_reserve(device, 0, &info.devid, 1, &reservation));
    pci_requester_release(reservation);
    IOMMU_CHECK(!riscv_iommu_domain_claim(info.devid, 0x10000));
    IOMMU_CHECK(!riscv_iommu_domain_claim(info.devid, 0x10000));
    IOMMU_CHECK(pci_requester_reserve(device, 0, &info.devid, 1, &reservation) == -EBUSY);
    IOMMU_CHECK(!reservation && !riscv_iommu_domain_release(info.devid, 0x10000));
    IOMMU_CHECK(!pci_requester_reserve(device, 0, &info.devid, 1, &reservation));
    pci_requester_release(reservation);
    pci_cfg_write16(device, 4, command);
    device_put(device);
    klog_event(KLOG_INFO, NULL, "DRIVER_IOMMU_REQUESTER: PASS native=1 user=1 conflict=1 release=1\n");
    klog_event(KLOG_INFO, NULL,
               "DRIVER_IOMMU_NATIVE: PASS map=1 translation=1 readonly=1 unmap=1 detach=1 dma=1 cross_page=1 fault=1 watch=1\n");
#undef IOMMU_CHECK
}
#endif

static int riscv_iommu_remove(device_t *dev)
{
    (void)dev;
    iommu_unregister_provider(&riscv_iommu_pci_ops);
    g_iommu_ready = 0;
    g_iommu_base = 0;
    return 0;
}

/* Diagnostic before the driver binding pass. */
void riscv_iommu_early_probe(void)
{
    uint32_t id = arch_pci_config_read32(0, 1, 0, 0x00);
    if ((id & 0xffffu) != RISCV_IOMMU_VENDOR ||
        (id >> 16) != RISCV_IOMMU_DEVICE)
        return;
    klog_event(KLOG_INFO, "IOMMU", "riscv-iommu PCI present at 00:01.0 (driver probe follows)\n");
}

static driver_t riscv_iommu_driver = {
    .name = "riscv-iommu",
    .id_table = riscv_iommu_ids,
    .bus = &pci_bus,
    .probe = riscv_iommu_probe,
    .remove = riscv_iommu_remove,
    .class_type = DEV_CLASS_NONE,
};

DRIVER_REGISTER(riscv_iommu_driver);
