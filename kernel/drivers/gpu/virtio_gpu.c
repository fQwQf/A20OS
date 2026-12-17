#include "drivers/gpu/virtio_gpu.h"
#include "drivers/gpu/gpu_core.h"
#include "drivers/bus/virtio_transport.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/queue.h"
#include "drivers/core/fence.h"
#include "mm/mm.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/errno.h"
#include "core/sync.h"
#include "core/timer.h"
#include "proc/proc.h"

#include "mm/mm.h"
#include "mm/vmo.h"
#include "drivers/block/virtio_blk.h"
#include "sys/usercopy.h"

#define VIRTIO_GPU_QUEUE_SIZE VIRTIO_QUEUE_SIZE
#define VIRTIO_GPU_COMMAND_BYTES 128U

typedef struct {
    struct driver_dma_buffer *allocation; /* owns this entire DMA-visible instance */
    device_t           *dma_owner;
    struct driver_queue *commands;
    virtio_transport_t vt;
    virtq_desc_t       desc[VIRTIO_GPU_QUEUE_SIZE] ALIGNED(64);
    virtq_avail_t      avail ALIGNED(64);
    virtq_used_t       used ALIGNED(64);
    
    mutex_t            command_lock ALIGNED(64);
    /* Parked controlq issuers woken by the completion IRQ; internally
     * locked so the IRQ top-half may collect without command_lock. */
    wait_queue_t       waiters;
    int                irq_registered;
    int                slot;
    
    uint32_t           width;
    uint32_t           height;
    uint32_t           bpp;
    uintptr_t          fb_phys;
    size_t             fb_size;
    struct vmo         *fb_memory;
    
    uint16_t           desc_idx;
    uint16_t           last_used;
    int                closing; /* atomic: quiesce closes before class drain */
    int                command_active; /* atomic: also rejects same-owner recursive remove */
    int                command_failed; /* command_lock: never reuse timed-out DMA */
    int                transport_live; /* validated transport, including failed probe */
    int                reset_confirmed;
    int                valid;
    int                virgl;   /* VIRTIO_GPU_F_VIRGL negotiated */
    int                context_init; /* VIRTIO_GPU_F_CONTEXT_INIT negotiated */
    int                resource_blob; /* VIRTIO_GPU_F_RESOURCE_BLOB negotiated */
    int                has_edid;   /* VIRTIO_GPU_F_EDID negotiated */
    int                edid_valid;
    uint8_t            edid[128];
    uint64_t           host_visible_paddr; /* PCI SHM id=1 physical base */
    uint64_t           host_visible_size;  /* PCI SHM id=1 length */
    /* Device-owned staging.  Lifecycle and ioctl callers often provide stack
     * objects, which must never be exposed directly to DMA: after a timeout
     * the device may still access them after the caller returns. */
    uint8_t            command_req[VIRTIO_GPU_COMMAND_BYTES] ALIGNED(64);
    uint8_t            command_resp[VIRTIO_GPU_COMMAND_BYTES] ALIGNED(64);
    /* Large 3D command staging: SUBMIT_3D and capset blobs exceed the
     * fixed 128-byte command slot.  Guarded by command_lock; only one
     * in-flight large command at a time. */
    uint64_t           next_fence; /* command_lock protects the sequence */
    uint8_t           *big_req;
    size_t             big_req_cap;
    uint8_t           *big_resp;
    size_t             big_resp_cap;
    /* Dynamic staging owns a device DMA allocation, not a kmalloc object:
     * va_to_pa() only works for identity-DMA mappings and would hand the
     * device a kernel virtual address on an IOMMU domain. */
    struct driver_dma_buffer *big_req_mem;
    struct driver_dma_buffer *big_resp_mem;
    uint64_t           big_req_dma;
    uint64_t           big_resp_dma;
    /* SUBMIT_3D command header staging (DMA-safe, instance-owned).
     *
     * This must be exactly struct virtio_gpu_cmd_submit and nothing more.  The
     * host copies the command with iov_to_buf(sg, n, sizeof(struct
     * virtio_gpu_cmd_submit), buf, size), so it skips a hardcoded 32 bytes of
     * this descriptor and reads the stream from whatever follows.  Appending a
     * mem_entry here -- as this once did -- does not just add a field: it makes
     * the descriptor longer than the offset the host skips, so the host reads
     * the padding as the first dwords of the command and submits a stream
     * truncated by the same amount.  Nothing reports it: SUBMIT_3D answers OK
     * because the transport worked, and the renderer rejects the garbage in
     * silence. */
    struct virtio_gpu_cmd_submit submit_hdr ALIGNED(64);
    struct virtio_gpu_ctrl_hdr submit_resp ALIGNED(64);
} virtio_gpu_inst_t;

/* Each binding owns its queue, staging and synchronization. The native DMA
 * allocation also pins device metadata; only confirmed remove may release it.
 * No static slot or secondary device registry participates in this lifetime. */
struct virtio_gpu_queue_command { uint16_t head, used_before; };
static void virtio_gpu_queue_issue(void *, struct driver_request *);
static int virtio_gpu_queue_stop(void *);
static const struct driver_queue_ops virtio_gpu_queue_ops = {
    .size = sizeof(struct driver_queue_ops),
    .issue = virtio_gpu_queue_issue, .stop = virtio_gpu_queue_stop,
};
/* Address of a field inside the single instance allocation.  The instance is
 * one driver_dma_buffer, so its device address is the allocation's base plus
 * the field offset; deriving it this way stays correct for every DMA-provider
 * domain instead of assuming the direct-map identity. */
static uint64_t virtio_gpu_inst_dma(const virtio_gpu_inst_t *inst,
                                    const void *ptr) {
    uintptr_t base = (uintptr_t)inst;
    uintptr_t address = (uintptr_t)ptr;
    return driver_dma_buffer_address(inst->allocation) + (address - base);
}

/* Replace one dynamic staging buffer.  @response selects big_resp, otherwise
 * big_req.  Size is a request, not the rounded allocation size. */
static int virtio_gpu_grow_big(virtio_gpu_inst_t *inst, int response,
                               size_t size) {
    struct driver_dma_buffer *fresh;
    int rc = driver_dma_buffer_create(inst->dma_owner, size, 64, &fresh);
    if (rc)
        return rc;
    struct driver_dma_buffer **slot =
        response ? &inst->big_resp_mem : &inst->big_req_mem;
    uint8_t **data = response ? &inst->big_resp : &inst->big_req;
    size_t *cap = response ? &inst->big_resp_cap : &inst->big_req_cap;
    uint64_t *dma = response ? &inst->big_resp_dma : &inst->big_req_dma;
    if (*slot)
        driver_dma_buffer_put(*slot);
    *slot = fresh;
    *data = driver_dma_buffer_data(fresh);
    *cap = size;
    *dma = driver_dma_buffer_address(fresh);
    return 0;
}

static int virtio_gpu_claim(device_t *dev) {
    if (!dev) return -EINVAL;
    if (dev->drv_priv) return -EBUSY;
    struct driver_dma_buffer *allocation;
    int result = driver_dma_buffer_create(dev, sizeof(virtio_gpu_inst_t),
                                          __alignof__(virtio_gpu_inst_t), &allocation);
    if (result) return result;
    virtio_gpu_inst_t *inst = driver_dma_buffer_data(allocation);
    inst->allocation = allocation;
    inst->dma_owner = dev;
    mutex_init(&inst->command_lock);
    wait_queue_init(&inst->waiters);
    dev->drv_priv = inst;
    const struct driver_queue_limits limits = {
        .depth = 1, .max_active = 1,
        .max_command = sizeof(struct virtio_gpu_queue_command),
        .max_bytes = sizeof(*inst) + sizeof(struct virtio_gpu_queue_command),
    };
    return driver_queue_create(dev, &limits, &virtio_gpu_queue_ops, inst, &inst->commands);
}

static int virtio_gpu_command_begin(virtio_gpu_inst_t *inst) {
    mutex_lock(&inst->command_lock);
    int result = __atomic_load_n(&inst->closing, __ATOMIC_ACQUIRE) ? -ENODEV :
                 inst->command_failed ? -EIO : 0;
    if (result) mutex_unlock(&inst->command_lock);
    else __atomic_store_n(&inst->command_active, 1, __ATOMIC_RELEASE);
    return result;
}

/* The synchronous queue owns exactly one published chain. A larger index
 * jump is not proof that our chain returned, even if a stale ring id matches. */
static bool virtio_gpu_command_completed(virtio_gpu_inst_t *inst,
                                          uint16_t before, uint16_t head) {
    return (uint16_t)(inst->used.idx - before) == 1 &&
           inst->used.ring[before % VIRTIO_GPU_QUEUE_SIZE].id == head;
}

static void virtio_gpu_command_end(virtio_gpu_inst_t *inst) {
    __atomic_store_n(&inst->command_active, 0, __ATOMIC_RELEASE);
    mutex_unlock(&inst->command_lock);
}

/* The host copies a SUBMIT_3D payload from a fixed offset into the request
 * scatter-gather list, so the header descriptor has to be exactly the spec
 * structure and no larger.  Assert it rather than trust the comment: growing
 * this type is a one-line change that would otherwise ship a silently truncated
 * command stream to every guest, with the host still answering OK. */
_Static_assert(sizeof(struct virtio_gpu_cmd_submit) == 32,
               "host skips sizeof(virtio_gpu_cmd_submit) bytes before the command");
_Static_assert(sizeof(((virtio_gpu_inst_t *)0)->submit_hdr) == 32,
               "submit_hdr must be the bare cmd_submit; a trailing field shifts the payload");
_Static_assert(sizeof(struct virtio_gpu_ctrl_hdr) == 24,
               "virtio_gpu_ctrl_hdr wire size must be 24 bytes");
_Static_assert(sizeof(struct virtio_gpu_resource_create_blob) == 56,
               "virtio_gpu_resource_create_blob wire size must be 56 bytes");


static void virtio_gpu_mmio_write32(virtio_transport_t *t, uint32_t off, uint32_t val) {
    writel(val, (volatile void *)((uintptr_t)t->priv + off));
}

static uint32_t virtio_gpu_mmio_read32(virtio_transport_t *t, uint32_t off) {
    return readl((const volatile void *)((uintptr_t)t->priv + off));
}

/* VIRTIO_GPU_IRQ_MODEL:
 * - The top-half acknowledges the device interrupt and wakes the parked
 *   controlq issuer; it never touches queue state — the issuer owns
 *   last_used and the single in-flight command chain.
 * - A spurious or shared-line invocation degrades to one no-op wake. */
static int virtio_gpu_irq_handler(int irq, void *priv) {
    (void)irq;
    virtio_gpu_inst_t *inst = (virtio_gpu_inst_t *)priv;
    if (!inst)
        return 0;
    uint32_t isr = inst->vt.read32(&inst->vt, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (!inst->vt.legacy && isr)
        inst->vt.write32(&inst->vt, VIRTIO_MMIO_INTERRUPT_ACK, isr);
    proc_wake_q_t wake_q;
    proc_wake_q_init(&wake_q);
    (void)wait_queue_collect_all(&inst->waiters, 0, PROC_WAKE_EVENT,
                                 &wake_q, NULL);
    (void)proc_wake_q_flush(&wake_q);
    return 0;
}

static void virtio_gpu_queue_issue(void *context, struct driver_request *request)
{
    virtio_gpu_inst_t *inst = context;
    const struct virtio_gpu_queue_command *command = driver_request_command(request, NULL);
    uint16_t slot = inst->avail.idx % VIRTIO_GPU_QUEUE_SIZE;
    inst->avail.ring[slot] = command->head;
    wmb(); inst->avail.idx++; wmb();
    arch_dma_sync_for_device(&inst->avail, sizeof(inst->avail));
    inst->vt.write32(&inst->vt, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    mb();
}

/* command_lock serializes the existing wire queue and its staging. All four
 * command formats use one native admission/completion/retirement path. Boot
 * polling and runtime IRQ-assisted waits drive the SAME queue. The native
 * request owns the instance allocation, and a timed-out request stays pending
 * until a confirmed transport stop; caller timeout never signals its fence. */
static int virtio_gpu_execute(virtio_gpu_inst_t *inst, uint16_t head)
{
    arch_dma_sync_for_cpu(&inst->used, sizeof(inst->used));
    uint16_t used_before = ((volatile virtq_used_t *)&inst->used)->idx;
    struct virtio_gpu_queue_command command = {head, used_before};
    struct driver_request_memory memory = {.type = DRIVER_REQUEST_DMA_BUFFER,
        .owner.buffer = inst->allocation, .length = sizeof(*inst)};
    struct driver_request_description description = {.command = &command,
        .command_size = sizeof(command), .memory = &memory, .memory_count = 1};
    struct driver_request *request;
    int result = driver_request_create(inst->commands, &description, &request);
    if (result) return result;
    result = driver_request_submit(request);
    if (result) { driver_request_put(request); return result; }
    (void)driver_queue_run(inst->commands, 4);
    int completed = 0;
    volatile virtq_used_t *used = &inst->used;
    uint64_t start = clock_get_ticks();
    uint64_t frequency = clock_ticks_per_sec();
    uint64_t deadline = (start && frequency) ? start + frequency : 0;
    uint32_t spins = 100000000U;
    /* The device writes used->idx behind our back, so every observation of it
     * must be preceded by an invalidate-for-CPU: on a coherent port that helper
     * is a no-op, on aarch64 it is a dsb sy and a dc ivac per line, and a load
     * that hits the line cached by the previous observation would never see the
     * completion.  That per-observation sync cannot be hoisted out.
     *
     * What can go is the 65536-iteration chunk that paid for it before the
     * first sleep -- 131072 dsb sy on aarch64, twice per page flip and twice
     * more per 30Hz flush.  Once a completion IRQ is registered the wait queue
     * is the cheap way to observe the index, so park on the first iteration and
     * let the handler schedule each re-check.  Without an IRQ there is nothing
     * to park on and the chunked poll stands. */
    uint32_t park_mask = (inst->irq_registered && proc_current()) ? 0U : 0xffffU;
    while (spins--) {
        if (__atomic_load_n(&inst->closing, __ATOMIC_ACQUIRE)) break;
        arch_dma_sync_for_cpu((void *)used, sizeof(*used));
        if (used->idx != used_before) {
            completed = 1;
            break;
        }
        if (deadline && clock_get_ticks() >= deadline)
            break;
        arch_cpu_relax();
        /* Boot-time probe has no current task and must remain a bounded poll.
         * Runtime flushes yield periodically so the host backend and kernel
         * progress paths are not starved by a full-vCPU busy loop; with a
         * registered IRQ the flush instead parks until the completion
         * interrupt (bounded chunks guard against a missed wake). */
        if ((spins & park_mask) == 0 && proc_current()) {
            if (inst->irq_registered && deadline) {
                uint64_t now = clock_get_ticks();
                if (now < deadline) {
                    uint64_t chunk = now + MS_TO_TICKS(20);
                    if (chunk > deadline)
                        chunk = deadline;
                    proc_wait_token_t token =
                        proc_park_prepare(PROC_WAIT_UNINTERRUPTIBLE, chunk);
                    wait_queue_entry_t entry = {0};
                    wait_queue_link(&inst->waiters, &entry, token, 0);
                    arch_dma_sync_for_cpu((void *)used, sizeof(*used));
                    if (used->idx != used_before) {
                        wait_queue_unlink(&inst->waiters, &entry);
                        (void)proc_park_cancel(token);
                        proc_park_finish(token);
                        completed = 1;
                        break;
                    }
                    (void)proc_park_commit(token);
                    wait_queue_unlink(&inst->waiters, &entry);
                    proc_park_finish(token);
                }
            } else {
                proc_yield();
            }
        }
    }

    if (!completed || !virtio_gpu_command_completed(inst, used_before, head)) {
        inst->command_failed = 1;
        /* A wrong completion does not prove ownership of our chain returned. */
        result = completed ? -EIO : -ETIMEDOUT;
    } else {
        (void)driver_request_complete(request, 0);
        (void)driver_queue_run(inst->commands, 4);
        result = driver_fence_status(driver_request_fence(request));
        result = result > 0 ? 0 : result ? result : -EIO;
        uint32_t isr = inst->vt.read32(&inst->vt, VIRTIO_MMIO_INTERRUPT_STATUS);
        if (!inst->vt.legacy && isr)
            inst->vt.write32(&inst->vt, VIRTIO_MMIO_INTERRUPT_ACK, isr);
        inst->last_used = used->idx;
        inst->desc_idx = 0;
    }
    driver_request_put(request);
    return result;
}

static int virtio_gpu_send_cmd(virtio_gpu_inst_t *inst, void *req, size_t req_len, void *resp, size_t resp_len) {
    if (!inst || !req || !resp || req_len > sizeof(inst->command_req) ||
        resp_len > sizeof(inst->command_resp))
        return -EINVAL;

    int admission = virtio_gpu_command_begin(inst);
    if (admission) return admission;
    memcpy(inst->command_req, req, req_len);
    memset(inst->command_resp, 0, resp_len);

    uint16_t head = inst->desc_idx % VIRTIO_GPU_QUEUE_SIZE;
    uint16_t slot = head;
    uint16_t resp_slot = (slot + 1) % VIRTIO_GPU_QUEUE_SIZE;

    // Descriptor for request (device-read)
    inst->desc[slot].addr  = virtio_gpu_inst_dma(inst, inst->command_req);
    inst->desc[slot].len   = (uint32_t)req_len;
    inst->desc[slot].flags = VIRTQ_DESC_F_NEXT;
    inst->desc[slot].next  = resp_slot;

    inst->desc[resp_slot].addr  = virtio_gpu_inst_dma(inst, inst->command_resp);
    inst->desc[resp_slot].len   = (uint32_t)resp_len;
    inst->desc[resp_slot].flags = VIRTQ_DESC_F_WRITE;
    inst->desc[resp_slot].next  = 0;
    
    arch_dma_sync_for_device(&inst->desc[slot], sizeof(virtq_desc_t));
    arch_dma_sync_for_device(&inst->desc[resp_slot], sizeof(virtq_desc_t));
    arch_dma_sync_for_device(inst->command_req, req_len);
    arch_dma_sync_for_device(inst->command_resp, resp_len);
    
    int result = virtio_gpu_execute(inst, slot);
    if (!result) {
        arch_dma_sync_for_cpu(inst->command_resp, resp_len);
        memcpy(resp, inst->command_resp, resp_len);
    }
    virtio_gpu_command_end(inst);
    return result;
}

/*
 * Large-command variant of virtio_gpu_send_cmd for 3D paths whose payloads
 * (GET_CAPSET, SUBMIT_3D) exceed the fixed 128-byte command slot.  Uses the
 * driver-owned big_req/big_resp buffers (grown on demand, guarded by
 * command_lock) so DMA never references caller stack objects.
 */
static int virtio_gpu_send_cmd_big(virtio_gpu_inst_t *inst, const void *req,
                                   size_t req_len, void *resp, size_t resp_len)
{
    if (!inst || !req || !resp || req_len == 0)
        return -EINVAL;

    int admission = virtio_gpu_command_begin(inst);
    if (admission) return admission;
    if (req_len > inst->big_req_cap) {
        int rc = virtio_gpu_grow_big(inst, 0, req_len);
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }
    if (resp_len > inst->big_resp_cap) {
        int rc = virtio_gpu_grow_big(inst, 1, resp_len);
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }
    memcpy(inst->big_req, req, req_len);
    memset(inst->big_resp, 0, resp_len);

    uint16_t slot = 0;
    uint16_t resp_slot = 1;
    inst->desc[slot].addr  = inst->big_req_dma;
    inst->desc[slot].len   = (uint32_t)req_len;
    inst->desc[slot].flags = VIRTQ_DESC_F_NEXT;
    inst->desc[slot].next  = resp_slot;
    inst->desc[resp_slot].addr  = inst->big_resp_dma;
    inst->desc[resp_slot].len   = (uint32_t)resp_len;
    inst->desc[resp_slot].flags = VIRTQ_DESC_F_WRITE;
    inst->desc[resp_slot].next  = 0;
    arch_dma_sync_for_device(inst->desc, sizeof(virtq_desc_t) * 2);
    arch_dma_sync_for_device(inst->big_req, req_len);
    arch_dma_sync_for_device(inst->big_resp, resp_len);

    int result = virtio_gpu_execute(inst, slot);
    if (!result) {
        arch_dma_sync_for_cpu(inst->big_resp, resp_len);
        memcpy(resp, inst->big_resp, resp_len);
    }
    virtio_gpu_command_end(inst);
    return result;
}

/* ---- virtio-gpu 3D helpers ------------------------------------------ */

/* Query capset info by index (VIRTIO_GPU_CMD_GET_CAPSET_INFO).  Returns the
 * capset id / version / size, or -1 if unavailable. */
static int virtio_gpu_get_capset_info(virtio_gpu_inst_t *inst, uint32_t index,
                                      uint32_t *id, uint32_t *max_version,
                                      uint32_t *max_size)
{
    struct virtio_gpu_get_capset_info req ALIGNED(64);
    struct virtio_gpu_resp_capset_info resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET_INFO;
    req.capset_index = index;
    if (virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp)) < 0 ||
        resp.hdr.type != VIRTIO_GPU_RESP_OK_CAPSET_INFO)
        return -1;
    *id = resp.capset_id;
    *max_version = resp.capset_max_version;
    *max_size = resp.capset_max_size;
    return 0;
}

/* Fetch the raw capset blob (VIRTIO_GPU_CMD_GET_CAPSET) into buf.  Backs
 * DRM_IOCTL_VIRTGPU_GET_CAPS, which is how the capset reaches userspace.
 *
 * hdr.ctx_id must name a live context: the host answers
 * VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER (0x1205) when it is 0, which is what
 * a zeroed request struct would otherwise send.
 *
 * *out_len is the number of bytes actually written, which may be below bufsz
 * because the host, not the caller, decides how big a capset is.  It cannot
 * be left implicit: callers copy the blob straight to userspace, and the
 * previous fixed 4 KiB staging buffer reported success after filling only its
 * own 4 KiB, so a 1 MiB caller buffer was copied out with a megabyte of
 * untouched heap behind the capset. */
static int virtio_gpu_get_capset(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                 uint32_t capset_id, uint32_t version,
                                 void *buf, size_t bufsz, size_t *out_len)
{
    if (!buf || bufsz == 0)
        return -EINVAL;

    /* GET_CAPSET_INFO is indexed while GET_CAPSET is not, so the id has to be
     * looked up in the info table before it can be sent -- both to learn how big
     * the blob is (a constant here is what truncated every capset over 4 KiB)
     * and to reject an id the host does not advertise, which otherwise comes
     * back as 0x1205 and reads like a renderer that cannot make a context. */
    uint32_t info_ver = 0, info_size = 0;
    int info_rc = -1;
    for (uint32_t idx = 0; idx < 16; idx++) {
        uint32_t id = 0, ver = 0, sz = 0;
        if (virtio_gpu_get_capset_info(inst, idx, &id, &ver, &sz) < 0)
            break;
        if (id == capset_id) {
            info_ver = ver;
            info_size = sz;
            info_rc = 0;
            break;
        }
    }
    if (info_rc < 0)
        return -ENOENT;

    /* The host fills the version actually asked for, and rejects one it does
     * not have.  A client that says 0 means "whatever you have". */
    if (version == 0 || version > info_ver)
        version = info_ver;

    size_t want = bufsz;
    if (info_size > 0 && info_size < want)
        want = info_size;
    if (want > VIRTIO_GPU_MAX_CAPSET_BYTES)
        want = VIRTIO_GPU_MAX_CAPSET_BYTES;

    struct virtio_gpu_get_capset req ALIGNED(64);
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET;
    req.hdr.ctx_id = ctx_id;
    req.capset_id = capset_id;
    req.capset_version = version;

    size_t rsz = sizeof(struct virtio_gpu_ctrl_hdr) + want;
    uint8_t *resp = kmalloc(rsz);
    if (!resp)
        return -ENOMEM;

    int rc = virtio_gpu_send_cmd_big(inst, &req, sizeof(req), resp, rsz);
    if (rc < 0) {
        klog_event(KLOG_INFO, "GPU", "get_capset: send_cmd_big failed rc=%d\n", rc);
        kfree(resp);
        return rc;
    }
    struct virtio_gpu_ctrl_hdr *hdr = (struct virtio_gpu_ctrl_hdr *)resp;
    if (hdr->type != VIRTIO_GPU_RESP_OK_CAPSET) {
        klog_event(KLOG_INFO, "GPU", "get_capset: resp=0x%x want=0x%x | sent ctx=%u capset_id=%u"
                   " ver=%u | host id=%u max_ver=%u size=%u\n",
                   hdr->type, VIRTIO_GPU_RESP_OK_CAPSET, ctx_id, capset_id, version,
                   capset_id, info_ver, info_size);
        kfree(resp);
        return -1;
    }
    memcpy(buf, resp + sizeof(struct virtio_gpu_ctrl_hdr), want);
    kfree(resp);
    if (out_len)
        *out_len = want;
    return 0;
}

static int gpu_get_info(struct device *dev, uint32_t *width, uint32_t *height, uint32_t *bpp) {
    virtio_gpu_inst_t *inst = dev->drv_priv;
    *width = inst->width;
    *height = inst->height;
    *bpp = inst->bpp;
    return 0;
}

static int gpu_get_fb(struct device *dev, uintptr_t *fb_paddr, size_t *fb_size) {
    virtio_gpu_inst_t *inst = dev->drv_priv;
    *fb_paddr = inst->fb_phys;
    *fb_size = inst->fb_size;
    return 0;
}

/* Capture one owning immutable RAM extent while a class call protects this
 * instance. This driver has no live scanout-replacement operation. */
static int gpu_get_scanout(struct device *dev, struct gpu_scanout *out) {
    *out = (struct gpu_scanout){0};
    virtio_gpu_inst_t *inst = dev->drv_priv;
    if (!inst || !inst->valid || !inst->fb_memory) return -ENODEV;
    vmo_ref(inst->fb_memory);
    *out = (struct gpu_scanout){inst->fb_memory, 0, inst->fb_size};
    return 0;
}

static int gpu_get_edid(struct device *dev, uint8_t *buf, size_t cap) {
    virtio_gpu_inst_t *inst = dev->drv_priv;
    if (!inst || !inst->valid || !inst->edid_valid)
        return -ENODEV;
    if (cap < sizeof(inst->edid))
        return -EINVAL;
    memcpy(buf, inst->edid, sizeof(inst->edid));
    return (int)sizeof(inst->edid);
}

/* Fetch the scanout-0 EDID block from the device (VIRTIO_GPU_F_EDID).  The
 * response exceeds the fixed 128-byte command slot, so it goes through the
 * large-command path.  Caches the 128-byte base block on success. */
static void virtio_gpu_fetch_edid(virtio_gpu_inst_t *inst) {
    if (!inst->has_edid)
        return;
    struct virtio_gpu_resp_edid *resp = kmalloc(sizeof(*resp));
    if (!resp)
        return;
    struct virtio_gpu_get_edid req;
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_GET_EDID;
    req.scanout = 0;
    memset(resp, 0, sizeof(*resp));
    if (virtio_gpu_send_cmd_big(inst, &req, sizeof(req), resp, sizeof(*resp)) == 0 &&
        resp->hdr.type == VIRTIO_GPU_RESP_OK_EDID && resp->size >= 128) {
        memcpy(inst->edid, resp->edid, sizeof(inst->edid));
        inst->edid_valid = 1;
    }
    kfree(resp);
}

static int gpu_flush(struct device *dev, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    virtio_gpu_inst_t *inst = dev->drv_priv;
    
    if (w == 0 || h == 0) {
        x = 0; y = 0;
        w = inst->width; h = inst->height;
    }

    if (x >= inst->width || y >= inst->height)
        return -1;
    if (w > inst->width - x)
        w = inst->width - x;
    if (h > inst->height - y)
        h = inst->height - y;

    size_t offset = ((size_t)y * inst->width + x) * (inst->bpp / 8);
    size_t bytes = ((size_t)(h - 1) * inst->width + w) * (inst->bpp / 8);
    void *fb_virt = (void *)(PAGE_OFFSET + inst->fb_phys);
    arch_dma_sync_for_device((uint8_t *)fb_virt + offset, bytes);
    
    struct virtio_gpu_transfer_to_host_2d t2h ALIGNED(64);
    memset(&t2h, 0, sizeof(t2h));
    t2h.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    t2h.r.x = x;
    t2h.r.y = y;
    t2h.r.width = w;
    t2h.r.height = h;
    t2h.offset = offset;
    t2h.resource_id = 1;
    
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&resp, 0, sizeof(resp));
    
    if (virtio_gpu_send_cmd(inst, &t2h, sizeof(t2h), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        return -1;
    
    struct virtio_gpu_set_scanout scanout;
    memset(&scanout, 0, sizeof(scanout));
    scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    scanout.resource_id = 1;
    scanout.r.width = inst->width;
    scanout.r.height = inst->height;
    memset(&resp, 0, sizeof(resp));
    if (virtio_gpu_send_cmd(inst, &scanout, sizeof(scanout), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;

    struct virtio_gpu_resource_flush flush ALIGNED(64);
    memset(&flush, 0, sizeof(flush));
    flush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    flush.r.x = x;
    flush.r.y = y;
    flush.r.width = w;
    flush.r.height = h;
    flush.resource_id = 1;
    
    memset(&resp, 0, sizeof(resp));
    if (virtio_gpu_send_cmd(inst, &flush, sizeof(flush), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        return -1;
    
    return 0;
}

static int virtio_gpu_ctx_create(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                 uint32_t context_init,
                                 const char *name, size_t nlen);
static int virtio_gpu_ctx_destroy(virtio_gpu_inst_t *inst, uint32_t ctx_id);
static int virtio_gpu_resource_create_3d(virtio_gpu_inst_t *inst,
                                         uint32_t ctx_id,
                                         uint32_t resource_id,
                                         uint32_t target, uint32_t format,
                                         uint32_t bind, uint32_t width,
                                         uint32_t height, uint32_t depth,
                                         uint32_t array_size,
                                         uint32_t last_level,
                                         uint32_t nr_samples, uint32_t flags);
static int virtio_gpu_submit_3d(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                const void *cmdbuf, size_t len);
static int virtio_gpu_resource_unref(virtio_gpu_inst_t *inst, uint32_t resource_id);
static int virtio_gpu_ctx_attach_resource(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                          uint32_t resource_id);

/* Translate a completed VirtIO-GPU control response header into an errno that
 * distinguishes confirmed success (0), confirmed host absence (-ENOENT),
 * definitive host command rejection (-EINVAL/-ENOMEM/-EPROTO), and transport
 * or malformed-response uncertainty (-EIO). */
static int virtio_gpu_resp_errno(uint32_t resp_type)
{
    switch (resp_type) {
    case VIRTIO_GPU_RESP_OK_NODATA:
        return 0;
    case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
    case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
        return -ENOENT;
    case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:
        return -ENOMEM;
    case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:
    case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:
        return -EINVAL;
    case VIRTIO_GPU_RESP_ERR_UNSPEC:
        return -EPROTO;
    default:
        return -EIO;
    }
}

/* Backing entries are published by RESOURCE_ATTACH_BACKING, not appended to
 * transfer commands. Both directions have the same fixed wire payload. */
static int virtio_gpu_transfer_3d(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                 uint32_t resource_id,
                                 const struct virtio_gpu_box *box,
                                 uint32_t level, uint32_t stride,
                                 uint32_t layer_stride, uint64_t offset,
                                 int to_host)
{
    if (!inst->virgl)
        return -ENXIO;
    if (!box)
        return -EINVAL;
    struct virtio_gpu_transfer_to_host_3d req;
    memset(&req, 0, sizeof(req));
    req.hdr.type = to_host ? VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D :
                            VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D;
    req.hdr.ctx_id = ctx_id;
    req.box = *box;
    req.offset = offset;
    req.resource_id = resource_id;
    req.level = level;
    req.stride = stride;
    req.layer_stride = layer_stride;
    struct virtio_gpu_ctrl_hdr resp;
    memset(&resp, 0, sizeof(resp));
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    return virtio_gpu_resp_errno(resp.type);
}

static int gpu_scanout_resource(struct device *dev, uint32_t resource_id,
                                uint32_t x, uint32_t y, uint32_t width,
                                uint32_t height)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    struct virtio_gpu_set_scanout req;
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    req.resource_id = resource_id;
    req.r.x = x;
    req.r.y = y;
    req.r.width = width;
    req.r.height = height;
    struct virtio_gpu_ctrl_hdr resp;
    memset(&resp, 0, sizeof(resp));
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    if (resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;
    struct virtio_gpu_resource_flush flush;
    memset(&flush, 0, sizeof(flush));
    flush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    flush.resource_id = resource_id;
    flush.r = req.r;
    memset(&resp, 0, sizeof(resp));
    rc = virtio_gpu_send_cmd(inst, &flush, sizeof(flush), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    return resp.type == VIRTIO_GPU_RESP_OK_NODATA ? 0 : -EIO;
}

/* ---- virtio-gpu 3D command wrappers (virgl passthrough) ---------------- */

/* VIRTIO_GPU_CMD_CTX_CREATE: create a virgl rendering context. */
static int virtio_gpu_ctx_create(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                 uint32_t context_init,
                                 const char *name, size_t nlen)
{
    if (!inst->virgl)
        return -ENXIO;
    struct virtio_gpu_ctx_create req ALIGNED(64);
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
    req.hdr.ctx_id = ctx_id;
    req.nlen = (uint32_t)nlen;
    req.context_init = inst->context_init ? context_init : 0;
    if (name && nlen) {
        size_t c = nlen < sizeof(req.debug_name) ? nlen : sizeof(req.debug_name);
        memcpy(req.debug_name, name, c);
    }
    memset(&resp, 0, sizeof(resp));
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    return virtio_gpu_resp_errno(resp.type);
}

/* VIRTIO_GPU_CMD_CTX_DESTROY */
static int virtio_gpu_ctx_destroy(virtio_gpu_inst_t *inst, uint32_t ctx_id)
{
    struct virtio_gpu_ctx_destroy req ALIGNED(64);
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_CTX_DESTROY;
    req.hdr.ctx_id = ctx_id;
    memset(&resp, 0, sizeof(resp));
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    return virtio_gpu_resp_errno(resp.type);
}

/* VIRTIO_GPU_CMD_RESOURCE_CREATE_3D */
static int virtio_gpu_resource_create_3d(virtio_gpu_inst_t *inst,
                                         uint32_t ctx_id,
                                         uint32_t resource_id,
                                         uint32_t target, uint32_t format,
                                         uint32_t bind, uint32_t width,
                                         uint32_t height, uint32_t depth,
                                         uint32_t array_size,
                                         uint32_t last_level,
                                         uint32_t nr_samples, uint32_t flags)
{
    if (!inst->virgl)
        return -ENXIO;
    struct virtio_gpu_resource_create_3d req ALIGNED(64);
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D;
    req.hdr.ctx_id = ctx_id;
    req.resource_id = resource_id;
    req.target = target;
    req.format = format;
    req.bind = bind;
    req.width = width;
    req.height = height;
    req.depth = depth;
    req.array_size = array_size;
    req.last_level = last_level;
    req.nr_samples = nr_samples;
    req.flags = flags;
    memset(&resp, 0, sizeof(resp));
    if (virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;
    return 0;
}

/* VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE: make a resource reachable from a context.
 *
 * RESOURCE_CREATE_3D only allocates the host-side object.  virglrenderer looks a
 * resource up by walking the context's own list, so until this command is sent
 * every command naming that resource fails as an illegal resource -- and the
 * failure is silent from the guest's side, because the host still answers
 * SUBMIT_3D with OK. */
static int virtio_gpu_ctx_attach_resource(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                          uint32_t resource_id)
{
    if (!inst->virgl)
        return -ENXIO;
    struct virtio_gpu_ctx_resource req ALIGNED(64);
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE;
    req.hdr.ctx_id = ctx_id;
    req.resource_id = resource_id;
    req.padding = 0;
    memset(&resp, 0, sizeof(resp));
    int dbg_rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (dbg_rc < 0 || resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        return -EIO;
    return 0;
}

/* VIRTIO_GPU_CMD_SUBMIT_3D: forward a virgl command stream blob. */
static int virtio_gpu_submit_3d(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                const void *cmdbuf, size_t len)
{
    if (!inst->virgl)
        return -ENXIO;
    if (len > VIRTIO_GPU_3D_MAX_CMD_BYTES)
        return -EINVAL;

    /* The command blob must be DMA-visible; stage it in the driver buffer
     * and attach it as backing.  A single mem_entry references the staging
     * buffer. */
    int admission = virtio_gpu_command_begin(inst);
    if (admission) return admission;
    if (len > inst->big_req_cap) {
        int rc = virtio_gpu_grow_big(inst, 0, len);
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }
    memcpy(inst->big_req, cmdbuf, len);
    arch_dma_sync_for_device(inst->big_req, len);

    memset(&inst->submit_hdr, 0, sizeof(inst->submit_hdr));
    inst->submit_hdr.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
    inst->submit_hdr.hdr.ctx_id = ctx_id;
    /* Queue consumption only confirms decoding. Request a host GPU fence so
     * synchronous completion and exported sync_files mean rendering finished. */
    inst->submit_hdr.hdr.flags = 1; /* VIRTIO_GPU_FLAG_FENCE */
    inst->submit_hdr.hdr.fence_id = ++inst->next_fence;
    inst->submit_hdr.size = (uint32_t)len;
    arch_dma_sync_for_device(&inst->submit_hdr, sizeof(inst->submit_hdr));
    memset(&inst->submit_resp, 0, sizeof(inst->submit_resp));

    /* Three-descriptor chain: header (read), command blob (read), response
     * (write).  The host skips sizeof(struct virtio_gpu_cmd_submit) bytes into
     * this chain before reading the command, so the header descriptor must be
     * exactly that structure -- see the submit_hdr declaration. */
    uint16_t s0 = 0, s1 = 1, s2 = 2;
    inst->desc[s0].addr  = virtio_gpu_inst_dma(inst, &inst->submit_hdr);
    inst->desc[s0].len   = sizeof(inst->submit_hdr);
    inst->desc[s0].flags = VIRTQ_DESC_F_NEXT;
    inst->desc[s0].next  = s1;
    inst->desc[s1].addr  = inst->big_req_dma;
    inst->desc[s1].len   = (uint32_t)len;
    inst->desc[s1].flags = VIRTQ_DESC_F_NEXT;
    inst->desc[s1].next  = s2;
    inst->desc[s2].addr  = virtio_gpu_inst_dma(inst, &inst->submit_resp);
    inst->desc[s2].len   = sizeof(inst->submit_resp);
    inst->desc[s2].flags = VIRTQ_DESC_F_WRITE;
    inst->desc[s2].next  = 0;
    arch_dma_sync_for_device(&inst->desc[0], sizeof(virtq_desc_t));
    arch_dma_sync_for_device(&inst->desc[1], sizeof(virtq_desc_t));
    arch_dma_sync_for_device(&inst->desc[2], sizeof(virtq_desc_t));

    int result = virtio_gpu_execute(inst, s0);
    if (!result) {
        arch_dma_sync_for_cpu(&inst->submit_resp, sizeof(inst->submit_resp));
        if (inst->submit_resp.type != VIRTIO_GPU_RESP_OK_NODATA) result = -EIO;
    }
    virtio_gpu_command_end(inst);
    return result;
}

/* VIRTIO_GPU_CMD_RESOURCE_UNREF */
static int virtio_gpu_resource_unref(virtio_gpu_inst_t *inst, uint32_t resource_id)
{
    struct {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t resource_id;
        uint32_t padding;
    } req ALIGNED(64);
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
    req.resource_id = resource_id;
    memset(&resp, 0, sizeof(resp));
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    return virtio_gpu_resp_errno(resp.type);
}

/* VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: hand the host the physical pages
 * backing a resource.  Without this a 3D resource has no memory on the host
 * side, so a submitted command stream would operate on nothing.  The command
 * is variable-length (one mem_entry per page), hence the big send path. */
static int virtio_gpu_resource_attach_backing(virtio_gpu_inst_t *inst,
                                              uint32_t resource_id,
                                              const struct virtio_gpu_mem_entry *entries,
                                              uint32_t nr_entries)
{
    if (!inst->virgl)
        return -ENXIO;
    if (!entries || nr_entries == 0)
        return -EINVAL;

    size_t body = sizeof(struct virtio_gpu_resource_attach_backing) +
                  (size_t)nr_entries * sizeof(struct virtio_gpu_mem_entry);

    /* command_lock has to cover every access to the shared big_req staging
     * buffer, not only the descriptor/avail work below.  big_req is a single
     * buffer for the whole instance and virtio_gpu_send_cmd_big() and
     * virtio_gpu_submit_3d() grow, free and refill it under this same lock;
     * ATTACH_BACKING arrives once per DRM_IOCTL_VIRTGPU_EXECBUFFER buffer, so
     * two clients reach this point concurrently.  Growing and filling the body
     * before the lock let a second caller kfree() the buffer underneath the
     * first caller's memcpy, and let two mem_entry tables land in one request
     * body that a single descriptor then advertises to the device. */
    int admission = virtio_gpu_command_begin(inst);
    if (admission) return admission;
    if (body > inst->big_req_cap) {
        int rc = virtio_gpu_grow_big(inst, 0, body);
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }

    /* Body filled after the resize so the s0 descriptor below never advertises
     * the pointer kfree() just dropped. */
    struct virtio_gpu_resource_attach_backing *hdr =
        (struct virtio_gpu_resource_attach_backing *)inst->big_req;
    memset(hdr, 0, sizeof(*hdr));
    hdr->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    hdr->resource_id = resource_id;
    hdr->nr_entries = nr_entries;
    memcpy(inst->big_req + sizeof(*hdr), entries,
           (size_t)nr_entries * sizeof(*entries));
    arch_dma_sync_for_device(inst->big_req, body);

    if (inst->big_resp_cap < sizeof(struct virtio_gpu_ctrl_hdr)) {
        int rc = virtio_gpu_grow_big(inst, 1, sizeof(struct virtio_gpu_ctrl_hdr));
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }
    struct virtio_gpu_ctrl_hdr *resp =
        (struct virtio_gpu_ctrl_hdr *)inst->big_resp;
    memset(resp, 0, sizeof(*resp));

    uint16_t s0 = 0, s1 = 1;
    inst->desc[s0].addr  = inst->big_req_dma;
    inst->desc[s0].len   = (uint32_t)body;
    inst->desc[s0].flags = VIRTQ_DESC_F_NEXT;
    inst->desc[s0].next  = s1;
    inst->desc[s1].addr  = inst->big_resp_dma;
    inst->desc[s1].len   = (uint32_t)sizeof(*resp);
    inst->desc[s1].flags = VIRTQ_DESC_F_WRITE;
    inst->desc[s1].next  = 0;
    arch_dma_sync_for_device(inst->desc, sizeof(virtq_desc_t) * 2);
    arch_dma_sync_for_device(resp, sizeof(*resp));

    int result = virtio_gpu_execute(inst, s0);
    if (!result) {
        arch_dma_sync_for_cpu(resp, sizeof(*resp));
        if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) result = -EIO;
    }
    virtio_gpu_command_end(inst);
    return result;
}

/* Ring-indexed SUBMIT_3D for VirtIO-GPU contexts (Venus / multi-ring). */
static int virtio_gpu_submit_3d_ring(virtio_gpu_inst_t *inst, uint32_t ctx_id,
                                     uint32_t ring_idx, int use_ring_idx,
                                     const void *cmdbuf, size_t len)
{
    if (!inst->virgl)
        return -ENXIO;
    if (len > VIRTIO_GPU_3D_MAX_CMD_BYTES || (len > 0 && !cmdbuf))
        return -EINVAL;
    if (use_ring_idx && ring_idx > 255U)
        return -EINVAL;

    int admission = virtio_gpu_command_begin(inst);
    if (admission) return admission;
    if (len > inst->big_req_cap) {
        int rc = virtio_gpu_grow_big(inst, 0, len);
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }
    if (len > 0) {
        memcpy(inst->big_req, cmdbuf, len);
        arch_dma_sync_for_device(inst->big_req, len);
    }

    memset(&inst->submit_hdr, 0, sizeof(inst->submit_hdr));
    inst->submit_hdr.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
    inst->submit_hdr.hdr.ctx_id = ctx_id;
    inst->submit_hdr.hdr.flags = VIRTIO_GPU_FLAG_FENCE;
    if (use_ring_idx) {
        inst->submit_hdr.hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
        inst->submit_hdr.hdr.ring_idx = (uint8_t)ring_idx;
    }
    inst->submit_hdr.hdr.fence_id = ++inst->next_fence;
    inst->submit_hdr.size = (uint32_t)len;
    arch_dma_sync_for_device(&inst->submit_hdr, sizeof(inst->submit_hdr));
    memset(&inst->submit_resp, 0, sizeof(inst->submit_resp));

    uint16_t s0 = 0, s1 = 1, s2 = 2;
    inst->desc[s0].addr  = virtio_gpu_inst_dma(inst, &inst->submit_hdr);
    inst->desc[s0].len   = sizeof(inst->submit_hdr);
    inst->desc[s0].flags = VIRTQ_DESC_F_NEXT;
    if (len > 0) {
        inst->desc[s0].next  = s1;
        inst->desc[s1].addr  = inst->big_req_dma;
        inst->desc[s1].len   = (uint32_t)len;
        inst->desc[s1].flags = VIRTQ_DESC_F_NEXT;
        inst->desc[s1].next  = s2;
        inst->desc[s2].addr  = virtio_gpu_inst_dma(inst, &inst->submit_resp);
        inst->desc[s2].len   = sizeof(inst->submit_resp);
        inst->desc[s2].flags = VIRTQ_DESC_F_WRITE;
        inst->desc[s2].next  = 0;
        arch_dma_sync_for_device(&inst->desc[0], sizeof(virtq_desc_t) * 3);
    } else {
        inst->desc[s0].next  = s1;
        inst->desc[s1].addr  = virtio_gpu_inst_dma(inst, &inst->submit_resp);
        inst->desc[s1].len   = sizeof(inst->submit_resp);
        inst->desc[s1].flags = VIRTQ_DESC_F_WRITE;
        inst->desc[s1].next  = 0;
        arch_dma_sync_for_device(&inst->desc[0], sizeof(virtq_desc_t) * 2);
    }

    int result = virtio_gpu_execute(inst, s0);
    if (!result) {
        arch_dma_sync_for_cpu(&inst->submit_resp, sizeof(inst->submit_resp));
        if (inst->submit_resp.type != VIRTIO_GPU_RESP_OK_NODATA) result = -EIO;
    }
    virtio_gpu_command_end(inst);
    return result;
}

/* VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB: create guest, host3d, or combined blob. */
static int virtio_gpu_resource_create_blob(virtio_gpu_inst_t *inst,
                                           uint32_t ctx_id,
                                           uint32_t resource_id,
                                           uint32_t blob_mem,
                                           uint32_t blob_flags,
                                           uint64_t blob_id,
                                           uint64_t size,
                                           const struct virtio_gpu_mem_entry *entries,
                                           uint32_t nr_entries)
{
    if (!inst->resource_blob)
        return -EOPNOTSUPP;
    if (nr_entries > 0 && !entries)
        return -EINVAL;
    if (nr_entries > 65536U)
        return -EINVAL;

    size_t body = sizeof(struct virtio_gpu_resource_create_blob) +
                  (size_t)nr_entries * sizeof(struct virtio_gpu_mem_entry);

    int admission = virtio_gpu_command_begin(inst);
    if (admission) return admission;
    if (body > inst->big_req_cap) {
        int rc = virtio_gpu_grow_big(inst, 0, body);
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }
    if (inst->big_resp_cap < sizeof(struct virtio_gpu_ctrl_hdr)) {
        int rc = virtio_gpu_grow_big(inst, 1, sizeof(struct virtio_gpu_ctrl_hdr));
        if (rc) { virtio_gpu_command_end(inst); return rc; }
    }

    struct virtio_gpu_resource_create_blob *req =
        (struct virtio_gpu_resource_create_blob *)inst->big_req;
    memset(req, 0, sizeof(*req));
    req->hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB;
    req->hdr.ctx_id = ctx_id;
    req->resource_id = resource_id;
    req->blob_mem = blob_mem;
    req->blob_flags = blob_flags;
    req->nr_entries = nr_entries;
    req->blob_id = blob_id;
    req->size = size;
    if (nr_entries > 0) {
        memcpy(inst->big_req + sizeof(*req), entries,
               (size_t)nr_entries * sizeof(*entries));
    }
    arch_dma_sync_for_device(inst->big_req, body);

    struct virtio_gpu_ctrl_hdr *resp =
        (struct virtio_gpu_ctrl_hdr *)inst->big_resp;
    memset(resp, 0, sizeof(*resp));

    uint16_t s0 = 0, s1 = 1;
    inst->desc[s0].addr  = inst->big_req_dma;
    inst->desc[s0].len   = (uint32_t)body;
    inst->desc[s0].flags = VIRTQ_DESC_F_NEXT;
    inst->desc[s0].next  = s1;
    inst->desc[s1].addr  = inst->big_resp_dma;
    inst->desc[s1].len   = (uint32_t)sizeof(*resp);
    inst->desc[s1].flags = VIRTQ_DESC_F_WRITE;
    inst->desc[s1].next  = 0;
    arch_dma_sync_for_device(inst->desc, sizeof(virtq_desc_t) * 2);
    arch_dma_sync_for_device(resp, sizeof(*resp));

    int result = virtio_gpu_execute(inst, s0);
    if (!result) {
        arch_dma_sync_for_cpu(resp, sizeof(*resp));
        if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) {
            klog_event(KLOG_WARN, "GPU",
                       "create_blob failed resp=0x%x res=%u ctx=%u mem=%u flags=0x%x blob_id=%lu size=%lu\n",
                       resp->type, resource_id, ctx_id, blob_mem, blob_flags,
                       (unsigned long)blob_id, (unsigned long)size);
            result = -EIO;
        }
    }
    virtio_gpu_command_end(inst);
    return result;
}

static int virtio_gpu_resource_map_blob(virtio_gpu_inst_t *inst,
                                        uint32_t resource_id,
                                        uint64_t offset,
                                        uint32_t *out_map_info)
{
    if (!inst->resource_blob || !inst->host_visible_size)
        return -EOPNOTSUPP;
    struct virtio_gpu_resource_map_blob req ALIGNED(64);
    struct virtio_gpu_resp_map_info resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB;
    req.resource_id = resource_id;
    req.offset = offset;
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    if (resp.hdr.type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
        klog_event(KLOG_WARN, "GPU",
                   "map_blob failed resp=0x%x res=%u off=0x%lx\n",
                   resp.hdr.type, resource_id, (unsigned long)offset);
        return -EIO;
    }
    if (out_map_info)
        *out_map_info = resp.map_info & VIRTIO_GPU_MAP_CACHE_MASK;
    return 0;
}

static int virtio_gpu_resource_unmap_blob(virtio_gpu_inst_t *inst,
                                          uint32_t resource_id)
{
    if (!inst->resource_blob)
        return -EOPNOTSUPP;
    struct virtio_gpu_resource_unmap_blob req ALIGNED(64);
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB;
    req.resource_id = resource_id;
    int rc = virtio_gpu_send_cmd(inst, &req, sizeof(req), &resp, sizeof(resp));
    if (rc < 0)
        return rc;
    return virtio_gpu_resp_errno(resp.type);
}
static int gpu_capset_info(struct device *dev, uint32_t index,
                           uint32_t *id, uint32_t *max_version, uint32_t *max_size)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_get_capset_info(inst, index, id, max_version, max_size);
}

static int gpu_get_capabilities(device_t *dev, struct gpu_capabilities *out) {
    if (!out) return -EINVAL;
    *out = (struct gpu_capabilities){0};
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst || !inst->valid || __atomic_load_n(&inst->closing, __ATOMIC_ACQUIRE))
        return -ENODEV;
    out->flags = GPU_CAP_SCANOUT | GPU_CAP_RAM_SCANOUT;
    if (inst->virgl) out->flags |= GPU_CAP_RENDER;
    return 0;
}

static int gpu_get_features(struct device *dev, uint32_t *out_3d,
                            uint32_t *out_context_init)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    if (out_3d)
        *out_3d = inst->virgl ? 1u : 0u;
    if (out_context_init)
        *out_context_init = inst->context_init ? 1u : 0u;
    return 0;
}

static int gpu_get_capset(struct device *dev, uint32_t ctx_id, uint32_t index,
                          uint32_t version, void *buf, size_t len,
                          size_t *out_len)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_get_capset(inst, ctx_id, index, version, buf, len, out_len);
}

static int gpu_resource_attach_backing(struct device *dev, uint32_t resource_id,
                                       const struct virtio_gpu_mem_entry *entries,
                                       uint32_t nr_entries)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_resource_attach_backing(inst, resource_id, entries, nr_entries);
}

static int gpu_ctx_create(struct device *dev, uint32_t ctx_id, uint32_t context_init,
                          const char *name, size_t nlen)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_ctx_create(inst, ctx_id, context_init, name, nlen);
}

static int gpu_ctx_destroy(struct device *dev, uint32_t ctx_id)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_ctx_destroy(inst, ctx_id);
}

static int gpu_res_create_3d(struct device *dev, uint32_t ctx_id,
                             uint32_t resource_id, uint32_t target, uint32_t format,
                             uint32_t bind, uint32_t width, uint32_t height,
                             uint32_t depth, uint32_t array_size,
                             uint32_t last_level, uint32_t nr_samples, uint32_t flags)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_resource_create_3d(inst, ctx_id, resource_id, target, format,
                                         bind, width, height, depth, array_size,
                                         last_level, nr_samples, flags);
}

static int gpu_res_unref(struct device *dev, uint32_t resource_id)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_resource_unref(inst, resource_id);
}

static int gpu_submit_3d(struct device *dev, uint32_t ctx_id,
                         const void *cmdbuf, size_t len)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_submit_3d(inst, ctx_id, cmdbuf, len);
}

static int gpu_ctx_attach_resource(struct device *dev, uint32_t ctx_id,
                                   uint32_t resource_id)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_ctx_attach_resource(inst, ctx_id, resource_id);
}

static int gpu_transfer_3d(struct device *dev, uint32_t ctx_id,
                            uint32_t resource_id, const struct virtio_gpu_box *box,
                            uint32_t level, uint32_t stride, uint32_t layer_stride,
                            uint64_t offset, int to_host)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_transfer_3d(inst, ctx_id, resource_id, box, level,
                                  stride, layer_stride, offset, to_host);
}

static int gpu_get_blob_features(struct device *dev, uint32_t *out_blob,
                                 uint64_t *out_host_visible_paddr,
                                 uint64_t *out_host_visible_size)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    if (out_blob)
        *out_blob = inst->resource_blob ? 1u : 0u;
    if (out_host_visible_paddr)
        *out_host_visible_paddr = inst->host_visible_paddr;
    if (out_host_visible_size)
        *out_host_visible_size = inst->host_visible_size;
    return 0;
}

static int gpu_res_create_blob(struct device *dev, uint32_t ctx_id,
                               uint32_t resource_id, uint32_t blob_mem,
                               uint32_t blob_flags, uint64_t blob_id,
                               uint64_t size,
                               const struct virtio_gpu_mem_entry *entries,
                               uint32_t nr_entries)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_resource_create_blob(inst, ctx_id, resource_id, blob_mem,
                                           blob_flags, blob_id, size, entries,
                                           nr_entries);
}

static int gpu_res_map_blob(struct device *dev, uint32_t resource_id,
                            uint64_t offset, uint32_t *out_map_info)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_resource_map_blob(inst, resource_id, offset, out_map_info);
}

static int gpu_res_unmap_blob(struct device *dev, uint32_t resource_id)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_resource_unmap_blob(inst, resource_id);
}

static int gpu_submit_3d_ring(struct device *dev, uint32_t ctx_id,
                              uint32_t ring_idx, int use_ring_idx,
                              const void *cmdbuf, size_t len)
{
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst)
        return -ENODEV;
    return virtio_gpu_submit_3d_ring(inst, ctx_id, ring_idx, use_ring_idx,
                                     cmdbuf, len);
}

static const gpu_dev_ops_t gpu_ops = {
    .get_capabilities = gpu_get_capabilities,
    .get_info = gpu_get_info,
    .get_fb   = gpu_get_fb,
    .get_scanout = gpu_get_scanout,
    .flush    = gpu_flush,
    .get_edid = gpu_get_edid,
    .get_capset = gpu_get_capset,
    .capset_info = gpu_capset_info,
    .get_features = gpu_get_features,
    .resource_attach_backing = gpu_resource_attach_backing,
    .ctx_create = gpu_ctx_create,
    .ctx_destroy = gpu_ctx_destroy,
    .resource_create_3d = gpu_res_create_3d,
    .resource_unref = gpu_res_unref,
    .ctx_attach_resource = gpu_ctx_attach_resource,
    .transfer_3d = gpu_transfer_3d,
    .scanout_resource = gpu_scanout_resource,
    .submit_3d = gpu_submit_3d,
    .get_blob_features = gpu_get_blob_features,
    .resource_create_blob = gpu_res_create_blob,
    .resource_map_blob = gpu_res_map_blob,
    .resource_unmap_blob = gpu_res_unmap_blob,
    .submit_3d_ring = gpu_submit_3d_ring,
};

static void virtio_gpu_release_buffers(virtio_gpu_inst_t *inst);

static int virtio_gpu_init_transport(device_t *dev, const virtio_transport_t *transport) {
    virtio_gpu_inst_t *inst = dev->drv_priv;
    inst->vt = *transport;
    
    virtio_transport_t *vt = &inst->vt;

    uint32_t magic = vt->read32(vt, VIRTIO_MMIO_MAGIC);
    uint32_t version = vt->read32(vt, VIRTIO_MMIO_VERSION);
    uint32_t device_id = vt->read32(vt, VIRTIO_MMIO_DEVICE_ID);
    if (magic != 0x74726976U || version != 2U || device_id != 16U)
        return -1;
    
    inst->transport_live = 1;
    int reset = virtio_transport_reset(vt, 100);
    if (reset) return reset; /* Core remove retains this same instance on failure. */
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    vt->write32(vt, VIRTIO_MMIO_STATUS, status);
    mb();
    
    vt->write32(vt, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint32_t features_lo = vt->read32(vt, VIRTIO_MMIO_DEVICE_FEATURES);
    vt->write32(vt, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    /* Advertise the 2D display features plus virgl (3D) if the host offers
     * it; the virtio-gpu-gl device enables VIRTIO_GPU_F_VIRGL. */
    uint32_t driver_lo = 0;
    if (features_lo & (1U << VIRTIO_GPU_F_VIRGL))
        driver_lo |= (1U << VIRTIO_GPU_F_VIRGL);
    if (features_lo & (1U << VIRTIO_GPU_F_EDID))
        driver_lo |= (1U << VIRTIO_GPU_F_EDID);
    /* CONTEXT_INIT has to be *negotiated*, not merely observed.  The host only
     * honours the context_init field of CTX_CREATE when the bit is in the
     * driver's feature set, so reading it from the device's bits and leaving it
     * out of ours made GETPARAM report CONTEXT_INIT=1 while every context was
     * created the legacy way. */
    if (features_lo & (1U << VIRTIO_GPU_F_RESOURCE_BLOB))
        driver_lo |= (1U << VIRTIO_GPU_F_RESOURCE_BLOB);
    if (features_lo & (1U << VIRTIO_GPU_F_CONTEXT_INIT))
        driver_lo |= (1U << VIRTIO_GPU_F_CONTEXT_INIT);
    vt->write32(vt, VIRTIO_MMIO_DRIVER_FEATURES, driver_lo);
    inst->virgl = (driver_lo & (1U << VIRTIO_GPU_F_VIRGL)) != 0;
    inst->context_init = (driver_lo & (1U << VIRTIO_GPU_F_CONTEXT_INIT)) != 0;
    inst->resource_blob = (driver_lo & (1U << VIRTIO_GPU_F_RESOURCE_BLOB)) != 0;
    inst->has_edid = (driver_lo & (1U << VIRTIO_GPU_F_EDID)) != 0;
    inst->host_visible_paddr = 0;
    inst->host_visible_size = 0;
    for (unsigned i = 0; i < VIRTIO_TRANSPORT_MAX_SHM; i++) {
        if (vt->shm[i].valid && vt->shm[i].id == VIRTIO_GPU_SHM_ID_HOST_VISIBLE) {
            inst->host_visible_paddr = vt->shm[i].paddr;
            inst->host_visible_size = vt->shm[i].length;
            break;
        }
    }
    
    vt->write32(vt, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    uint32_t features_hi = vt->read32(vt, VIRTIO_MMIO_DEVICE_FEATURES);
    if (!(features_hi & VIRTIO_F_VERSION_1_BIT))
        goto fail;
    uint32_t driver_hi = features_hi & VIRTIO_F_VERSION_1_BIT;
    vt->write32(vt, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    vt->write32(vt, VIRTIO_MMIO_DRIVER_FEATURES, driver_hi);
    mb();
    
    status |= VIRTIO_STATUS_FEATURES_OK;
    vt->write32(vt, VIRTIO_MMIO_STATUS, status);
    mb();
    if (!(vt->read32(vt, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK))
        goto fail;
    
    // Setup controlq (queue 0)
    vt->write32(vt, VIRTIO_MMIO_QUEUE_SEL, 0);
    uint32_t qmax = vt->read32(vt, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (qmax < VIRTIO_GPU_QUEUE_SIZE)
        goto fail;
    if (vt->read32(vt, VIRTIO_MMIO_QUEUE_READY) != 0)
        goto fail;
    vt->write32(vt, VIRTIO_MMIO_QUEUE_NUM, VIRTIO_GPU_QUEUE_SIZE);

    memset(inst->desc, 0, sizeof(inst->desc));
    memset(&inst->avail, 0, sizeof(inst->avail));
    memset(&inst->used, 0, sizeof(inst->used));
    arch_dma_sync_for_device(inst->desc, sizeof(inst->desc));
    arch_dma_sync_for_device(&inst->avail, sizeof(inst->avail));
    arch_dma_sync_for_device(&inst->used, sizeof(inst->used));
    
    uint64_t desc_pa  = virtio_gpu_inst_dma(inst, inst->desc);
    uint64_t avail_pa = virtio_gpu_inst_dma(inst, &inst->avail);
    uint64_t used_pa  = virtio_gpu_inst_dma(inst, &inst->used);
    vt->write32(vt, VIRTIO_MMIO_QUEUE_DESC_LOW,   (uint32_t)(desc_pa));
    vt->write32(vt, VIRTIO_MMIO_QUEUE_DESC_HIGH,  (uint32_t)(desc_pa >> 32));
    vt->write32(vt, VIRTIO_MMIO_QUEUE_DRIVER_LOW, (uint32_t)(avail_pa));
    vt->write32(vt, VIRTIO_MMIO_QUEUE_DRIVER_HIGH,(uint32_t)(avail_pa >> 32));
    vt->write32(vt, VIRTIO_MMIO_QUEUE_DEVICE_LOW, (uint32_t)(used_pa));
    vt->write32(vt, VIRTIO_MMIO_QUEUE_DEVICE_HIGH,(uint32_t)(used_pa >> 32));
    mb();
    vt->write32(vt, VIRTIO_MMIO_QUEUE_READY, 1);
    mb();
    
    status |= VIRTIO_STATUS_DRIVER_OK;
    vt->write32(vt, VIRTIO_MMIO_STATUS, status);
    mb();

    if (vt->irq >= 0) {
        unsigned long irq_flags = vt->shared_irq ? IRQF_SHARED : 0;
        if (request_irq((uint32_t)vt->irq, virtio_gpu_irq_handler,
                        irq_flags, inst) == 0) {
            inst->irq_registered = 1;
        } else {
            /* Never park on an interrupt that will not arrive; the bounded
             * poll/yield path remains the completion model. */
            klog_event(KLOG_INFO, "GPU", "IRQ %d registration failed; using polling\n",
                       vt->irq);
            vt->irq = -1;
        }
    }

    /* Ask the host for scanout 0's real geometry.  VIRTIO_GPU_CMD_GET_DISPLAY_INFO
     * was defined here from the start but never sent, so the mode the guest
     * advertises to the compositor was a hardcoded 1024x768 that had nothing to
     * do with the window QEMU was actually showing.  A host that reports zero
     * (headless, or a window smaller than the fallback) leaves the fallback in
     * place rather than producing a zero-sized mode. */
    inst->width = 1024;
    inst->height = 768;
    inst->bpp = 32;
    {
        struct virtio_gpu_resp_display_info *resp =
            kmalloc(sizeof(*resp));
        if (resp) {
            struct virtio_gpu_get_display_info req;
            memset(&req, 0, sizeof(req));
            req.hdr.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;
            req.scanout = 0;
            memset(resp, 0, sizeof(*resp));
            if (virtio_gpu_send_cmd(inst, &req, sizeof(req),
                                    resp, sizeof(*resp)) == 0 &&
                resp->hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO &&
                resp->width > 0 && resp->height > 0) {
                inst->width = resp->width;
                inst->height = resp->height;
            }
            kfree(resp);
        }
    }
    size_t pixel_bytes = inst->bpp / 8;
    if (!pixel_bytes || !inst->width || !inst->height ||
        inst->width > SIZE_MAX / inst->height / pixel_bytes) goto fail;
    inst->fb_size = (size_t)inst->width * inst->height * pixel_bytes;
    if (vmo_create_contiguous(inst->fb_size, &inst->fb_memory)) goto fail;
    uint64_t fb_physical;
    size_t fb_extent;
    if (vmo_contiguous_info(inst->fb_memory, &fb_physical, &fb_extent) ||
        fb_physical > (uintptr_t)-1) goto fail;
    inst->fb_phys = (uintptr_t)fb_physical;
    arch_dma_sync_for_device((void *)(PAGE_OFFSET + inst->fb_phys), inst->fb_size);

    struct virtio_gpu_resource_create_2d create ALIGNED(64);
    memset(&create, 0, sizeof(create));
    create.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    create.resource_id = 1;
    create.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    create.width = inst->width;
    create.height = inst->height;
    
    struct virtio_gpu_ctrl_hdr resp ALIGNED(64);
    memset(&resp, 0, sizeof(resp));
    if (virtio_gpu_send_cmd(inst, &create, sizeof(create), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        goto fail;
    
    struct {
        struct virtio_gpu_resource_attach_backing req;
        struct virtio_gpu_mem_entry entry;
    } attach ALIGNED(64);
    memset(&attach, 0, sizeof(attach));
    attach.req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    attach.req.resource_id = 1;
    attach.req.nr_entries = 1;
    attach.entry.addr = inst->fb_phys;
    attach.entry.length = inst->fb_size;
    
    memset(&resp, 0, sizeof(resp));
    if (virtio_gpu_send_cmd(inst, &attach, sizeof(attach), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        goto fail;
    
    struct virtio_gpu_set_scanout scanout ALIGNED(64);
    memset(&scanout, 0, sizeof(scanout));
    scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    scanout.r.x = 0;
    scanout.r.y = 0;
    scanout.r.width = inst->width;
    scanout.r.height = inst->height;
    scanout.scanout_id = 0;
    scanout.resource_id = 1;
    
    memset(&resp, 0, sizeof(resp));
    if (virtio_gpu_send_cmd(inst, &scanout, sizeof(scanout), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA)
        goto fail;

    virtio_gpu_fetch_edid(inst);

    // Initial FLUSH to transfer data and trigger QEMU window resize
    if (gpu_flush(dev, 0, 0, inst->width, inst->height) < 0) goto fail;

    inst->valid = 1;
    if (inst->host_visible_size > 0) {
        if (gpu_device_physical_mapping_init(dev) < 0)
            goto fail;
    }
    if (gpu_device_register(dev) < 0)
        goto fail;
    if (inst->virgl) {
        uint32_t cid = 0, cver = 0, csize = 0;
        int any_capset = 0;
        for (uint32_t idx = 0; idx < 16; idx++) {
            if (virtio_gpu_get_capset_info(inst, idx, &cid, &cver, &csize) < 0)
                break;
            if (cid == 0 && csize == 0)
                break;
            any_capset = 1;
            klog_event(KLOG_INFO, "GPU",
                       "virtio-gpu 3D: capset[%u] id=%u ver=%u size=%u ctx_init=%d blob=%d hostmem=%lu MB\n",
                       idx, cid, cver, csize, inst->context_init, inst->resource_blob,
                       (unsigned long)(inst->host_visible_size >> 20));
        }
        if (!any_capset) {
            klog_event(KLOG_INFO, "GPU", "virtio-gpu 3D negotiated but capset query failed\n");
        }
    } else {
        klog_event(KLOG_INFO, "GPU", "virtio-gpu 2D only (no VIRGL feature)\n");
    }
    klog_event(KLOG_INFO, "GPU", "virtio-gpu ready: %dx%d (FB: %lu MB at 0x%lx)\n",
               inst->width, inst->height, inst->fb_size/1024/1024, inst->fb_phys);
    return 0;

fail:
    vt->write32(vt, VIRTIO_MMIO_STATUS,
                vt->read32(vt, VIRTIO_MMIO_STATUS) | VIRTIO_STATUS_FAILED);
    /* FAILED is not a DMA-stop acknowledgement. The opted-in native remove
     * pipeline resets and confirms stop before releasing any partial owner. */
    return -EIO;
}

static int virtio_gpu_probe(device_t *dev) {
    int result = device_probe_use_remove(dev);
    if (result) return result;
    result = virtio_gpu_claim(dev);
    if (result) return result;
    if (dev->bus == &pci_bus) {
        virtio_transport_t vt;
        result = pci_virtio_transport_init(dev, 16, &vt);
        if (result) return result;
        return virtio_gpu_init_transport(dev, &vt);
    }

    resource_t *mmio_res = device_get_resource(dev, RES_MMIO, 0);
    if (!mmio_res)
        return -1;

    virtio_transport_t vt = {
        .read32 = virtio_gpu_mmio_read32,
        .write32 = virtio_gpu_mmio_write32,
        .priv = device_map_mmio(dev, 0),
        .legacy = 0,
        .irq = -1,
    };
    if (!vt.priv) return -ENODEV;
    resource_t *mmio_irq = device_get_resource(dev, RES_IRQ, 0);
    if (mmio_irq)
        vt.irq = (int)mmio_irq->start;
    /* Probe VirtIO-MMIO v2 shared memory regions (VirtIO 1.2 §4.2.2,
     * registers 0xac..0xbc). Unimplemented regions return len == ~0ULL. */
    if (vt.read32(&vt, VIRTIO_MMIO_MAGIC) == 0x74726976U &&
        vt.read32(&vt, VIRTIO_MMIO_VERSION) >= 2U) {
        unsigned shm_count = 0;
        for (uint32_t id = 0;
             id < VIRTIO_TRANSPORT_MAX_SHM && shm_count < VIRTIO_TRANSPORT_MAX_SHM;
             id++) {
            vt.write32(&vt, 0xacU, id);
            uint64_t len = (uint64_t)vt.read32(&vt, 0xb0U) |
                           ((uint64_t)vt.read32(&vt, 0xb4U) << 32);
            uint64_t base = (uint64_t)vt.read32(&vt, 0xb8U) |
                            ((uint64_t)vt.read32(&vt, 0xbcU) << 32);
            if (len != 0ULL && len != ~0ULL && base != ~0ULL) {
                vt.shm[shm_count].paddr = base;
                vt.shm[shm_count].length = len;
                vt.shm[shm_count].id = (uint8_t)id;
                vt.shm[shm_count].valid = 1;
                shm_count++;
            }
        }
    }
    return virtio_gpu_init_transport(dev, &vt);
}

/* Drop instance-owned storage after the caller's transport/IRQ teardown.
 * Scanout VMOs can outlive this instance through user mappings or snapshots;
 * their final release runs MM code, without a callback into this module.
 * Keeping RAM alive does not prove DMA stop or protect command-queue buffers.
 * DRM independently owns its publication and external GEM backing. */
static void virtio_gpu_release_buffers(virtio_gpu_inst_t *inst)
{
    if (inst->big_req_mem) {
        driver_dma_buffer_put(inst->big_req_mem);
        inst->big_req_mem = NULL;
    }
    inst->big_req = NULL;
    inst->big_req_cap = 0;
    inst->big_req_dma = 0;
    if (inst->big_resp_mem) {
        driver_dma_buffer_put(inst->big_resp_mem);
        inst->big_resp_mem = NULL;
    }
    inst->big_resp = NULL;
    inst->big_resp_cap = 0;
    inst->big_resp_dma = 0;
    inst->virgl = 0;
    inst->context_init = 0;
    inst->resource_blob = 0;
    inst->host_visible_paddr = 0;
    inst->host_visible_size = 0;
    inst->width = 0;
    inst->height = 0;
    inst->bpp = 0;
    inst->fb_phys = 0;
    inst->fb_size = 0;
    inst->valid = 0;
    struct vmo *memory = inst->fb_memory;
    inst->fb_memory = NULL;
    vmo_release(memory);
    inst->irq_registered = 0;
    inst->last_used = 0;
}

static void virtio_gpu_quiesce(device_t *dev) {
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (inst) __atomic_store_n(&inst->closing, 1, __ATOMIC_RELEASE);
}

static int virtio_gpu_queue_stop(void *context)
{
    virtio_gpu_inst_t *inst = context;
    __atomic_store_n(&inst->closing, 1, __ATOMIC_RELEASE);
    /* Never block before active-call drain. The issuer observes closing and
     * leaves; EBUSY keeps the whole binding for explicit teardown retry. */
    if (__atomic_load_n(&inst->command_active, __ATOMIC_ACQUIRE) ||
        !mutex_trylock(&inst->command_lock)) return -EBUSY;
    int result = 0;
    if (inst->transport_live && !inst->reset_confirmed) {
        result = virtio_transport_reset(&inst->vt, 100);
        if (!result) inst->reset_confirmed = 1;
    }
    if (!result && inst->irq_registered) {
        free_irq((uint32_t)inst->vt.irq, inst);
        inst->irq_registered = 0;
    }
    mutex_unlock(&inst->command_lock);
    return result;
}

static int virtio_gpu_remove(device_t *dev) {
    virtio_gpu_inst_t *inst = dev ? dev->drv_priv : NULL;
    if (!inst) return 0;
    int result = inst->commands ? driver_queue_stop(inst->commands) : virtio_gpu_queue_stop(inst);
    if (result) return result;
    if (!mutex_trylock(&inst->command_lock)) return -EBUSY;
    gpu_device_unregister(dev);
    dev->drv_priv = NULL;
    virtio_gpu_release_buffers(inst);
    struct driver_queue *commands = inst->commands;
    inst->commands = NULL;
    struct driver_dma_buffer *allocation = inst->allocation;
    mutex_unlock(&inst->command_lock);
    driver_queue_put(commands);
    driver_dma_buffer_put(allocation);
    return 0;
}

static const device_id_t virtio_gpu_ids[] = {
    /* VirtIO-MMIO matches the protocol device type, not a PCI device ID. */
    { .vendor = 0, .device = 16,
      .subvendor = VENDOR_ANY, .subdevice = DEVICE_ANY },
    { .vendor = 0x1AF4, .device = 0x1050,
      .subvendor = VENDOR_ANY, .subdevice = DEVICE_ANY },
    { .vendor = 0x1AF4, .device = 0x1010, .subvendor = VENDOR_ANY, .subdevice = 16 },
    { 0 },
};

static driver_t virtio_gpu_driver = {
    .name       = "virtio-gpu",
    .id_table   = virtio_gpu_ids,
    .bus        = NULL,
    .probe      = virtio_gpu_probe,
    .remove     = virtio_gpu_remove,
    .quiesce    = virtio_gpu_quiesce,
    .class_ops  = &gpu_ops,
    .class_type = DEV_CLASS_DISPLAY,
};

DRIVER_REGISTER(virtio_gpu_driver);

struct device *virtio_gpu_get_dev(void) {
    return gpu_device_get_default();
}
