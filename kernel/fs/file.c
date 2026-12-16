#if !defined(CONFIG_MCU) || defined(CONFIG_NATIVE_FLAT_FILES)
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/vfs/shutdown.h"
#include "fs/vfs/mount.h"
#include "fs/vfs/mntns.h"
#include "fs/fdtable.h"
#include "core/fcntl.h"

#include "core/consts.h"
#include "core/cpu.h"
#include "core/lock.h"
#include "core/lock_counters.h"
#include "core/sync.h"
#include "core/string.h"
#include "core/klog.h"
#include "mm/slab.h"
#include "ipc/objstats.h"
#if defined(CONFIG_ABI_LINUX) || defined(CONFIG_ABI_BOTH)
#include "security/envelope.h"
#endif

extern int a20_vfile_close_begin(uint32_t *state);
extern int a20_vfile_close_begin_token(uint32_t *state, int token_capable);
extern int a20_vfile_close_finish(uint32_t *state, int status, int sent,
                                  int acked, int retry_safe);
extern int a20_vfile_close_is_done(const uint32_t *state);


/*
 * The vfile layer owns vfile allocation, identity and refcounting only.
 * There is no global file-number table: an fd is an index into a task's
 * files_struct (fs/fdtable.c), and every fd resolution goes through
 * fdtable_get_current_file_ref().  The former g_files[]/g_file_lock layer
 * (and its bucket locks) was removed with the per-task pointer model.
 */

#define VFILE_REG_SHARDS 8
#define VFILE_REG_SHARD_MASK (VFILE_REG_SHARDS - 1)
#ifdef CONFIG_NATIVE_FLAT_FILES
#define VFILE_SHARD_CACHE_LIMIT 0
#else
#define VFILE_SHARD_CACHE_LIMIT 32
#endif

typedef struct __attribute__((aligned(64))) {
    spinlock_t lock;
    vfile_t   *registry;
    vfile_t   *free_list;
    size_t     free_count;
} vfile_shard_t;

static vfile_shard_t g_vfile_shards[VFILE_REG_SHARDS];
static spinlock_t g_vfile_snapshot_lock = SPINLOCK_INIT;
static size_t g_vfile_live;
static uint64_t g_vfile_next_identity;
#define VFILE_SHUTDOWN_MAX VFS_MAX_OPEN
static vfile_t *g_vfile_shutdown_snapshot[VFILE_SHUTDOWN_MAX];
static int g_vfile_shutdown_count;
static int g_vfile_shutdown_snapshot_active;
static unsigned int g_vfile_finalizers_inflight;

static inline unsigned vfile_local_shard_idx(void)
{
    return cpu_current_id() & VFILE_REG_SHARD_MASK;
}

static inline void vfile_unlink_locked(vfile_shard_t *shard, vfile_t *vf)
{
    if (!vf->shutdown_registered)
        return;
    if (vf->shutdown_prev)
        vf->shutdown_prev->shutdown_next = vf->shutdown_next;
    else if (shard->registry == vf)
        shard->registry = vf->shutdown_next;
    if (vf->shutdown_next)
        vf->shutdown_next->shutdown_prev = vf->shutdown_prev;
    vf->shutdown_next = NULL;
    vf->shutdown_prev = NULL;
    __atomic_store_n(&vf->shutdown_registered, 0, __ATOMIC_RELEASE);
}

static inline void vfile_link_locked(vfile_shard_t *shard, unsigned sid,
                                     vfile_t *vf)
{
    if (vf->shutdown_registered)
        return;
    vf->shutdown_prev = NULL;
    vf->shutdown_next = shard->registry;
    if (shard->registry)
        shard->registry->shutdown_prev = vf;
    shard->registry = vf;
    vf->shutdown_shard = (uint8_t)sid;
    __atomic_store_n(&vf->shutdown_registered, 1, __ATOMIC_RELEASE);
}

static inline void vfile_init_storage(vfile_t *vf, uint64_t id)
{
    /* path[] is a NUL-terminated string (512 bytes); zeroing its first byte
     * avoids touching eight cache lines on every open while keeping every
     * other field zero-initialized. */
    memset(vf, 0, offsetof(vfile_t, path));
    vf->path[0] = '\0';
    memset(&vf->ops, 0, sizeof(*vf) - offsetof(vfile_t, ops));
    vf->identity = id;
    __atomic_store_n(&vf->envelope_kind, 0, __ATOMIC_RELAXED);
    mutex_init(&vf->offset_lock);
    mutex_init(&vf->backend_close_lock);
    vf->lease = F_UNLCK;
}

/* Identity keys may remain in authorization tables until final vfile release.
 * Fail closed at exhaustion instead of wrapping and aliasing a live object. */
static int vfile_allocate_identity(uint64_t *identity)
{
    uint64_t prev = __atomic_fetch_add(&g_vfile_next_identity, 1,
                                       __ATOMIC_RELAXED);
    if (__builtin_expect(prev == ~(uint64_t)0, 0)) {
        __atomic_store_n(&g_vfile_next_identity, ~(uint64_t)0,
                         __ATOMIC_RELAXED);
        return 0;
    }
    *identity = prev + 1;
    return 1;
}

void file_table_init(void)
{
    for (unsigned i = 0; i < VFILE_REG_SHARDS; i++) {
        spin_init(&g_vfile_shards[i].lock);
        g_vfile_shards[i].registry = NULL;
        g_vfile_shards[i].free_list = NULL;
        g_vfile_shards[i].free_count = 0;
    }
    spin_init(&g_vfile_snapshot_lock);
    g_vfile_live = 0;
    g_vfile_next_identity = 0;
    g_vfile_shutdown_count = 0;
    g_vfile_shutdown_snapshot_active = 0;
    g_vfile_finalizers_inflight = 0;
}

size_t vfile_live_count(void)
{
    return __atomic_load_n(&g_vfile_live, __ATOMIC_RELAXED);
}

vfile_t *vfile_alloc(void)
{
    uint64_t id;
    if (!vfile_allocate_identity(&id))
        return NULL;

    unsigned sid = vfile_local_shard_idx();
    vfile_shard_t *shard = &g_vfile_shards[sid];
    vfile_t *vf = NULL;
    if (VFILE_SHARD_CACHE_LIMIT > 0) {
        uint64_t flags = spin_lock_irqsave(&shard->lock);
        vf = shard->free_list;
        if (vf) {
            shard->free_list = vf->shutdown_next;
            shard->free_count--;
            vfile_init_storage(vf, id);
            refcount_set(&vf->ref_count, 1);
            vfile_link_locked(shard, sid, vf);
            spin_unlock_irqrestore(&shard->lock, flags);
            __atomic_fetch_add(&g_vfile_live, 1, __ATOMIC_RELAXED);
            a20_objstat_add(&g_a20_objstats.vfiles, 1);
            return vf;
        }
        spin_unlock_irqrestore(&shard->lock, flags);
    }

    vf = (vfile_t *)kmalloc(sizeof(vfile_t));
    if (!vf)
        return NULL;
    vfile_init_storage(vf, id);
    __atomic_fetch_add(&g_vfile_live, 1, __ATOMIC_RELAXED);
    a20_objstat_add(&g_a20_objstats.vfiles, 1);
    vfile_ref_init(vf, 1);
    return vf;
}

void vfile_free(vfile_t *vf)
{
    if (!vf)
        return;
    if (__builtin_expect(__atomic_load_n(&vf->shutdown_registered,
                                         __ATOMIC_ACQUIRE), 0)) {
        vfile_shard_t *reg =
            &g_vfile_shards[vf->shutdown_shard & VFILE_REG_SHARD_MASK];
        uint64_t flags = spin_lock_irqsave(&reg->lock);
        vfile_unlink_locked(reg, vf);
        spin_unlock_irqrestore(&reg->lock, flags);
    }
#if defined(CONFIG_ABI_LINUX) || defined(CONFIG_ABI_BOTH)
    /* Authorization shadows are keyed by this unique open-file identity.
     * Reclaim them before the storage/identity can be reused. */
    env_vfile_retire(vf);
#endif
    __atomic_fetch_sub(&g_vfile_live, 1, __ATOMIC_RELAXED);
    a20_objstat_add(&g_a20_objstats.vfiles, -1);

    if (VFILE_SHARD_CACHE_LIMIT > 0) {
        vfile_shard_t *shard = &g_vfile_shards[vfile_local_shard_idx()];
        uint64_t flags = spin_lock_irqsave(&shard->lock);
        if (shard->free_count < VFILE_SHARD_CACHE_LIMIT) {
            vf->shutdown_next = shard->free_list;
            shard->free_list = vf;
            shard->free_count++;
            spin_unlock_irqrestore(&shard->lock, flags);
            return;
        }
        spin_unlock_irqrestore(&shard->lock, flags);
    }
    kfree(vf);
}

void vfile_ref_init(vfile_t *vf, int refs)
{
    if (!vf)
        return;
    if (refs > 0 && __atomic_load_n(&vf->shutdown_registered, __ATOMIC_ACQUIRE)) {
        refcount_set(&vf->ref_count, refs);
        return;
    }
    unsigned sid = vfile_local_shard_idx();
    vfile_shard_t *shard = &g_vfile_shards[sid];
    uint64_t flags = spin_lock_irqsave(&shard->lock);
    refcount_set(&vf->ref_count, refs);
    if (refs > 0)
        vfile_link_locked(shard, sid, vf);
    spin_unlock_irqrestore(&shard->lock, flags);
}

void vfile_get(vfile_t *vf)
{
    if (!vf)
        return;
    (void)refcount_inc_not_zero(&vf->ref_count);
}

bool vfs_try_get_file_ref(vfile_t *vf)
{
    return vf && refcount_inc_not_zero(&vf->ref_count);
}

int vfile_ref_read(vfile_t *vf)
{
    if (!vf)
        return 0;
    return refcount_read(&vf->ref_count);
}

int vfile_put_ref_only(vfile_t *vf)
{
    if (!vf)
        return 0;
    for (;;) {
        int refs = refcount_read(&vf->ref_count);
        if (refs <= 0)
            return 0;
        if (refs > 1) {
            int expected = refs;
            if (__atomic_compare_exchange_n(&vf->ref_count.value, &expected,
                                            refs - 1, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED))
                return 0;
            continue;
        }
        /* Serialize only the 1->0 transition with registry snapshots, and
         * unlink the retiring vfile under the same shard lock so normal
         * vfile_free() never needs to touch the registry lock again. */
        vfile_shard_t *shard =
            &g_vfile_shards[vf->shutdown_shard & VFILE_REG_SHARD_MASK];
        uint64_t flags = spin_lock_irqsave(&shard->lock);
        for (;;) {
            refs = refcount_read(&vf->ref_count);
            if (refs > 1) {
                int expected = refs;
                if (__atomic_compare_exchange_n(&vf->ref_count.value,
                                                &expected, refs - 1, 0,
                                                __ATOMIC_ACQ_REL,
                                                __ATOMIC_RELAXED)) {
                    spin_unlock_irqrestore(&shard->lock, flags);
                    return 0;
                }
                continue;
            }
            if (refs == 1) {
                int expected = 1;
                if (!__atomic_compare_exchange_n(&vf->ref_count.value,
                                                 &expected, 0, 0,
                                                 __ATOMIC_ACQ_REL,
                                                 __ATOMIC_RELAXED))
                    continue;
                vfile_unlink_locked(shard, vf);
                __atomic_fetch_add(&g_vfile_finalizers_inflight, 1,
                                   __ATOMIC_RELEASE);
                spin_unlock_irqrestore(&shard->lock, flags);
                return 1;
            }
            spin_unlock_irqrestore(&shard->lock, flags);
            return 0;
        }
    }
}

void vfile_finalize_done(void)
{
    unsigned int cur = __atomic_load_n(&g_vfile_finalizers_inflight,
                                       __ATOMIC_RELAXED);
    while (cur && !__atomic_compare_exchange_n(&g_vfile_finalizers_inflight,
                                               &cur, cur - 1, 1,
                                               __ATOMIC_RELEASE,
                                               __ATOMIC_RELAXED))
        ;
}

static int vfile_shutdown_needs_snapshot(const vfile_t *vf)
{
    /* Device reads may still be asleep: shutdown does not destroy mounts or
     * devices while firmware poweroff is pending. Their file-private state
     * must remain alive too; only the final reference may close it normally.
     * Regular and block-device descriptions still need checked backend CLOSE. */
    return vf->mount_open_counted && refcount_read(&vf->ref_count) != 0 &&
           (!vf->vnode || (vf->vnode->mode & S_IFMT) != S_IFCHR);
}

static void vfile_lock_all_shards(void)
{
    for (unsigned i = 0; i < VFILE_REG_SHARDS; i++)
        spin_lock(&g_vfile_shards[i].lock);
}

static void vfile_unlock_all_shards(void)
{
    for (unsigned i = VFILE_REG_SHARDS; i > 0; i--)
        spin_unlock(&g_vfile_shards[i - 1].lock);
}

int vfile_shutdown_snapshot_begin(void)
{
    uint64_t flags = spin_lock_irqsave(&g_vfile_snapshot_lock);
    if (g_vfile_shutdown_snapshot_active) {
        spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
        return -EBUSY;
    }
    vfile_lock_all_shards();
    if (__atomic_load_n(&g_vfile_finalizers_inflight, __ATOMIC_ACQUIRE)) {
        vfile_unlock_all_shards();
        spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
        return -EBUSY;
    }
    int count = 0;
    for (unsigned i = 0; i < VFILE_REG_SHARDS; i++) {
        for (vfile_t *vf = g_vfile_shards[i].registry; vf; vf = vf->shutdown_next) {
            if (!vfile_shutdown_needs_snapshot(vf))
                continue;
            if (count == VFILE_SHUTDOWN_MAX) {
                vfile_unlock_all_shards();
                spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
                return -EOVERFLOW;
            }
            count++;
        }
    }
    count = 0;
    for (unsigned i = 0; i < VFILE_REG_SHARDS; i++) {
        for (vfile_t *vf = g_vfile_shards[i].registry; vf; vf = vf->shutdown_next) {
            if (!vfile_shutdown_needs_snapshot(vf))
                continue;
            refcount_inc(&vf->ref_count);
            g_vfile_shutdown_snapshot[count++] = vf;
        }
    }
    g_vfile_shutdown_count = count;
    __atomic_store_n(&g_vfile_shutdown_snapshot_active, 1, __ATOMIC_RELEASE);
    vfile_unlock_all_shards();
    spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
#ifdef CONFIG_UFS_CLOSE_TOKEN_SHUTDOWN_TRACE
    klog_event(KLOG_INFO, "UFS-CT-TRACE", "snapshot count=%d\n", count);
    for (int i = 0; i < count; i++) {
        vfile_t *vf = g_vfile_shutdown_snapshot[i];
        if (!vf) continue;
        kinfo("[UFS-CT-TRACE] snapshot vf=%lu refs=%d mounted=%u deferred=%u token_cap=%u close_state=%u\n",
              (unsigned long)vf->identity, refcount_read(&vf->ref_count),
              (unsigned)vf->mount_open_counted,
              (unsigned)vf->shutdown_deferred_close,
              (unsigned)vf->close_token_capable, vf->backend_close_state);
    }
#endif
    return count;
}

vfile_t *vfile_shutdown_snapshot_at(int index)
{
    uint64_t flags = spin_lock_irqsave(&g_vfile_snapshot_lock);
    vfile_t *vf = NULL;
    if (g_vfile_shutdown_snapshot_active && index >= 0 &&
        index < g_vfile_shutdown_count)
        vf = g_vfile_shutdown_snapshot[index];
    spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
    return vf; /* The snapshot owns a reference until end(). */
}

void vfile_shutdown_snapshot_end(void)
{
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&g_vfile_snapshot_lock);
        if (!g_vfile_shutdown_snapshot_active) {
            spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
            return;
        }
        if (g_vfile_shutdown_count == 0) {
            __atomic_store_n(&g_vfile_shutdown_snapshot_active, 0,
                             __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
            return;
        }
        int index = --g_vfile_shutdown_count;
        vfile_t *vf = g_vfile_shutdown_snapshot[index];
        g_vfile_shutdown_snapshot[index] = NULL;
        spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
        vfs_put_file(vf);
    }
}

int vfile_backend_close(vfile_t *vf)
{
    if (!vf) return -EINVAL;
    /* Private final close of a non-remote file outside shutdown cannot race
     * with vfile_shutdown_close_mounted(): skip the mutex and atomic state
     * machine transitions when the local close succeeds directly. */
    if (!vf->close_token_capable && !vf->shutdown_deferred_close &&
        (!vf->vnode || !vf->vnode->mnt ||
         vf->vnode->mnt->type != FS_TYPE_UXFS) &&
        !__atomic_load_n(&g_vfile_shutdown_snapshot_active, __ATOMIC_ACQUIRE) &&
        refcount_read(&vf->ref_count) == 0 &&
        __atomic_load_n(&vf->backend_close_state, __ATOMIC_ACQUIRE) == 0) {
        vf->close_attempt_sent = 0;
        vf->close_attempt_acked = 0;
        vf->close_attempt_retry_safe = 0;
        int status = vf->ops && vf->ops->close ? vf->ops->close(vf) : 0;
        if (status == 0) {
            vf->close_attempt_acked = 1;
            vf->backend_close_done = 1;
            __atomic_store_n(&vf->backend_close_state, 3u, __ATOMIC_RELEASE);
            return 0;
        }
        mutex_lock(&vf->backend_close_lock);
        int begin = a20_vfile_close_begin_token(&vf->backend_close_state, 0);
        int ret = begin < 0 ? begin :
            a20_vfile_close_finish(&vf->backend_close_state, status,
                                   vf->close_attempt_sent,
                                   vf->close_attempt_acked,
                                   vf->close_attempt_retry_safe);
        if (ret == 0)
            vf->backend_close_done = 1;
        mutex_unlock(&vf->backend_close_lock);
        return ret;
    }
    mutex_lock(&vf->backend_close_lock);
    int begin = a20_vfile_close_begin_token(&vf->backend_close_state,
                                            vf->close_token_capable);
    if (begin == -EALREADY || a20_vfile_close_is_done(&vf->backend_close_state)) {
        vf->backend_close_done = 1;
        mutex_unlock(&vf->backend_close_lock);
        return 0;
    }
    if (begin < 0) {
        mutex_unlock(&vf->backend_close_lock);
        return begin;
    }
#ifdef CONFIG_UFS_CLOSE_TOKEN_SHUTDOWN_TRACE
    kinfo("[UFS-CT-TRACE] backend_close begin vf=%lu refs=%d mounted=%u deferred=%u token_cap=%u close_state=%u\n",
          (unsigned long)vf->identity, refcount_read(&vf->ref_count),
          (unsigned)vf->mount_open_counted,
          (unsigned)vf->shutdown_deferred_close,
          (unsigned)vf->close_token_capable, vf->backend_close_state);
#endif
    vf->close_attempt_sent = 0;
    vf->close_attempt_acked = 0;
    vf->close_attempt_retry_safe = 0;
    int status = vf->ops && vf->ops->close ? vf->ops->close(vf) : 0;
    if (status == 0 && !vf->close_attempt_acked)
        vf->close_attempt_acked = 1; /* local backend close completed */
    int ret = a20_vfile_close_finish(&vf->backend_close_state, status,
                                    vf->close_attempt_sent,
                                    vf->close_attempt_acked,
                                    vf->close_attempt_retry_safe);
    if (ret == 0)
        vf->backend_close_done = 1;
#ifdef CONFIG_UFS_CLOSE_TOKEN_SHUTDOWN_TRACE
    klog_event(KLOG_INFO, "UFS-CT-TRACE",
               "backend_close end vf=%lu status=%d sent=%u acked=%u retry_safe=%u ret=%d done=%u state=%u\n",
               (unsigned long)vf->identity, status,
               (unsigned)vf->close_attempt_sent,
               (unsigned)vf->close_attempt_acked,
               (unsigned)vf->close_attempt_retry_safe, ret,
               (unsigned)vf->backend_close_done, vf->backend_close_state);
#endif
    mutex_unlock(&vf->backend_close_lock);
    return ret;
}

int vfile_shutdown_close_mounted(void)
{
    uint64_t flags = spin_lock_irqsave(&g_vfile_snapshot_lock);
    int count = g_vfile_shutdown_snapshot_active ? g_vfile_shutdown_count : -1;
    spin_unlock_irqrestore(&g_vfile_snapshot_lock, flags);
    if (count < 0)
        return -EINVAL;
    for (int i = 0; i < count; i++) {
        vfile_t *vf = vfile_shutdown_snapshot_at(i);
        if (!vf)
            return -EIO;
#ifdef CONFIG_UFS_CLOSE_TOKEN_SHUTDOWN_TRACE
        klog_event(KLOG_INFO, "UFS-CT-TRACE", "shutdown_close vf=%lu mounted=%u deferred=%u done=%u state=%u\n",
                   (unsigned long)vf->identity,
                   (unsigned)vf->mount_open_counted,
                   (unsigned)vf->shutdown_deferred_close,
                   (unsigned)vf->backend_close_done,
                   vf->backend_close_state);
#endif
        if (!vf->mount_open_counted || vf->backend_close_done)
            continue;
        int ret = vfile_backend_close(vf);
        if (ret < 0) {
            klog_event(KLOG_INFO, "SHUTDOWN", "CLOSE failed file=%llu inode=%llu mode=%x rc=%d\n",
                       (unsigned long long)vf->identity,
                       (unsigned long long)(vf->vnode ? vf->vnode->ino : 0),
                       vf->vnode ? (unsigned)vf->vnode->mode : 0, ret);
            vf->shutdown_deferred_close = 1;
            return ret;
        }
        if (vf->mount_open_counted && vf->vnode && vf->vnode->mnt) {
            vf->mount_open_counted = 0;
            vfs_mount_vfile_put(vf->vnode->mnt);
        }
        if (vf->shutdown_deferred_close) {
            vf->shutdown_deferred_close = 0;
            /* The descriptor was already consumed by an earlier close;
             * this is its private retained reference. The snapshot pin keeps
             * the object alive until end(). */
            vfs_put_file(vf);
        }
    }
    return 0;
}

/*
 * fd resolution.  The signatures predate the per-task pointer model and are
 * kept so the whole tree keeps one fd vocabulary: @fd is the calling task's
 * fd, resolved through its files_struct.
 */
vfile_t *vfs_get_file_ref(int fd)
{
    return fdtable_get_current_file_ref(fd);
}

void vfs_put_file_ref(int fd, vfile_t *vf)
{
    (void)fd;
    vfs_put_file(vf);
}

void vfs_put_file(vfile_t *vf)
{
    if (!vf)
        return;
    if (vfile_put_ref_only(vf))
        vfs_finalize_closed_vfile(vf);
}

#endif
