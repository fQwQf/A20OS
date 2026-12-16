/*
 * udisk — kernel block proxy for a user-space virtio-blk driver
 * (docs/zh/hybrid-kernel/02-mainstream-plan.md M4, mainstream hybrid form).
 *
 * The page cache and filesystems stay in the kernel (they consume this
 * device through the normal block_dev_t / bcache interface).  Block
 * requests are forwarded over a one-page shared-memory ring to the
 * user-space driver, which performs the actual virtio DMA into the
 * kernel-provided data physical address (zero copy: no data bytes ever
 * cross the ring or a channel).  The doorbell is a channel message; the
 * completion is a syscall that wakes the parked kernel waiter.
 */
#include "core/types.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/sync.h"
#include "core/refcount.h"
#include "mm/slab.h"
#include "mm/mm.h"
#include "mm/vmo.h"
#include "fs/block_cache.h"
#include "drivers/block/block_dev.h"
#include "drivers/block/udisk_dma.h"
#include "fs/mount_setup.h"
#include "ipc/ipc.h"
#include "proc/proc.h"
#include "ipc/objstats.h"
#include "drivers/udriver/device_cap.h"
#include "mm/frame.h"
#include "core/bootargs.h"

#define UDISK_RING_REQS  16

typedef struct udisk_req {
    uint32_t      id;
    uint32_t      dir;          /* 0 = read (device->data_pa), 1 = write */
    uint64_t      sector;
    uint32_t      sectors;
    uint32_t done;
    uint32_t result;
    uint64_t      data_pa;
} udisk_req_t;

typedef struct udisk_ring {
    uint32_t head;      /* published request count */
    uint32_t        cap;
    udisk_req_t     reqs[UDISK_RING_REQS];
} udisk_ring_t;

typedef struct udisk_inst {
    struct udisk_inst *next;
    struct udisk_inst *mount_next;
    uint32_t         instance;
    block_dev_t      bdev;
    struct vmo      *ring_vmo;
    udisk_ring_t    *ring;      /* kernel alias (pfn_to_virt) */
    a20_channel_ep_t *doorbell; /* kernel endpoint to the driver */
    spinlock_t       lock;
    wait_queue_t     waiters;
    uint32_t         id_counter;
    uint32_t         in_flight;
    uint64_t         capacity;
    int              owner_pid;
    uint8_t          active;
    uint8_t          driver_dead; /* set at driver exit; cleared at re-attach */
    struct a20_device_cap *device_cap; /* optional IOMMU-backed owner */
} udisk_inst_t;

/* Instances are allocated on attach.  The old four-slot array was an
 * arbitrary ceiling on the number of user block backends and made completion
 * routing ambiguous once a second disk existed. */
static udisk_inst_t *g_insts;
static mutex_t       g_udisk_lock = MUTEX_INIT;
static uint32_t      g_udisk_instance_seq;
static int           g_udisk_identity_warned;
#ifndef BRINGUP
static udisk_inst_t *g_mount_queue;
static int           g_mount_thread_running;
#endif

static int udisk_read_sector(block_dev_t *dev, uint64_t lba, void *buf,
                             size_t count);

#ifndef BRINGUP
/* Mount policy is explicit configuration, never a singleton compile-time
 * path: a20.udisk.mount= names the mountpoint, and without it every instance
 * gets its own /udisk<instance> directory.  Multiple user block backends can
 * then coexist without the second mount failing on an occupied path. */
static const char *udisk_mountpoint(udisk_inst_t *u, char *path,
                                    size_t capacity)
{
    const char *args = bootargs_get();
    const char prefix[] = "a20.udisk.mount=";
    if (args) {
        const char *p = args;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, prefix, sizeof(prefix) - 1) == 0) {
                const char *value = p + sizeof(prefix) - 1;
                const char *end = value;
                while (*end && *end != ' ' && *end != '\t') end++;
                size_t length = (size_t)(end - value);
                if (length && length < capacity) {
                    memcpy(path, value, length);
                    path[length] = '\0';
                    return path;
                }
                break;
            }
            while (*p && *p != ' ' && *p != '\t') p++;
        }
    }
    snprintf(path, capacity, "/udisk%u", u->instance);
    return path;
}

static void udisk_mount_kthread(void)
{
    for (;;) {
        mutex_lock(&g_udisk_lock);
        udisk_inst_t *u = g_mount_queue;
        if (!u) {
            g_mount_thread_running = 0;
            mutex_unlock(&g_udisk_lock);
            break;
        }
        g_mount_queue = u->mount_next;
        u->mount_next = NULL;
        mutex_unlock(&g_udisk_lock);

        /* Probe + mount.  Block reads park until the user driver services
         * the ring, so no delay is needed here. */
        char path[64];
        const char *mountpoint = udisk_mountpoint(u, path, sizeof(path));
        int r = try_mount(&u->bdev, mountpoint, "fat32");
        if (r == 0)
            klog_event(KLOG_INFO, NULL, "udisk: instance %u mounted at %s\n",
                       u->instance, mountpoint);
        else
            klog_event(KLOG_WARN, NULL, "udisk: instance %u mount at %s failed: %d\n",
                       u->instance, mountpoint, r);
    }
    proc_exit(0);
}
#endif

static int udisk_submit(udisk_inst_t *u, uint64_t lba, size_t count,
                        int dir, uint64_t data_addr)
{
    udisk_ring_t *r = u->ring;
    if (!r || u->driver_dead)
        return -1;

    uint32_t id;
    udisk_req_t *req;
    uint64_t flags = spin_lock_irqsave(&u->lock);
    /* Flow control: at most UDISK_RING_REQS-1 requests in flight so a slot
     * is never reused while its previous owner is outstanding. */
    while (u->in_flight >= UDISK_RING_REQS - 1) {
        spin_unlock_irqrestore(&u->lock, flags);
        proc_wait_token_t token =
            proc_park_prepare(PROC_WAIT_UNINTERRUPTIBLE, 0);
        wait_queue_entry_t entry = {0};
        uint64_t f2 = spin_lock_irqsave(&u->lock);
        bool linked = token.task && !u->driver_dead &&
            u->in_flight >= UDISK_RING_REQS - 1 &&
            wait_queue_link(&u->waiters, &entry, token, 0);
        spin_unlock_irqrestore(&u->lock, f2);
        proc_wake_reason_t reason;
        if (linked)
            reason = proc_park_commit(token);
        else {
            (void)proc_park_cancel(token);
            reason = PROC_WAKE_CANCEL;
        }
        wait_queue_unlink(&u->waiters, &entry);
        proc_park_finish(token);
        (void)reason;
        flags = spin_lock_irqsave(&u->lock);
        if (u->driver_dead || !token.task) {
            spin_unlock_irqrestore(&u->lock, flags);
            return -1;
        }
    }
    id = u->id_counter++;
    u->in_flight++;
    uint32_t slot = id % UDISK_RING_REQS;
    req = &r->reqs[slot];
    req->id = id;
    req->dir = (uint32_t)dir;
    req->sector = lba;
    req->sectors = (uint32_t)count;
    req->data_pa = data_addr;
    __atomic_store_n(&req->done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&req->result, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r->head, id + 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&u->lock, flags);

    /* Doorbell: one byte through the channel to the driver. */
    uint8_t b = 1;
    a20_channel_send_dwc(u->doorbell, &b, 1, 0, 0, NULL, 0, 0);
    /* Wait for this request's completion. */
    for (;;) {
        if (__atomic_load_n(&req->done, __ATOMIC_ACQUIRE))
            return __atomic_load_n(&req->result, __ATOMIC_ACQUIRE) == 0 ? 0 : -1;

        proc_wait_token_t token = proc_park_prepare(PROC_WAIT_UNINTERRUPTIBLE, 0);
        if (!token.task)
            return -1;
        wait_queue_entry_t entry = {0};
        uint64_t f2 = spin_lock_irqsave(&u->lock);
        /* Completion and registration share this lock: a completion before
         * registration must cancel the park rather than lose its wake. */
        bool linked = !__atomic_load_n(&req->done, __ATOMIC_ACQUIRE) &&
            wait_queue_link(&u->waiters, &entry, token, 0);
        spin_unlock_irqrestore(&u->lock, f2);
        proc_wake_reason_t reason;
        if (linked)
            reason = proc_park_commit(token);
        else {
            (void)proc_park_cancel(token);
            reason = PROC_WAKE_CANCEL;
        }
        wait_queue_unlink(&u->waiters, &entry);
        proc_park_finish(token);
        (void)reason;
        if (__atomic_load_n(&req->done, __ATOMIC_ACQUIRE))
            return __atomic_load_n(&req->result, __ATOMIC_ACQUIRE) == 0 ? 0 : -1;
    }
}

static void udisk_copy_to_pages(struct vmo *vmo, const void *src, size_t bytes)
{
    size_t offset = 0;
    for (uint32_t page = 0; offset < bytes; page++) {
        pfn_t pfn = vmo_peek_page(vmo, page);
        if (pfn == PFN_NONE)
            break;
        size_t chunk = bytes - offset;
        if (chunk > PAGE_SIZE)
            chunk = PAGE_SIZE;
        memcpy(pfn_to_virt(pfn), (const uint8_t *)src + offset, chunk);
        offset += chunk;
    }
}

static void udisk_copy_from_pages(struct vmo *vmo, void *dst, size_t bytes)
{
    size_t offset = 0;
    for (uint32_t page = 0; offset < bytes; page++) {
        pfn_t pfn = vmo_peek_page(vmo, page);
        if (pfn == PFN_NONE)
            break;
        size_t chunk = bytes - offset;
        if (chunk > PAGE_SIZE)
            chunk = PAGE_SIZE;
        memcpy((uint8_t *)dst + offset, pfn_to_virt(pfn), chunk);
        offset += chunk;
    }
}

#define UDISK_BOUNCE_MAX (1U << 20)

/* Identity DMA is the explicit no-IOMMU platform policy.  The address always
 * belongs to udisk's private contiguous bounce buffer, never to a VFS page or
 * arbitrary kernel pointer.  Operators that require isolation can disable the
 * fallback with a20.udisk.dma=require-iommu. */
static bool udisk_identity_dma_allowed(void)
{
    const char *args = bootargs_get();
    return !(args && strstr(args, "a20.udisk.dma=require-iommu"));
}

/* The device only ever receives an address belonging to a private bounce
 * buffer: an IOVA when the capability has an IOMMU route, otherwise the
 * contiguous bounce buffer's physical address under the policy above. */
static int udisk_rw(udisk_inst_t *u, uint64_t lba, void *buf, size_t count,
                    int dir)
{
    if (count > SIZE_MAX / 512U)
        return -1;
    size_t bytes = count * 512U;
    if (!bytes || bytes > UDISK_BOUNCE_MAX)
        return -1;

    struct a20_device_cap *cap = NULL;
    uint64_t flags = spin_lock_irqsave(&u->lock);
    if (u->device_cap) {
        cap = u->device_cap;
        device_cap_get(cap);
    }
    spin_unlock_irqrestore(&u->lock, flags);

    enum udisk_dma_mode dma_mode =
        udisk_dma_select(device_cap_has_iommu(cap),
                         udisk_identity_dma_allowed());
    if (dma_mode == UDISK_DMA_UNSUPPORTED) {
        if (cap)
            device_cap_put(cap);
        return -1;
    }
    bool isolated = dma_mode == UDISK_DMA_IOMMU;
    if (!isolated &&
        !__atomic_exchange_n(&g_udisk_identity_warned, 1, __ATOMIC_RELAXED))
        klog_event(KLOG_WARN, NULL, "udisk: no IOMMU route; using private identity-DMA "
                              "bounce buffer (a20.udisk.dma=require-iommu disables)\n");
    struct vmo *bounce = NULL;
    int create = isolated ? vmo_create_resident(bytes, NULL, &bounce)
                          : vmo_create_contiguous(bytes, &bounce);
    if (create) {
        if (cap)
            device_cap_put(cap);
        return -1;
    }

    uint64_t address = 0;
    if (isolated) {
        int owner = device_cap_owner_pid(cap);
        int map_ret = owner > 0
            ? device_cap_map_dma(cap, bounce, owner, &address)
            : -EINVAL;
        if (map_ret < 0) {
            vmo_release(bounce);
            device_cap_put(cap);
            return -1;
        }
    } else {
        /* Explicit identity-DMA platform: the bounce VMO is contiguous, so
         * its first PFN covers the whole request. */
        pfn_t pfn = vmo_peek_page(bounce, 0);
        if (pfn == PFN_NONE) {
            vmo_release(bounce);
            if (cap)
                device_cap_put(cap);
            return -1;
        }
        address = (uint64_t)pfn_to_phys(pfn);
    }

    if (dir)
        udisk_copy_to_pages(bounce, buf, bytes);
    int ret = udisk_submit(u, lba, count, dir, address);
    if (!ret && !dir)
        udisk_copy_from_pages(bounce, buf, bytes);
    if (isolated)
        (void)device_cap_unmap_dma(cap, bounce);
    vmo_release(bounce);
    if (cap)
        device_cap_put(cap);
    return ret;
}

static int udisk_read_sector(block_dev_t *dev, uint64_t lba, void *buf, size_t count)
{
    udisk_inst_t *u = (udisk_inst_t *)dev->priv;
    return udisk_rw(u, lba, buf, count, 0);
}

static int udisk_write_sector(block_dev_t *dev, uint64_t lba, const void *buf, size_t count)
{
    udisk_inst_t *u = (udisk_inst_t *)dev->priv;
    return udisk_rw(u, lba, (void *)buf, count, 1);
}

block_dev_t *udisk_get_dev(void)
{
    mutex_lock(&g_udisk_lock);
    block_dev_t *result = NULL;
    for (udisk_inst_t *u = g_insts; u; u = u->next)
        if (u->active) {
            result = &u->bdev;
            break;
        }
    mutex_unlock(&g_udisk_lock);
    return result;
}

static void udisk_wake(udisk_inst_t *u)
{
    wait_queue_wake_all(&u->waiters, 0, PROC_WAKE_EVENT);
}

/* Attach a driver's ring VMO: create the doorbell pair, bind the device. */
int udisk_attach(struct vmo *vmo, uint64_t capacity,
                 a20_channel_ep_t **out_doorbell, uint32_t *out_instance,
                 struct a20_device_cap *device_cap, int owner_pid)
{
    udisk_ring_t *ring = (udisk_ring_t *)pfn_to_virt(vmo_peek_page(vmo, 0));
    if (!ring)
        return -1;

    a20_channel_ep_t *ep0 = a20_channel_create(0, NULL);
    if (!ep0)
        return -1;
    a20_channel_ep_t *ubd_ep = ep0->peer;
    /* The ubd_ep reference moves to the caller via the returned handle. */

    /* Re-attach path: replace ring/doorbell on the surviving instance so
     * the block_dev (and any mount built on it) keeps working.  Pending
     * requests were already failed at driver exit. */
    mutex_lock(&g_udisk_lock);
    for (udisk_inst_t *u = g_insts; u; u = u->next) {
        if (!u->active || !u->driver_dead || u->capacity != capacity)
            continue;
        memset(ring, 0, PAGE_SIZE);
        uint64_t flags = spin_lock_irqsave(&u->lock);
        u->ring = ring;
        u->ring_vmo = vmo;
        vmo_ref(vmo);
        u->doorbell = ep0;
        u->id_counter = 0;
        u->in_flight = 0;
        u->owner_pid = owner_pid;
        u->driver_dead = 0;
        struct a20_device_cap *old_cap = u->device_cap;
        u->device_cap = device_cap;
        if (device_cap)
            device_cap_get(device_cap);
        spin_unlock_irqrestore(&u->lock, flags);
        if (old_cap)
            device_cap_put(old_cap);
        a20_objstat_add(&g_a20_objstats.channel_eps, 1);
        klog_event(KLOG_INFO, NULL, "udisk: re-attached pid=%d capacity=%lu\n",
                   owner_pid, (unsigned long)capacity);
        mutex_unlock(&g_udisk_lock);
        if (out_instance)
            *out_instance = u->instance;
        *out_doorbell = ubd_ep;
        return 0;
    }

    /* Fresh instance. */
    udisk_inst_t *u = kcalloc(1, sizeof(*u));
    if (!u) {
        mutex_unlock(&g_udisk_lock);
        a20_channel_ep_release(ep0);
        a20_channel_ep_release(ubd_ep);
        return -1;
    }
    u->instance = ++g_udisk_instance_seq;
    u->next = g_insts;
    __atomic_store_n(&g_insts, u, __ATOMIC_RELEASE);

    spin_init(&u->lock);
    wait_queue_init(&u->waiters);
    u->ring_vmo = vmo;
    vmo_ref(vmo);
    u->ring = ring;
    u->doorbell = ep0;
    u->capacity = capacity;
    u->id_counter = 0;
    u->in_flight = 0;
    u->owner_pid = owner_pid;
    u->active = 1;
    if (device_cap) {
        u->device_cap = device_cap;
        device_cap_get(device_cap);
    }
    u->bdev.read_sector = udisk_read_sector;
    u->bdev.write_sector = udisk_write_sector;
    u->bdev.capacity = capacity;
    u->bdev.sector_size = 512;
    u->bdev.priv = u;

    a20_objstat_add(&g_a20_objstats.channel_eps, 1);
    klog_event(KLOG_INFO, NULL, "udisk: attached pid=%d capacity=%lu\n", owner_pid,
               (unsigned long)capacity);

#ifndef BRINGUP
    /* Auto-mount in a kernel thread so attach returns to the driver
     * immediately (mount probing blocks on reads the driver must serve).
     * One worker drains a queue, so any number of instances may attach. */
    u->mount_next = g_mount_queue;
    g_mount_queue = u;
    if (!g_mount_thread_running) {
        g_mount_thread_running = 1;
        if (proc_alloc(udisk_mount_kthread) < 0) {
            g_mount_thread_running = 0;
            g_mount_queue = u->mount_next;
            u->mount_next = NULL;
        }
    }
#endif

    mutex_unlock(&g_udisk_lock);
    if (out_instance)
        *out_instance = u->instance;
    *out_doorbell = ubd_ep;
    return 0;
}

/*
 * udisk_task_exit — driver death: fail every in-flight request and wake
 * its waiter so the kernel caller observes -EIO instead of hanging
 * (docs/zh/hybrid-kernel/02-mainstream-plan.md M4 crash recovery).  The
 * instance itself survives so a supervisor respawn can re-attach the
 * same block device (mount included).
 */
void udisk_task_exit(int pid)
{
    if (!__atomic_load_n(&g_insts, __ATOMIC_ACQUIRE))
        return;
    mutex_lock(&g_udisk_lock);
    for (udisk_inst_t *u = g_insts; u; u = u->next) {
        if (!u->active || u->owner_pid != pid)
            continue;
        uint64_t flags = spin_lock_irqsave(&u->lock);
        udisk_ring_t *r = u->ring;
        if (r) {
            for (uint32_t s = 0; s < UDISK_RING_REQS; s++) {
                if (!__atomic_load_n(&r->reqs[s].done, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&r->reqs[s].result, 1,
                                     __ATOMIC_RELEASE);
                    __atomic_store_n(&r->reqs[s].done, 1,
                                     __ATOMIC_RELEASE);
                }
            }
        }
        u->driver_dead = 1;
        struct a20_device_cap *cap = u->device_cap;
        u->device_cap = NULL;
        spin_unlock_irqrestore(&u->lock, flags);
        if (cap)
            device_cap_put(cap);
        wait_queue_wake_all(&u->waiters, 0, PROC_WAKE_EVENT);
        klog_event(KLOG_WARN, NULL, "udisk: driver pid=%d exited; requests failed\n",
                   pid);
    }
    mutex_unlock(&g_udisk_lock);
}

static int udisk_complete_locked(udisk_inst_t *u, uint32_t n_done)
{
    if (!u || !u->active || !u->doorbell)
        return -1;
    if (n_done) {
        uint64_t flags = spin_lock_irqsave(&u->lock);
        if (u->in_flight >= n_done)
            u->in_flight -= n_done;
        else
            u->in_flight = 0;
        spin_unlock_irqrestore(&u->lock, flags);
    }
    udisk_wake(u);
    return 0;
}

int udisk_complete_instance(int pid, uint32_t instance, uint32_t n_done)
{
    mutex_lock(&g_udisk_lock);
    int ret = -1;
    for (udisk_inst_t *u = g_insts; u; u = u->next)
        if ((pid <= 0 || u->owner_pid == pid) && u->instance == instance) {
            ret = udisk_complete_locked(u, n_done);
            break;
        }
    mutex_unlock(&g_udisk_lock);
    return ret;
}

int udisk_complete(int pid, uint32_t n_done)
{
    mutex_lock(&g_udisk_lock);
    int ret = -1;
    for (udisk_inst_t *u = g_insts; u; u = u->next)
        if (u->active && u->doorbell &&
            (pid <= 0 || u->owner_pid == pid)) {
            ret = udisk_complete_locked(u, n_done);
            break;
        }
    mutex_unlock(&g_udisk_lock);
    return ret;
}
