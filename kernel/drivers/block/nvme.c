/* Shared NVME device implementation; module packaging is separate. */
#include <stdint.h>
#include "drivers/core/driver_register.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/block/block_dev.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "core/consts.h"
#include "core/defs.h"
#include "core/errno.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "proc/proc.h"

#define NVME_REG_CAP   0x00U
#define NVME_REG_INTMS 0x0cU
#define NVME_REG_INTMC 0x10U
#define NVME_REG_CC    0x14U
#define NVME_REG_CSTS  0x1cU
#define NVME_REG_AQA   0x24U
#define NVME_REG_ASQ   0x28U
#define NVME_REG_ACQ   0x30U
#define NVME_REG_DBS   0x1000U

#define NVME_CC_EN             1U
#define NVME_CC_CSS_CSI        (6U << 4)
#define NVME_CC_MPS_SHIFT      7U
#define NVME_CSTS_RDY          1U
#define NVME_CSTS_CFS          2U
#define NVME_ADMIN_CREATE_SQ   0x01U
#define NVME_ADMIN_CREATE_CQ   0x05U
#define NVME_ADMIN_IDENTIFY    0x06U
#define NVME_ADMIN_SET_FEATURE 0x09U
#define NVME_NVM_FLUSH         0x00U
#define NVME_NVM_WRITE         0x01U
#define NVME_NVM_READ          0x02U
#define NVME_ZONE_MANAGEMENT   0x79U
#define NVME_ZONE_REPORT       0x7aU
#define NVME_ZONE_RESET        0x04U
#define NVME_CNS_NS_DESCRIPTOR 0x03U
#define NVME_CNS_CSI_NAMESPACE 0x05U
#define NVME_NIDT_CSI         0x04U
#define NVME_CSI_NVM          0U
#define NVME_CSI_ZNS          2U
#define NVME_FID_NUM_QUEUES    0x07U

#define NVME_CAP_CSS_NVM       (1ULL << 37)
#define NVME_CAP_CSS_CSI       (1ULL << 43)
#define NVME_CAP_TO_SHIFT      24U
#define NVME_CAP_TO_MASK       0xffU
#define NVME_CAP_MPSMIN_SHIFT  48U
#define NVME_CAP_MPSMAX_SHIFT  52U
#define NVME_CAP_MPS_MASK      0x0fU

#define NVME_ADMIN_DEPTH 16U
#define NVME_IO_DEPTH    64U
#define NVME_DMA_BYTES   (2U * PAGE_SIZE)
#define NVME_COMMAND_TIMEOUT_MS 5000U
#define NVME_COMMAND_TIMEOUT_TICKS MS_TO_TICKS(NVME_COMMAND_TIMEOUT_MS)
/* Hybrid completion window: TCG completions usually land well within a
 * millisecond.  Polling the CQ for that bounded window avoids the IRQ
 * round-trip and the park/commit context switch; a longer wait parks the
 * task so it never busy-spins for the full timeout. */
#define NVME_HYBRID_PRE_POLL_US 800U
/* Bounded park chunk: a missed wake (shared line, lost edge) must degrade
 * to a re-check, not to a full command-timeout stall. */
#define NVME_PARK_CHUNK_MS 50U
/* CREATE_CQ cdw11: bit0 = physically contiguous, bit1 = interrupts
 * enabled; the interrupt vector (bits 31:16) stays 0, the single
 * pin-based IV this driver uses. */
#define NVME_CQ_CDW11_PC     0x1U
#define NVME_CQ_CDW11_IEN    0x2U

typedef struct __attribute__((packed)) nvme_sqe {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t reserved[2];
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} nvme_sqe_t;

typedef struct __attribute__((packed)) nvme_cqe {
    uint32_t result;
    uint32_t reserved;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
} nvme_cqe_t;

_Static_assert(sizeof(nvme_sqe_t) == 64, "NVMe SQE size");
_Static_assert(sizeof(nvme_cqe_t) == 16, "NVMe CQE size");
_Static_assert(PAGE_SIZE_BITS >= 12, "NVMe page size encoding");

typedef struct nvme_queue {
    nvme_sqe_t *sq;
    nvme_cqe_t *cq;
    uint64_t sq_dma;
    uint64_t cq_dma;
    volatile uint32_t *sq_db;
    volatile uint32_t *cq_db;
    uint16_t depth;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t next_cid;
    uint8_t phase;
    /* Parked submitters woken by the completion IRQ; internally locked,
     * so the IRQ top-half may collect without holding any driver lock. */
    wait_queue_t waiters;
} nvme_queue_t;

typedef struct nvme_controller {
    uintptr_t regs;
    uint32_t stride;
    uint32_t ready_timeout_ms;
    uint32_t namespace_id;
    uint32_t sector_size;
    uint64_t capacity;
    uint64_t zone_sectors;
    bool multiple_command_sets;
    nvme_queue_t admin;
    nvme_queue_t io;
    void *identify;
    uint64_t identify_dma;
    void *bounce;
    uint64_t bounce_dma;
    mutex_t io_lock;
    volatile int failed;
    int stopping;
    int stopped;
    int hardware_live;
    int irq;
    int irq_registered;
} nvme_controller_t;

static inline volatile void *nvme_reg(nvme_controller_t *ctrl, uint32_t off)
{
    return (volatile void *)(ctrl->regs + off);
}

static int nvme_capabilities_supported(uint64_t cap)
{
    uint32_t memory_page_size = PAGE_SIZE_BITS - 12U;
    uint32_t minimum = (uint32_t)(cap >> NVME_CAP_MPSMIN_SHIFT) &
                       NVME_CAP_MPS_MASK;
    uint32_t maximum = (uint32_t)(cap >> NVME_CAP_MPSMAX_SHIFT) &
                       NVME_CAP_MPS_MASK;
    return (cap & (NVME_CAP_CSS_NVM | NVME_CAP_CSS_CSI)) && minimum <= memory_page_size &&
           memory_page_size <= maximum;
}

#ifdef CONFIG_NVME_SMOKE_TEST
static int nvme_capability_smoke_test(void)
{
    uint64_t compatible = NVME_CAP_CSS_NVM;
    uint64_t page_too_small = NVME_CAP_CSS_NVM |
                              (1ULL << NVME_CAP_MPSMIN_SHIFT) |
                              (1ULL << NVME_CAP_MPSMAX_SHIFT);
    if (!nvme_capabilities_supported(compatible) ||
        nvme_capabilities_supported(0) ||
        nvme_capabilities_supported(page_too_small))
        return -EIO;
    klog_event(KLOG_INFO, NULL, "NVME_CAP_SMOKE: PASS\n");
    return 0;
}
#endif

static int nvme_wait_ready(nvme_controller_t *ctrl, int ready)
{
    for (unsigned ms = 0; ms < ctrl->ready_timeout_ms; ms++) {
        uint32_t csts = readl(nvme_reg(ctrl, NVME_REG_CSTS));
        if (csts == UINT32_MAX)
            return -ENODEV;
        /* Fatal status cannot certify enable, but RDY=0 still confirms a
         * requested disable. Do not free storage merely because CFS is set. */
        if (ready && (csts & NVME_CSTS_CFS))
            return -EIO;
        if (!!(csts & NVME_CSTS_RDY) == !!ready)
            return 0;
        mdelay(1);
    }
    return -ETIMEDOUT;
}

static int nvme_queue_alloc(nvme_controller_t *ctrl, nvme_queue_t *q,
                            uint16_t qid, uint16_t depth, device_t *dev)
{
    memset(q, 0, sizeof(*q));
    q->sq = dma_alloc_coherent_aligned(dev, PAGE_SIZE, PAGE_SIZE, &q->sq_dma);
    q->cq = dma_alloc_coherent_aligned(dev, PAGE_SIZE, PAGE_SIZE, &q->cq_dma);
    if (!q->sq || !q->cq)
        return -ENOMEM;
    q->depth = depth;
    q->phase = 1;
    wait_queue_init(&q->waiters);
    uintptr_t db = ctrl->regs + NVME_REG_DBS;
    q->sq_db = (volatile uint32_t *)(db + (2U * qid) * ctrl->stride);
    q->cq_db = (volatile uint32_t *)(db + (2U * qid + 1U) * ctrl->stride);
    return 0;
}

static void nvme_queue_free(nvme_queue_t *q)
{
    if (q->cq)
        dma_free_coherent_aligned(q->cq, PAGE_SIZE, q->cq_dma);
    if (q->sq)
        dma_free_coherent_aligned(q->sq, PAGE_SIZE, q->sq_dma);
    memset(q, 0, sizeof(*q));
}

/* NVME_COMPLETION_MODEL:
 * - The submitter owns cq_head/cq_db exclusively; the IRQ handler never
 *   touches queue state, it only wakes parked submitters.
 * - nvme_cq_consume() returns -EAGAIN when the CQ has no new entry, 0 on a
 *   successful completion, and -EIO on a failed or mismatched one. */
static int nvme_cq_consume(nvme_controller_t *ctrl, nvme_queue_t *q,
                           uint16_t expect_cid, uint32_t *result)
{
    nvme_cqe_t *cqe = &q->cq[q->cq_head];
    dma_sync_for_cpu(cqe, sizeof(*cqe));
    if ((cqe->status & 1U) != q->phase)
        return -EAGAIN;
    uint16_t status = (uint16_t)(cqe->status >> 1);
    uint16_t completed = cqe->cid;
    if (result)
        *result = cqe->result;
    q->cq_head++;
    if (q->cq_head == q->depth) {
        q->cq_head = 0;
        q->phase ^= 1U;
    }
    writel(q->cq_head, q->cq_db);
    if (completed != expect_cid) {
        __atomic_store_n(&ctrl->failed, 1, __ATOMIC_RELEASE);
        return -EIO;
    }
    return status ? -EIO : 0;
}

/* NVME_IRQ_MODEL:
 * - The controller runs with a single pin-based interrupt vector (IV0) for
 *   the I/O queue.  INTx is level-triggered and active-low: the line stays
 *   asserted until the completion queue entry is retired, and retiring it is
 *   the submitter's job, not the handler's.
 * - The handler therefore masks the line before it returns
 *   (NVME_LEVEL_IRQ_MODEL below).  The submitter re-arms it once the entry
 *   is consumed.  Leaving the line unmasked makes the still-asserted level
 *   re-interrupt as soon as any return path enables interrupts, and that
 *   recursion runs on the interrupted task's kernel stack.
 * - The handler is a pure top-half: it collects parked waiters on both
 *   queues, then each woken submitter re-checks its own CQ.  A spurious or
 *   shared-line invocation degrades to one masked line plus one no-op wake;
 *   the next submission re-arms it. */
static int nvme_irq_handler(int irq, void *priv)
{
    nvme_controller_t *ctrl = (nvme_controller_t *)priv;
    if (!ctrl)
        return 0;
    /*
     * NVME_LEVEL_IRQ_MODEL (INTx, IRQF_ONESHOT):
     * The line is level-triggered and stays asserted until the submitting
     * thread retires the completion queue entry.  This handler must not touch
     * queue state, so it cannot quiesce the source: it is registered with
     * IRQF_ONESHOT, which makes the core leave the line masked after the
     * handler returns.  nvme_submit() re-arms it with irq_enable() once it has
     * consumed the completion.  Without that shape the asserted line is
     * re-delivered as soon as an interrupt return enables interrupts, and the
     * recusion nests interrupt entry on the interrupted task's kernel stack.
     */
    (void)irq;
    proc_wake_q_t wake_q;
    proc_wake_q_init(&wake_q);
    (void)wait_queue_collect_all(&ctrl->io.waiters, 0, PROC_WAKE_EVENT,
                                 &wake_q, NULL);
    (void)wait_queue_collect_all(&ctrl->admin.waiters, 0, PROC_WAKE_EVENT,
                                 &wake_q, NULL);
    (void)proc_wake_q_flush(&wake_q);
    return 0;
}

static int nvme_submit(nvme_controller_t *ctrl, nvme_queue_t *q,
                       const nvme_sqe_t *request,
                       uint32_t *result)
{
    uint16_t tail = q->sq_tail;
    uint16_t cid = q->next_cid++;
    nvme_sqe_t *cmd = &q->sq[tail];
    *cmd = *request;
    cmd->cdw0 = (cmd->cdw0 & 0xffffU) | ((uint32_t)cid << 16);
    dma_sync_for_device(cmd, sizeof(*cmd));
    q->sq_tail = (uint16_t)((tail + 1U) % q->depth);
    writel(q->sq_tail, q->sq_db);

    uint64_t start = timer_get_ticks();
    uint64_t deadline = start + NVME_COMMAND_TIMEOUT_TICKS;
    uint64_t pre_poll_until = start + US_TO_TICKS(NVME_HYBRID_PRE_POLL_US);
    int use_irq = ctrl->irq_registered && q == &ctrl->io;
    int ret;

    if (use_irq) {
        /* Recover from an interrupt that fired after the previous command's
         * completion was consumed but before it was re-armed: IRQF_ONESHOT
         * leaves that line masked, and nothing else would re-enable it. */
        irq_enable((uint32_t)ctrl->irq);
    }

    for (;;) {
        ret = nvme_cq_consume(ctrl, q, cid, result);
        if (ret != -EAGAIN)
            break;
        if (!use_irq) {
            if (timer_get_ticks() >= deadline) {
                ret = -ETIMEDOUT;
                break;
            }
            udelay(1000);
            continue;
        }
        uint64_t now = timer_get_ticks();
        if (now >= deadline) {
            ret = -ETIMEDOUT;
            break;
        }
        if (now < pre_poll_until) {
            udelay(20);
            continue;
        }
        /* Park until the completion IRQ fires; the bounded chunk turns a
         * hypothetical missed wake into a re-check instead of a stall. */
        uint64_t chunk = now + MS_TO_TICKS(NVME_PARK_CHUNK_MS);
        if (chunk > deadline)
            chunk = deadline;
        proc_wait_token_t token =
            proc_park_prepare(PROC_WAIT_UNINTERRUPTIBLE, chunk);
        wait_queue_entry_t entry = {0};
        wait_queue_link(&q->waiters, &entry, token, 0);
        /* Re-check after linking: a completion that landed between the
         * consume above and the link makes the sleep unnecessary. */
        ret = nvme_cq_consume(ctrl, q, cid, result);
        if (ret != -EAGAIN) {
            wait_queue_unlink(&q->waiters, &entry);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            break;
        }
        /* The handler masks the level line; re-arm it before sleeping so a
         * completion that lands in this window still delivers its wake. */
        irq_enable((uint32_t)ctrl->irq);
        (void)proc_park_commit(token);
        wait_queue_unlink(&q->waiters, &entry);
        proc_park_finish(token);
    }

    if (use_irq) {
        /* IRQF_ONESHOT left the line masked; re-arm it now that the
         * completion (when there was one) has been retired.  A completion
         * that landed while masked re-asserts the line and is delivered
         * again as soon as the entry is unmasked. */
        irq_enable((uint32_t)ctrl->irq);
    }
    if (ret == -ETIMEDOUT)
        __atomic_store_n(&ctrl->failed, 1, __ATOMIC_RELEASE);
    return ret;
}

static int nvme_admin(nvme_controller_t *ctrl, uint8_t opcode,
                      uint32_t nsid, uint64_t prp1, uint32_t cdw10,
                      uint32_t cdw11, uint32_t *result)
{
    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = opcode;
    cmd.nsid = nsid;
    cmd.prp1 = prp1;
    cmd.cdw10 = cdw10;
    cmd.cdw11 = cdw11;
    return nvme_submit(ctrl, &ctrl->admin, &cmd, result);
}

static int nvme_io_cmd(nvme_controller_t *ctrl, uint8_t opcode,
                       uint64_t lba, uint16_t sectors)
{
    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = opcode;
    cmd.nsid = ctrl->namespace_id;
    if (opcode != NVME_NVM_FLUSH) {
        cmd.prp1 = ctrl->bounce_dma;
        if ((uint32_t)sectors * ctrl->sector_size > PAGE_SIZE)
            cmd.prp2 = ctrl->bounce_dma + PAGE_SIZE;
        cmd.cdw10 = (uint32_t)lba;
        cmd.cdw11 = (uint32_t)(lba >> 32);
        cmd.cdw12 = sectors - 1U;
    }
    if (__atomic_load_n(&ctrl->stopping, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (__atomic_load_n(&ctrl->failed, __ATOMIC_ACQUIRE))
        return -EIO;
    return nvme_submit(ctrl, &ctrl->io, &cmd, NULL);
}

static int nvme_identify_command_set(nvme_controller_t *ctrl, uint32_t nsid, unsigned format)
{
    if (!ctrl->multiple_command_sets)
        return 0;

    memset(ctrl->identify, 0, PAGE_SIZE);
    if (nvme_admin(ctrl, NVME_ADMIN_IDENTIFY, nsid, ctrl->identify_dma,
                   NVME_CNS_NS_DESCRIPTOR, 0, NULL) < 0)
        return -EIO;
    dma_sync_for_cpu(ctrl->identify, PAGE_SIZE);
    const uint8_t *desc = ctrl->identify;
    uint8_t csi = NVME_CSI_NVM;
    for (size_t off = 0; off + 4 <= 4096 && desc[off + 1]; ) {
        unsigned size = desc[off + 1];
        if (size > 4096 - off - 4)
            return -EIO;
        if (desc[off] == NVME_NIDT_CSI) {
            if (size != 1)
                return -EIO;
            csi = desc[off + 4];
            break;
        }
        off += 4 + size;
    }
    if (csi == NVME_CSI_NVM)
        return 0;
    if (csi != NVME_CSI_ZNS)
        return -EOPNOTSUPP;

    memset(ctrl->identify, 0, PAGE_SIZE);
    if (nvme_admin(ctrl, NVME_ADMIN_IDENTIFY, nsid, ctrl->identify_dma,
                   NVME_CNS_CSI_NAMESPACE, NVME_CSI_ZNS << 24, NULL) < 0)
        return -EIO;
    dma_sync_for_cpu(ctrl->identify, PAGE_SIZE);
    /* Identify Namespace ZNS, LBA Format Extension (16 bytes per format). */
    uint64_t sectors;
    memcpy(&sectors, (const uint8_t *)ctrl->identify + 2816 + format * 16, sizeof(sectors));
    if (!sectors || (sectors & (sectors - 1)))
        return -EOPNOTSUPP;
    ctrl->zone_sectors = sectors;
    return 0;
}

static int nvme_report_zone(device_t *dev, uint64_t lba, block_zone_t *zone)
{
    nvme_controller_t *ctrl = dev->drv_priv;
    if (!ctrl->zone_sectors || lba >= ctrl->capacity)
        return -EINVAL;

    const uint64_t start = lba & ~(ctrl->zone_sectors - 1);
    const uint64_t length = MIN(ctrl->zone_sectors, ctrl->capacity - start);
    enum { REPORT_BYTES = 128, ZONE_DESCRIPTOR = 64 };
    nvme_sqe_t cmd = {
        .cdw0 = NVME_ZONE_REPORT,
        .nsid = ctrl->namespace_id,
        .prp1 = ctrl->bounce_dma,
        .cdw10 = (uint32_t)start,
        .cdw11 = (uint32_t)(start >> 32),
        .cdw12 = REPORT_BYTES / 4 - 1,
        .cdw13 = 1U << 16, /* Partial report, all zone states. */
    };
    mutex_lock(&ctrl->io_lock);
    if (__atomic_load_n(&ctrl->stopping, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&ctrl->failed, __ATOMIC_ACQUIRE)) {
        mutex_unlock(&ctrl->io_lock);
        return -EIO;
    }
    dma_sync_for_device(ctrl->bounce, REPORT_BYTES);
    int rc = nvme_submit(ctrl, &ctrl->io, &cmd, NULL);
    if (!rc) {
        dma_sync_for_cpu(ctrl->bounce, REPORT_BYTES);
        const uint8_t *data = ctrl->bounce;
        uint64_t count, reported_start, capacity, pointer;
        memcpy(&count, data, sizeof(count));
        data += ZONE_DESCRIPTOR;
        unsigned state = data[1] >> 4;
        memcpy(&capacity, data + 8, sizeof(capacity));
        memcpy(&reported_start, data + 16, sizeof(reported_start));
        memcpy(&pointer, data + 24, sizeof(pointer));

        if (count != 1 || (data[0] & 15U) != 2 || reported_start != start ||
            !capacity || capacity > length) {
            rc = -EIO;
        } else if (state == 13 || state == 15) { /* read-only / offline */
            *zone = (block_zone_t){start, length, capacity, start, BLOCK_ZONE_UNAVAILABLE};
        } else {
            if (state == 1) pointer = start; /* empty */
            if (state == 14) pointer = start + capacity; /* full */
            if ((state < 1 || (state > 4 && state != 14)) ||
                pointer < start || pointer - start > capacity) {
                rc = -EIO;
            } else {
                *zone = (block_zone_t){start, length, capacity, pointer, BLOCK_ZONE_SEQUENTIAL};
            }
        }
    }
    mutex_unlock(&ctrl->io_lock);
    return rc;
}

static int nvme_reset_zone(device_t *dev, uint64_t start)
{
    nvme_controller_t *ctrl = dev->drv_priv;
    if (!ctrl->zone_sectors || start >= ctrl->capacity || start % ctrl->zone_sectors)
        return -EINVAL;
    nvme_sqe_t cmd = {
        .cdw0 = NVME_ZONE_MANAGEMENT,
        .nsid = ctrl->namespace_id,
        .cdw10 = (uint32_t)start,
        .cdw11 = (uint32_t)(start >> 32),
        .cdw13 = NVME_ZONE_RESET,
    };
    mutex_lock(&ctrl->io_lock);
    int rc = -EIO;
    if (!__atomic_load_n(&ctrl->stopping, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&ctrl->failed, __ATOMIC_ACQUIRE))
        rc = nvme_submit(ctrl, &ctrl->io, &cmd, NULL);
    mutex_unlock(&ctrl->io_lock);
    return rc;
}

static const struct driver_block_zone_ops nvme_zone_ops = {
    .report = nvme_report_zone,
    .reset = nvme_reset_zone,
};

static int nvme_identify(nvme_controller_t *ctrl)
{
    memset(ctrl->identify, 0, PAGE_SIZE);
    if (nvme_admin(ctrl, NVME_ADMIN_IDENTIFY, 0, ctrl->identify_dma,
                   1U, 0, NULL) < 0)
        return -EIO;
    dma_sync_for_cpu(ctrl->identify, PAGE_SIZE);
    uint32_t namespaces;
    memcpy(&namespaces, (uint8_t *)ctrl->identify + 516, sizeof(namespaces));
    if (!namespaces)
        return -ENODEV;

    for (uint32_t nsid = 1; nsid <= namespaces; nsid++) {
        memset(ctrl->identify, 0, PAGE_SIZE);
        if (nvme_admin(ctrl, NVME_ADMIN_IDENTIFY, nsid,
                       ctrl->identify_dma, 0, 0, NULL) < 0)
            continue;
        dma_sync_for_cpu(ctrl->identify, PAGE_SIZE);
        uint8_t *id = ctrl->identify;
        uint64_t nsze;
        memcpy(&nsze, id, sizeof(nsze));
        uint8_t flbas = id[26] & 0x0fU;
        uint32_t lbaf = 128U + (uint32_t)flbas * 4U;
        uint16_t metadata_size;
        memcpy(&metadata_size, id + lbaf, sizeof(metadata_size));
        uint8_t ds = id[lbaf + 2U];
        if (!nsze || metadata_size != 0 || ds < 9U || ds > 13U)
            continue;
        if (nvme_identify_command_set(ctrl, nsid, flbas) < 0)
            continue;
        ctrl->namespace_id = nsid;
        ctrl->sector_size = 1U << ds;
        ctrl->capacity = nsze;
        return 0;
    }
    return -ENODEV;
}

static int nvme_rw(device_t *dev, uint64_t lba, void *buffer,
                   size_t sectors, int write)
{
    nvme_controller_t *ctrl = dev ? dev->drv_priv : NULL;
    if (!ctrl || !buffer || !sectors || lba >= ctrl->capacity ||
        sectors > ctrl->capacity - lba)
        return -EINVAL;
    uint8_t *cursor = buffer;
    uint32_t max_sectors = NVME_DMA_BYTES / ctrl->sector_size;
    if (!max_sectors)
        return -EOPNOTSUPP;
    mutex_lock(&ctrl->io_lock);
    if (__atomic_load_n(&ctrl->stopping, __ATOMIC_ACQUIRE)) {
        mutex_unlock(&ctrl->io_lock);
        return -ENODEV;
    }
    while (sectors) {
        uint16_t chunk = sectors > max_sectors ? (uint16_t)max_sectors :
                                                  (uint16_t)sectors;
        if (ctrl->zone_sectors) {
            uint64_t remaining = ctrl->zone_sectors - lba % ctrl->zone_sectors;
            chunk = MIN(chunk, remaining);
        }
        size_t bytes = (size_t)chunk * ctrl->sector_size;
        if (write) {
            memcpy(ctrl->bounce, cursor, bytes);
        }
        dma_sync_for_device(ctrl->bounce, bytes);
        int ret = nvme_io_cmd(ctrl, write ? NVME_NVM_WRITE : NVME_NVM_READ,
                              lba, chunk);
        if (ret < 0) {
            mutex_unlock(&ctrl->io_lock);
            return ret;
        }
        if (!write) {
            dma_sync_for_cpu(ctrl->bounce, bytes);
            memcpy(cursor, ctrl->bounce, bytes);
        }
        cursor += bytes;
        lba += chunk;
        sectors -= chunk;
    }
    mutex_unlock(&ctrl->io_lock);
    return 0;
}

static int nvme_read(device_t *dev, uint64_t lba, void *buf, size_t sectors)
{
    return nvme_rw(dev, lba, buf, sectors, 0);
}

static int nvme_write(device_t *dev, uint64_t lba, const void *buf,
                      size_t sectors)
{
    return nvme_rw(dev, lba, (void *)buf, sectors, 1);
}

static int nvme_flush(device_t *dev)
{
    nvme_controller_t *ctrl = dev ? dev->drv_priv : NULL;
    if (!ctrl)
        return -ENODEV;
    mutex_lock(&ctrl->io_lock);
    int ret = nvme_io_cmd(ctrl, NVME_NVM_FLUSH, 0, 0);
    mutex_unlock(&ctrl->io_lock);
    return ret;
}

static uint64_t nvme_capacity(device_t *dev)
{
    nvme_controller_t *ctrl = dev ? dev->drv_priv : NULL;
    return ctrl ? ctrl->capacity : 0;
}

static uint32_t nvme_sector_size(device_t *dev)
{
    nvme_controller_t *ctrl = dev ? dev->drv_priv : NULL;
    return ctrl ? ctrl->sector_size : 0;
}

#ifdef CONFIG_NVME_SMOKE_TEST
static int nvme_io_smoke_test(device_t *dev, nvme_controller_t *ctrl)
{
    size_t max_sectors = NVME_DMA_BYTES / ctrl->sector_size;
    size_t sectors = max_sectors + 1U;
    if (ctrl->capacity < sectors)
        sectors = (size_t)ctrl->capacity;
    if (!sectors)
        return -ENODEV;

    size_t bytes = sectors * ctrl->sector_size;
    uint8_t *written = kmalloc(bytes);
    uint8_t *read_back = kmalloc(bytes);
    if (!written || !read_back) {
        kfree(read_back);
        kfree(written);
        return -ENOMEM;
    }
    for (size_t i = 0; i < bytes; i++)
        written[i] = (uint8_t)(0x5aU + i * 37U);
    memset(read_back, 0, bytes);

    int ret = nvme_write(dev, 0, written, sectors);
    if (ret == 0)
        ret = nvme_flush(dev);
    if (ret == 0)
        ret = nvme_read(dev, 0, read_back, sectors);
    if (ret == 0 && memcmp(written, read_back, bytes) != 0)
        ret = -EIO;

    kfree(read_back);
    kfree(written);
    if (ret == 0)
        klog_event(KLOG_INFO, NULL, "NVME_IO_SMOKE: PASS sectors=%lu bytes=%lu\n",
                   (unsigned long)sectors, (unsigned long)bytes);
    return ret;
}
#endif

/* Close admission first. A running/queued class call retains the instance;
 * do not wait on its I/O mutex from teardown or free its DMA/IRQ on timeout. */
static int nvme_stop(void *context)
{
    nvme_controller_t *ctrl = context;
    if (!ctrl || ctrl->stopped)
        return 0;
    __atomic_store_n(&ctrl->stopping, 1, __ATOMIC_RELEASE);
    if (!mutex_trylock(&ctrl->io_lock))
        return -EBUSY;
    int ret = 0;
    if (ctrl->hardware_live) {
        writel(0xffffffffU, nvme_reg(ctrl, NVME_REG_INTMS));
        writel(0, nvme_reg(ctrl, NVME_REG_CC));
        ret = nvme_wait_ready(ctrl, 0);
    }
    if (!ret) {
        /* free_irq synchronizes the last wake callback. Keep its context
         * and all queue storage until the controller has acknowledged. */
        if (ctrl->irq_registered) {
            free_irq((uint32_t)ctrl->irq, ctrl);
            ctrl->irq_registered = 0;
        }
        ctrl->stopped = 1;
    }
    mutex_unlock(&ctrl->io_lock);
    return ret;
}

static void nvme_release(nvme_controller_t *ctrl)
{
    if (!ctrl)
        return;
    /* Caller owns a successful nvme_stop; no hardware can use this storage. */
    if (ctrl->bounce)
        dma_free_coherent_aligned(ctrl->bounce, NVME_DMA_BYTES,
                                  ctrl->bounce_dma);
    if (ctrl->identify)
        dma_free_coherent_aligned(ctrl->identify, PAGE_SIZE,
                                  ctrl->identify_dma);
    nvme_queue_free(&ctrl->io);
    nvme_queue_free(&ctrl->admin);
    kfree(ctrl);
}

static int nvme_probe(device_t *dev)
{
    if (pci_class_code(dev) != 0x010802U)
        return -ENODEV;
    int ret = device_probe_use_remove(dev);
    if (ret)
        return ret;
    if (pci_enable_and_assign_bars(dev) < 0)
        return -ENODEV;
    resource_t *bar = pci_get_bar_resource(dev, 0);
    if (!bar || bar->end < bar->start ||
        bar->end - bar->start + 1U < NVME_REG_DBS + 8U)
        return -ENODEV;

    nvme_controller_t *ctrl = kcalloc(1, sizeof(*ctrl));
    if (!ctrl)
        return -ENOMEM;
    ctrl->regs = (uintptr_t)pci_map_bar(dev, 0);
    if (!ctrl->regs) { kfree(ctrl); return -EIO; }
    mutex_init(&ctrl->io_lock);
    dev->drv_priv = ctrl;
    ret = device_add_execution_action(dev, nvme_stop, NULL, ctrl);
    if (ret)
        return ret;
    uint64_t cap = readq(nvme_reg(ctrl, NVME_REG_CAP));
    ctrl->ready_timeout_ms =
        (((uint32_t)(cap >> NVME_CAP_TO_SHIFT) & NVME_CAP_TO_MASK) + 1U) *
        500U;
#ifdef CONFIG_NVME_SMOKE_TEST
    if (nvme_capability_smoke_test() < 0)
        goto fail;
#endif
    if (!nvme_capabilities_supported(cap)) {
        klog_event(KLOG_INFO, "NVME", "%s: unsupported command set or memory page size\n",
                   dev->name);
        return -EOPNOTSUPP;
    }
    ctrl->multiple_command_sets = (cap & NVME_CAP_CSS_CSI) != 0;
    ctrl->stride = 4U << ((cap >> 32) & 0x0fU);
    uint64_t required_bar = NVME_REG_DBS + 3ULL * ctrl->stride + 4U;
    uint64_t bar_size = bar->end - bar->start + 1U;
    if (required_bar > bar_size) {
        return -ENODEV;
    }
    uint32_t max_entries = (uint32_t)(cap & 0xffffU) + 1U;
    uint16_t admin_depth = max_entries < NVME_ADMIN_DEPTH ? (uint16_t)max_entries :
                                                               NVME_ADMIN_DEPTH;
    uint16_t io_depth = max_entries < NVME_IO_DEPTH ? (uint16_t)max_entries :
                                                       NVME_IO_DEPTH;
    if (admin_depth < 2 || io_depth < 2) {
        return -ENODEV;
    }

    ctrl->hardware_live = 1;
    writel(0xffffffffU, nvme_reg(ctrl, NVME_REG_INTMS));
    writel(0, nvme_reg(ctrl, NVME_REG_CC));
    if (nvme_wait_ready(ctrl, 0) < 0 ||
        nvme_queue_alloc(ctrl, &ctrl->admin, 0, admin_depth, dev) < 0)
        goto fail;
    uint32_t aqa = (admin_depth - 1U) | ((uint32_t)(admin_depth - 1U) << 16);
    writel(aqa, nvme_reg(ctrl, NVME_REG_AQA));
    writeq(ctrl->admin.sq_dma, nvme_reg(ctrl, NVME_REG_ASQ));
    writeq(ctrl->admin.cq_dma, nvme_reg(ctrl, NVME_REG_ACQ));
    writel(NVME_CC_EN | (ctrl->multiple_command_sets ? NVME_CC_CSS_CSI : 0) |
               ((PAGE_SIZE_BITS - 12U) << NVME_CC_MPS_SHIFT) |
               (6U << 16) | (4U << 20),
           nvme_reg(ctrl, NVME_REG_CC));
    if (nvme_wait_ready(ctrl, 1) < 0)
        goto fail;
    if (nvme_admin(ctrl, NVME_ADMIN_SET_FEATURE, 0, 0,
                   NVME_FID_NUM_QUEUES, 0, NULL) < 0)
        goto fail;
    if (nvme_queue_alloc(ctrl, &ctrl->io, 1, io_depth, dev) < 0)
        goto fail;
    /* Resolve the INTx line before CREATE_CQ so the queue is created with
     * interrupts enabled only when the platform can actually route one. */
    int irq = pci_intx_irq(dev);
    uint32_t cq_cdw11 = NVME_CQ_CDW11_PC |
                        (irq >= 0 ? NVME_CQ_CDW11_IEN : 0U);
    if (nvme_admin(ctrl, NVME_ADMIN_CREATE_CQ, 0, ctrl->io.cq_dma,
                   ((uint32_t)(io_depth - 1U) << 16) | 1U, cq_cdw11, NULL) < 0 ||
        nvme_admin(ctrl, NVME_ADMIN_CREATE_SQ, 0, ctrl->io.sq_dma,
                   ((uint32_t)(io_depth - 1U) << 16) | 1U,
                   (1U << 16) | 1U, NULL) < 0)
        goto fail;

    ctrl->identify = dma_alloc_coherent_aligned(dev, PAGE_SIZE, PAGE_SIZE,
                                                 &ctrl->identify_dma);
    ctrl->bounce = dma_alloc_coherent_aligned(dev, NVME_DMA_BYTES, PAGE_SIZE,
                                               &ctrl->bounce_dma);

    if (!ctrl->identify || !ctrl->bounce || nvme_identify(ctrl) < 0)
        goto fail;
    if (ctrl->zone_sectors) {
        const struct driver_protocol_descriptor zones = {
            .info = {DRIVER_PROTOCOL_BLOCK_ZONES, 1, sizeof(nvme_zone_ops), 0},
            .ops = &nvme_zone_ops,
        };
        ret = device_add_protocol(dev, &zones);
        if (ret)
            return ret;
    }
#ifdef CONFIG_NVME_SMOKE_TEST
    if (nvme_io_smoke_test(dev, ctrl) < 0)
        goto fail;
#endif
    if (irq >= 0) {
        /* IRQF_ONESHOT: the handler only wakes the submitter, so the core
         * must keep the level line masked until the completion is retired.
         * See NVME_LEVEL_IRQ_MODEL in nvme_irq_handler(). */
        if (request_irq((uint32_t)irq, nvme_irq_handler,
                        IRQF_SHARED | IRQF_ONESHOT, ctrl) == 0) {
            ctrl->irq = irq;
            ctrl->irq_registered = 1;
            /* Unmask IV0 only after the handler is in place. */
            writel(1U, nvme_reg(ctrl, NVME_REG_INTMC));
        } else {
            klog_event(KLOG_INFO, "NVME", "%s: IRQ %d registration failed; using polling\n",
                       dev->name, irq);
        }
    }
    dev->drv_priv = ctrl;
    klog_event(KLOG_INFO, "NVME", "%s ns%u: %lu sectors, sector=%u irq=%d\n",
               dev->name, ctrl->namespace_id, (unsigned long)ctrl->capacity,
               ctrl->sector_size, ctrl->irq_registered ? ctrl->irq : -1);
    return 0;

fail:
    /* Core runs the same fallible stop/remove for a partially armed device. */
    return -EIO;
}

static int nvme_remove(device_t *dev)
{
    nvme_controller_t *ctrl = dev ? dev->drv_priv : NULL;
    if (!ctrl)
        return 0;
    int ret = nvme_stop(ctrl);
    if (ret)
        return ret;
    dev->drv_priv = NULL;
    nvme_release(ctrl);
    return 0;
}

static const block_dev_ops_t nvme_ops = {
    .read = nvme_read,
    .write = nvme_write,
    .flush = nvme_flush,
    .capacity = nvme_capacity,
    .sector_size = nvme_sector_size,
};

static const device_id_t nvme_ids[] = {
    { .vendor = VENDOR_ANY, .device = DEVICE_ANY,
      .subvendor = VENDOR_ANY, .subdevice = DEVICE_ANY },
    { 0 },
};

static int nvme_match(device_t *dev)
{
    return pci_class_code(dev) == 0x010802U;
}

static driver_t nvme_driver = {
    .name = "nvme",
    .id_table = nvme_ids,
    .bus = &pci_bus,
    .match = nvme_match,
    .probe = nvme_probe,
    .remove = nvme_remove,
    .class_ops = &nvme_ops,
    .class_type = DEV_CLASS_BLOCK,
};


DRIVER_REGISTER(nvme_driver);
