#include "proc/resource_ns.h"
#include "fs/fdtable.h"
#include "fs/vfs.h"
#include "fs/file.h"
#include "fs/devfs.h"
#include "fs/vfs/mntns.h"
#include "security/envelope.h"
#include "proc/proc_internal.h"
#include "core/consts.h"
#include "core/panic.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/klog.h"
#include "mm/slab.h"
#ifdef CONFIG_DESKTOP_TABLE_BENCH
#include "core/timer.h"
#endif

#define FDTABLE_WORDS(capacity) (((capacity) + 63) / 64)

static int fdtable_stdio_install_locked(files_struct_t *files, int fd,
                                        vfile_t *vf);
static files_struct_t *fdtable_pin_task_files(const task_t *task);
static void fdtable_files_put(files_struct_t *files);
static files_struct_t *fdtable_publish_private(task_t *task,
                                               files_struct_t *replacement);
static int fdtable_slot_put(vfile_t *vf);
static void fdtable_slot_attach(vfile_t *vf);
static void fdtable_slot_detach(vfile_t *vf);
#ifdef CONFIG_FDTABLE_CHUNKED
static void fdtable_high_release_all(files_struct_t *files);
#endif

#ifdef CONFIG_FDTABLE_CHUNKED
/* High descriptors live outside the directly indexed flat/Rust fast path.
 * A chunk owns 256 slots and is allocated only when a high fd is published. */
struct fdtable_chunk {
    vfile_t *fd[FDTABLE_CHUNK_SLOTS];
    uint8_t cloexec[FDTABLE_CHUNK_SLOTS];
};

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
static int fdtable_test_chunk_fail;
void fdtable_test_set_chunk_fail(int enabled)
{
    __atomic_store_n(&fdtable_test_chunk_fail, enabled ? 1 : 0,
                     __ATOMIC_RELEASE);
}
#define FDTABLE_CHUNK_FAIL()     (__atomic_load_n(&fdtable_test_chunk_fail, __ATOMIC_ACQUIRE) != 0)
#else
#define FDTABLE_CHUNK_FAIL() 0
#endif

#define FDTABLE_HIGH_SLOTS (MAX_FILES - FDTABLE_FLAT_FILES)

static uint32_t fdtable_chunk_offset(int fd)
{
    return (uint32_t)(fd - FDTABLE_FLAT_FILES) % FDTABLE_CHUNK_SLOTS;
}

static bool fdtable_fd_is_high(int fd)
{
    return fd >= FDTABLE_FLAT_FILES && (uint32_t)fd < MAX_FILES;
}

static void *fdtable_chunk_alloc(size_t bytes, void *ctx)
{
    (void)ctx;
    if (FDTABLE_CHUNK_FAIL())
        return NULL;
    return kmalloc_atomic(bytes);
}

static void fdtable_chunk_free(void *ptr, void *ctx)
{
    (void)ctx;
    kfree(ptr);
}

static int fdtable_high_init(files_struct_t *files)
{
    if (files->high.chunk_slots)
        return 0;
    return slot_arena_init(&files->high, FDTABLE_CHUNK_SLOTS,
                           sizeof(struct fdtable_chunk), FDTABLE_HIGH_SLOTS,
                           FDTABLE_HIGH_SLOTS, fdtable_chunk_alloc,
                           fdtable_chunk_free, files);
}

static struct fdtable_chunk *fdtable_high_chunk(files_struct_t *files, int fd)
{
    if (!fdtable_fd_is_high(fd))
        return NULL;
    uint32_t slot = (uint32_t)(fd - FDTABLE_FLAT_FILES);
    if (!slot_arena_is_used(&files->high, slot))
        return NULL;
    return slot_arena_slot_payload(&files->high, slot);
}

static vfile_t *fdtable_high_get(files_struct_t *files, int fd,
                                 int *cloexec_out)
{
    struct fdtable_chunk *chunk = fdtable_high_chunk(files, fd);
    if (!chunk)
        return NULL;
    uint32_t off = fdtable_chunk_offset(fd);
    vfile_t *vf = chunk->fd[off];
    if (vf && cloexec_out)
        *cloexec_out = chunk->cloexec[off] != 0;
    return vf;
}

static int fdtable_high_find_free(files_struct_t *files, int start, int limit)
{
    if (start < FDTABLE_FLAT_FILES)
        start = FDTABLE_FLAT_FILES;
    if (limit > MAX_FILES)
        limit = MAX_FILES;
    if (start >= limit)
        return -EMFILE;
    uint32_t slot = 0;
    int r = slot_arena_find_free_from(&files->high,
                                      (uint32_t)(start - FDTABLE_FLAT_FILES),
                                      &slot);
    if (r < 0)
        return -EMFILE;
    int fd = FDTABLE_FLAT_FILES + (int)slot;
    return fd < limit ? fd : -EMFILE;
}

static int fdtable_high_search_start(files_struct_t *files, int minfd)
{
    uint32_t hint = slot_arena_hint(&files->high);
    int start = minfd;
    int next = hint < FDTABLE_HIGH_SLOTS ? FDTABLE_FLAT_FILES + (int)hint
                                         : MAX_FILES;
    if (start < next)
        start = next;
    if (start < FDTABLE_FLAT_FILES)
        start = FDTABLE_FLAT_FILES;
    return start;
}

static int fdtable_high_publish(files_struct_t *files, int fd, vfile_t *vf,
                                bool cloexec)
{
    if (!fdtable_fd_is_high(fd))
        return -EBADF;
    uint32_t slot = (uint32_t)(fd - FDTABLE_FLAT_FILES);
    int r = slot_arena_reserve_at(&files->high, slot);
    if (r == -EEXIST)
        return -EBADF;
    if (r < 0)
        return -ENOMEM;
    struct fdtable_chunk *chunk = slot_arena_slot_payload(&files->high, slot);
    if (!chunk) {
        slot_arena_release(&files->high, slot);
        return -ENOMEM;
    }
    uint32_t off = fdtable_chunk_offset(fd);
    chunk->fd[off] = vf;
    chunk->cloexec[off] = cloexec ? 1 : 0;
    return fd;
}

static int fdtable_high_install(files_struct_t *files, int start, int limit,
                                vfile_t *vf, bool cloexec)
{
    int fd = fdtable_high_find_free(files, start, limit);
    if (fd < 0)
        return fd;
    return fdtable_high_publish(files, fd, vf, cloexec);
}

static bool fdtable_high_next(files_struct_t *files, int start, int *out_fd,
                              vfile_t **out_vf)
{
    if (start < FDTABLE_FLAT_FILES)
        start = FDTABLE_FLAT_FILES;
    uint32_t cursor = (uint32_t)(start - FDTABLE_FLAT_FILES);
    uint32_t slot = 0;
    while (slot_arena_next_used(&files->high, &cursor, &slot)) {
        int fd = FDTABLE_FLAT_FILES + (int)slot;
        if ((uint32_t)fd >= MAX_FILES)
            break;
        struct fdtable_chunk *chunk =
            slot_arena_slot_payload(&files->high, slot);
        if (!chunk)
            continue;
        vfile_t *vf = chunk->fd[slot % FDTABLE_CHUNK_SLOTS];
        if (!vf)
            continue;
        vfile_get(vf);
        *out_fd = fd;
        *out_vf = vf;
        return true;
    }
    return false;
}

static int fdtable_high_clone(files_struct_t *src, files_struct_t *dst)
{
    uint32_t cursor = 0;
    uint32_t slot = 0;
    while (slot_arena_next_used(&src->high, &cursor, &slot)) {
        struct fdtable_chunk *chunk =
            slot_arena_slot_payload(&src->high, slot);
        if (!chunk)
            continue;
        vfile_t *vf = chunk->fd[slot % FDTABLE_CHUNK_SLOTS];
        if (!vf)
            continue;
        int fd = FDTABLE_FLAT_FILES + (int)slot;
        vfile_get(vf);
        fdtable_slot_attach(vf);
        if (fdtable_high_publish(dst, fd, vf,
                                 chunk->cloexec[slot % FDTABLE_CHUNK_SLOTS] != 0) < 0) {
            fdtable_slot_detach(vf);
            vfs_put_file(vf);
            fdtable_high_release_all(dst);
            return -ENOMEM;
        }
    }
    return 0;
}

static int fdtable_high_find_cloexec(files_struct_t *files)
{
    uint32_t cursor = 0;
    uint32_t slot = 0;
    while (slot_arena_next_used(&files->high, &cursor, &slot)) {
        struct fdtable_chunk *chunk =
            slot_arena_slot_payload(&files->high, slot);
        if (!chunk)
            continue;
        uint32_t off = slot % FDTABLE_CHUNK_SLOTS;
        if (chunk->fd[off] && chunk->cloexec[off])
            return FDTABLE_FLAT_FILES + (int)slot;
    }
    return -1;
}

static vfile_t *fdtable_high_detach(files_struct_t *files, int fd,
                                    vfile_t *expected)
{
    if (!fdtable_fd_is_high(fd))
        return NULL;
    uint32_t slot = (uint32_t)(fd - FDTABLE_FLAT_FILES);
    if (!slot_arena_is_used(&files->high, slot))
        return NULL;
    struct fdtable_chunk *chunk =
        slot_arena_slot_payload(&files->high, slot);
    if (!chunk)
        return NULL;
    uint32_t off = fdtable_chunk_offset(fd);
    vfile_t *vf = chunk->fd[off];
    if (!vf || (expected && vf != expected))
        return NULL;
    chunk->fd[off] = NULL;
    chunk->cloexec[off] = 0;
    slot_arena_release(&files->high, slot);
    return vf;
}

/* Detach one used high slot; the caller holds files->lock and passes a
 * cursor that advances across the drain so draining N slots stays O(N). */
static vfile_t *fdtable_high_detach_any(files_struct_t *files, uint32_t *cursor)
{
    uint32_t slot = 0;
    if (!slot_arena_next_used(&files->high, cursor, &slot))
        return NULL;
    int fd = FDTABLE_FLAT_FILES + (int)slot;
    return fdtable_high_detach(files, fd, NULL);
}

static void fdtable_high_release_all(files_struct_t *files)
{
    if (!files->high.chunk_slots)
        return;
    uint32_t cursor = 0;
    uint32_t slot = 0;
    while (slot_arena_next_used(&files->high, &cursor, &slot)) {
        struct fdtable_chunk *chunk =
            slot_arena_slot_payload(&files->high, slot);
        if (!chunk)
            continue;
        vfile_t *vf = chunk->fd[slot % FDTABLE_CHUNK_SLOTS];
        if (vf) {
            chunk->fd[slot % FDTABLE_CHUNK_SLOTS] = NULL;
            fdtable_slot_detach(vf);
            fdtable_slot_put(vf);
        }
    }
    slot_arena_destroy(&files->high);
}
#endif

/* fd slots reference vfiles directly.  Closing a slot drops that reference;
 * when it is the last one the finalizer (ops->close + vfile_free +
 * vnode_put) must run.  The finalizer lives in vfs.c; fdtable.c is the only
 * caller outside vfs.c's own close paths. */
int vfs_finalize_closed_vfile(vfile_t *vf);
/* Implemented by eventpoll.c. Called only with a detached slot reference
 * alive and after every fdtable/task-publication lock has been released. */
int eventpoll_file_has_watch(vfile_t *vf);
void eventpoll_file_final_slot_closed(vfile_t *vf);

int a20_fdtable_find_free_rust(const uint64_t *mask, size_t max_files,
                               int min_fd);
int a20_fdtable_mark_alloc_rust(uint64_t *mask, int *next_fd,
                                size_t max_files, int fd);
int a20_fdtable_mark_free_rust(uint64_t *mask, int *next_fd,
                               size_t max_files, int fd);
int a20_fdtable_install_rust(void **slots, uint8_t *cloexec, uint64_t *mask,
                             int *next_fd, size_t max_files, size_t limit,
                             void *vfile, bool set_cloexec);
int a20_fdtable_detach_rust(void **slots, uint8_t *cloexec, uint64_t *mask,
                            int *next_fd, size_t max_files, int fd,
                            void **detached);
int a20_fdtable_detach_if_rust(void **slots, uint8_t *cloexec,
                               uint64_t *mask, int *next_fd,
                               size_t max_files, int fd, void *expected_vfile,
                               void **detached);
int a20_fdtable_dup_rust(void **slots, uint8_t *cloexec, uint64_t *mask,
                         int *next_fd, size_t max_files, size_t limit,
                         int old_fd, int min_fd, bool set_cloexec,
                         void (*get_ref)(void *));
int a20_fdtable_dup_to_rust(void **slots, uint8_t *cloexec, uint64_t *mask,
                            int *next_fd, size_t max_files, size_t limit,
                            int old_fd, int new_fd, bool set_cloexec,
                            void (*get_ref)(void *), void **displaced);
int a20_fdtable_clone_rust(void **src_slots, uint8_t *src_cloexec,
                           uint64_t *src_mask, int src_next_fd,
                           void **dst_slots, uint8_t *dst_cloexec,
                           uint64_t *dst_mask, int *dst_next_fd,
                           size_t max_files, void (*get_ref)(void *));
int a20_fdtable_clone_checked_rust(
    void **src_slots, uint8_t *src_cloexec, uint64_t *src_mask,
    int src_next_fd, void **dst_slots, uint8_t *dst_cloexec,
    uint64_t *dst_mask, int *dst_next_fd, size_t max_files,
    int (*try_get_ref)(void *), void (*put_ref)(void *));
int a20_fdtable_stdio_install_rust(void **slots, uint8_t *cloexec,
                                   uint64_t *mask, int *next_fd,
                                   size_t max_files, size_t fd, void *vfile,
                                   void (*get_ref)(void *));
int a20_fdtable_owner_acquire_rust(int *owners, void *table,
                                   void (*get_table_ref)(void *));
int a20_fdtable_owner_release_rust(int *owners, int *release_owner_pid,
                                   int pid);
int a20_fdtable_owner_is_shared_rust(int owners);
int a20_fdtable_cloexec_rust(void **slots, uint8_t *cloexec,
                             size_t max_files, int fd, int write_value);
int a20_fdtable_validate_rust(void **slots, uint8_t *cloexec,
                              uint64_t *mask, size_t max_files);
int a20_fdtable_detach_bulk_rust(void **slots, uint8_t *cloexec,
                                 uint64_t *mask, int *next_fd,
                                 size_t max_files, bool cloexec_only,
                                 void **out_vfiles, size_t out_capacity,
                                 void (*on_detach)(int));
int a20_fdtable_detach_next_rust(void **slots, uint8_t *cloexec,
                                 uint64_t *mask, int *next_fd,
                                 size_t max_files, bool cloexec_only,
                                 size_t start_fd, int *out_fd,
                                 void **out_vfile,
                                 void (*on_detach)(int));
int a20_fdtable_fd_limit(int has_task, uint64_t nofile, int max_files);

/* Pinned for the life of the kernel: fd operations with no current task
 * resolve here.  It never takes part in the refcount and is never torn
 * down, so fdtable_files_put() treats it specially. */
static files_struct_t fdtable_boot_files = {
    .capacity = FDTABLE_INLINE_FILES,
    .fd = fdtable_boot_files.inline_fd,
    .cloexec = fdtable_boot_files.inline_cloexec,
    .open_mask = fdtable_boot_files.inline_mask,
};
static bool fdtable_boot_stdio_done;
static wait_queue_t fdtable_global_close_waiters = WAIT_QUEUE_INIT;

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
/* Deterministic failure of the exec-time table split.  The real allocation
 * site keeps its normal semantics; the test only selects the -ENOMEM exit so
 * failed-exec rollback can be asserted without starving the kernel. */
static int fdtable_unshare_test_fail;

void fdtable_test_set_unshare_fail(int enabled)
{
    __atomic_store_n(&fdtable_unshare_test_fail, enabled ? 1 : 0,
                     __ATOMIC_RELEASE);
}
#endif

/* A poll on an empty slot immediately observes POLLNVAL. Only removing or
 * replacing an occupied slot can invalidate a sleeping poll's pinned file.
 * Registration is followed by an identity check in readiness_wait_files_once. */
static bool fdtable_waits_for_slot(const wait_queue_entry_t *entry, void *arg)
{
    return (entry->key & *(const uintptr_t *)arg) != 0;
}

static void fdtable_notify_replaced_slot(files_struct_t *files, int fd)
{
    /* Readiness links onto files->readiness_waiters before re-checking slots
     * under files->lock; order after our files->lock release so an empty queue
     * skips taking readiness_waiters.lock on normal close/dup2. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&files->readiness_waiters.head, __ATOMIC_ACQUIRE))
        return;
    uintptr_t bit = fdtable_readiness_bit(fd);
    bool complete;
    do {
        proc_wake_q_t wake_q;
        proc_wake_q_init(&wake_q);
        wait_queue_collect_matching(&files->readiness_waiters,
                                    fdtable_waits_for_slot, &bit,
                                    PROC_WAKE_Q_CAPACITY, PROC_WAKE_EVENT,
                                    &wake_q, &complete);
        if (!wake_q.count)
            break;
        proc_wake_q_flush(&wake_q);
    } while (!complete);
}

static void fdtable_wake_global_close(void)
{
    wait_queue_wake_all(&fdtable_global_close_waiters, 0, PROC_WAKE_EVENT);
}

static bool fdtable_global_close_waiting(void)
{
    uint64_t flags = spin_lock_irqsave(&fdtable_global_close_waiters.lock);
    bool waiting = fdtable_global_close_waiters.head != NULL;
    spin_unlock_irqrestore(&fdtable_global_close_waiters.lock, flags);
    return waiting;
}

static void fdtable_wake_if_last_slot(vfile_t *vf)
{
    if (!vf || fdtable_file_has_open_slot(vf) ||
        !eventpoll_file_has_watch(vf))
        return;
    eventpoll_file_final_slot_closed(vf);
    if (fdtable_global_close_waiting())
        fdtable_wake_global_close();
}

/* Atomic allocation cannot enter reclaim while holding the table lock. All
 * slot/bitmap readers are serialized; no pointer escapes that lock. Growth moves
 * references without acquiring or dropping them, and failure changes nothing.
 * A single backing allocation owns both arrays and the aligned bitmap. */
static int fdtable_grow_locked(files_struct_t *files, size_t needed)
{
    if (needed <= files->capacity)
        return 0;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (needed > FDTABLE_FLAT_FILES)
        return -EMFILE;
    size_t flat_max = FDTABLE_FLAT_FILES;
#else
    size_t flat_max = MAX_FILES;
#endif
    if (needed > flat_max)
        return -EMFILE;
    size_t capacity = files->capacity;
    while (capacity < needed)
        capacity = capacity > flat_max / 2 ? flat_max : capacity * 2;
    size_t mask_offset = (capacity * (sizeof(vfile_t *) + sizeof(uint8_t)) + 7) & ~(size_t)7;
    vfile_t **slots = kmalloc_atomic(mask_offset + FDTABLE_WORDS(capacity) * sizeof(uint64_t));
    if (!slots)
        return -ENOMEM;
    uint8_t *cloexec = (uint8_t *)(slots + capacity);
    uint64_t *mask = (uint64_t *)((uint8_t *)slots + mask_offset);
    memset(slots, 0, mask_offset + FDTABLE_WORDS(capacity) * sizeof(uint64_t));
    memcpy(slots, files->fd, files->capacity * sizeof(*slots));
    memcpy(cloexec, files->cloexec, files->capacity);
    memcpy(mask, files->open_mask, FDTABLE_WORDS(files->capacity) * sizeof(*mask));
    vfile_t **old = files->fd;
    files->fd = slots;
    files->cloexec = cloexec;
    files->open_mask = mask;
    files->capacity = capacity;
    if (old != files->inline_fd)
        kfree(old);
    return 0;
}

static void fdtable_free_storage(files_struct_t *files)
{
#ifdef CONFIG_FDTABLE_CHUNKED
    slot_arena_destroy(&files->high);
#endif
    if (files->fd != files->inline_fd)
        kfree(files->fd);
    kfree(files);
}

static files_struct_t *fdtable_try_alloc_files(void)
{
    files_struct_t *files = kmalloc(sizeof(*files));
    if (!files)
        return NULL;
    memset(files, 0, sizeof(*files));
    spin_init(&files->lock);
    spin_set_debug(&files->lock, "files", files);
    wait_queue_init(&files->readiness_waiters);
    files->capacity = FDTABLE_INLINE_FILES;
    files->fd = files->inline_fd;
    files->cloexec = files->inline_cloexec;
    files->open_mask = files->inline_mask;
    memset(files->inline_fd, 0, sizeof(files->inline_fd));
    memset(files->inline_cloexec, 0, sizeof(files->inline_cloexec));
    memset(files->inline_mask, 0, sizeof(files->inline_mask));
    files->next_fd = 0;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_high_init(files) < 0) {
        kfree(files);
        return NULL;
    }
#endif
#ifdef CONFIG_DESKTOP_TABLE_BENCH
    files->bench_install_wait_worst = 0;
    files->bench_install_hold_worst = 0;
    files->bench_install_hold_total = 0;
    files->bench_install_count = 0;
    files->bench_lookup_wait_worst = 0;
    files->bench_lookup_hold_worst = 0;
    files->bench_lookup_hold_total = 0;
    files->bench_lookup_count = 0;
#endif
    refcount_set(&files->refcount, 1);
    files->owners = 1;
    files->release_owner_pid = -1;
    ktrace_fd("[FDDBG] files=%p lock=%p\n", (void *)files, (void *)&files->lock);
    return files;
}

static files_struct_t *fdtable_alloc_files(void)
{
    files_struct_t *files = fdtable_try_alloc_files();
    if (!files)
        panic("fdtable: no memory");
    return files;
}

/* Table that fd operations apply to when the caller has no current task:
 * the boot table, initialised on first use with stdio attached. */
static files_struct_t *fdtable_boot(void)
{
#ifdef CONFIG_FDTABLE_CHUNKED
    (void)fdtable_high_init(&fdtable_boot_files);
#endif
    if (!fdtable_boot_stdio_done) {
        spin_lock(&fdtable_boot_files.lock);
        if (!fdtable_boot_stdio_done) {
            files_struct_t *files = &fdtable_boot_files;
            for (int fd = 0; fd < 3 && fd < MAX_FILES; fd++) {
                vfile_t *s = devfs_create_stdio(fd);
                if (!s)
                    break;
                int result = fdtable_stdio_install_locked(files, fd, s);
                if (result < 0)
                    panic("fdtable_boot: stdio slot %d inconsistent (%d)",
                          fd, result);
            }
            fdtable_boot_stdio_done = true;
        }
        spin_unlock(&fdtable_boot_files.lock);
    }
    return &fdtable_boot_files;
}

static files_struct_t *fdtable_files(task_t *task)
{
    if (!task)
        return NULL;
    if (!task->files)
        task->files = fdtable_alloc_files();
    return (files_struct_t *)task->files;
}

/* The table fd operations resolve against: the current task's, or the boot
 * table when there is no current task (boot, IRQ before first task). */
static files_struct_t *fdtable_active_files(task_t *task)
{
    if (task)
        return fdtable_files(task);
    task_t *cur = proc_current();
    if (cur)
        return fdtable_files(cur);
    return fdtable_boot();
}



/* Drop one fd-slot reference and run the finalizer when it was the last. */
static int fdtable_slot_put(vfile_t *vf)
{
    if (!vf)
        return 0;
    if (vfile_put_ref_only(vf))
        return vfs_finalize_closed_vfile(vf);
    return 0;
}

/* A slot changes ownership inside its table lock. References retained for
 * readiness, mappings or in-flight I/O keep the vfile alive independently. */
static void fdtable_slot_attach(vfile_t *vf)
{
    __atomic_add_fetch(&vf->fd_slots, 1, __ATOMIC_RELEASE);
}

static void fdtable_slot_detach(vfile_t *vf)
{
    if (__atomic_fetch_sub(&vf->fd_slots, 1, __ATOMIC_RELEASE) == 0)
        panic("fdtable: detached vfile without an open slot");
}

static int fdtable_try_get_ref(vfile_t *vf)
{
#ifdef FDTABLE_HOST_TEST
    extern int fdtable_host_try_vfile_get(vfile_t *);
    return fdtable_host_try_vfile_get(vf);
#else
    vfile_get(vf);
    return 0;
#endif
}

static void fdtable_rust_get_slot(void *opaque)
{
    vfile_t *vf = opaque;
    vfile_get(vf);
    fdtable_slot_attach(vf);
}

static int fdtable_rust_try_get_slot(void *opaque)
{
    vfile_t *vf = opaque;
    int result = fdtable_try_get_ref(vf);
    if (result == 0)
        fdtable_slot_attach(vf);
    return result;
}

static void fdtable_rust_put_slot(void *opaque)
{
    vfile_t *vf = opaque;
    fdtable_slot_detach(vf);
    if (vfile_put_ref_only(vf))
        panic("fdtable clone rollback lost source slot pin");
}

static void fdtable_rust_unregister_fd(int fd)
{
    env_kind_unregister(fd);
}

static void fdtable_rust_get_table_ref(void *opaque)
{
    refcount_inc(&((files_struct_t *)opaque)->refcount);
}

/* Caller holds files->lock. Rust owns owner-count transitions while C keeps
 * the atomic refcount primitive and releases table refs after unlocking. */
static int fdtable_owner_acquire_locked(files_struct_t *files)
{
    return a20_fdtable_owner_acquire_rust(
        &files->owners, files, fdtable_rust_get_table_ref);
}

/* Caller holds files->lock. The caller drops the table ref after unlocking. */
static int fdtable_owner_release_locked(files_struct_t *files, int pid)
{
    return a20_fdtable_owner_release_rust(&files->owners,
                                          &files->release_owner_pid, pid);
}

static bool fdtable_owner_is_shared_locked(files_struct_t *files)
{
    return a20_fdtable_owner_is_shared_rust(files->owners) != 0;
}


/* Called with files->lock held. A full validation pass always precedes these
 * bulk transitions, so the C cursor cannot partially mutate a malformed
 * table before discovering corruption later in the scan. */
static int fdtable_validate_locked(files_struct_t *files)
{
    return a20_fdtable_validate_rust((void **)files->fd, files->cloexec,
                                     files->open_mask, files->capacity);
}

/* Source table lock is held and destination is private/unpublished. This
 * preflights all source metadata, then acquires refs transactionally. The
 * production vfile reference increment cannot fail; the host hook injects a
 * failure at each boundary to prove exact rollback. */
static int fdtable_clone_locked(files_struct_t *src, files_struct_t *dst)
{
    /* Every production clone destination comes from fdtable_try_alloc_files()
     * and starts with the empty-table search hint. */
    if (dst->next_fd != 0)
        return -EINVAL;
    int grown = fdtable_grow_locked(dst, src->capacity);
    if (grown < 0)
        return grown;
    int result = a20_fdtable_clone_checked_rust(
        (void **)src->fd, src->cloexec, src->open_mask, src->next_fd,
        (void **)dst->fd, dst->cloexec, dst->open_mask, &dst->next_fd,
        src->capacity, fdtable_rust_try_get_slot, fdtable_rust_put_slot);
#ifdef CONFIG_FDTABLE_CHUNKED
    if (result == 0)
        result = fdtable_high_clone(src, dst);
#endif
    return result;
}

static int fdtable_stdio_install_locked(files_struct_t *files, int fd,
                                        vfile_t *vf)
{
    return a20_fdtable_stdio_install_rust(
        (void **)files->fd, files->cloexec, files->open_mask,
        &files->next_fd, files->capacity, (size_t)fd, vf, fdtable_rust_get_slot);
}

static int fdtable_detach_next_locked(files_struct_t *files,
                                      bool cloexec_only, size_t start_fd,
                                      int *out_fd, vfile_t **out_vfile)
{
    int detached = a20_fdtable_detach_next_rust(
        (void **)files->fd, files->cloexec, files->open_mask,
        &files->next_fd, files->capacity, cloexec_only, start_fd, out_fd,
        (void **)out_vfile, fdtable_rust_unregister_fd);
    if (detached > 0)
        fdtable_slot_detach(*out_vfile);
    return detached;
}

static int fdtable_detach_bulk_locked(files_struct_t *files,
                                      bool cloexec_only, vfile_t **out,
                                      size_t capacity)
{
    int detached = a20_fdtable_detach_bulk_rust(
        (void **)files->fd, files->cloexec, files->open_mask,
        &files->next_fd, files->capacity, cloexec_only, (void **)out, capacity,
        fdtable_rust_unregister_fd);
    for (int i = 0; i < detached; i++)
        fdtable_slot_detach(out[i]);
    return detached;
}

static void fdtable_files_put(files_struct_t *files)
{
    if (!files || !refcount_dec_and_test(&files->refcount))
        return;

    /* Last reference: there can be no mutator or capacity change. Small
     * tables need only 512 bytes of stack scratch; large tables use the heap. */
    vfile_t *small_close[FDTABLE_INLINE_FILES];
    size_t close_capacity = files->capacity;
    vfile_t **to_close = close_capacity <= FDTABLE_INLINE_FILES ? small_close :
        kmalloc(sizeof(vfile_t *) * close_capacity);
    if (!to_close) {
        /* Detach one slot at a time without heap scratch. Drop the table lock
         * before notifying eventpoll or finalizing the detached file. */
        int cursor = 0;
        bool validated = false;
        for (;;) {
            uint64_t f = spin_lock_irqsave(&files->lock);
            if (!validated) {
                int valid = fdtable_validate_locked(files);
                if (valid < 0) {
                    spin_unlock_irqrestore(&files->lock, f);
                    panic("fdtable_files_put: inconsistent descriptor table (%d)",
                          valid);
                }
                validated = true;
            }
            int fd = -1;
            vfile_t *vf = NULL;
            int result = fdtable_detach_next_locked(files, false,
                                                     (size_t)cursor,
                                                     &fd, &vf);
            if (result < 0) {
                spin_unlock_irqrestore(&files->lock, f);
                panic("fdtable_files_put: detach failed (%d)", result);
            }
            spin_unlock_irqrestore(&files->lock, f);
            if (result == 0)
                break;
            cursor = fd + 1;
            if (files == &fdtable_boot_files)
                continue;
            fdtable_wake_if_last_slot(vf);
            if (files->release_owner_pid >= 0)
                vfs_release_process_file_locks(vf, files->release_owner_pid);
            fdtable_slot_put(vf);
        }
        if (files != &fdtable_boot_files) {
#ifdef CONFIG_FDTABLE_CHUNKED
            fdtable_high_release_all(files);
#endif
            fdtable_free_storage(files);
        }
        return;
    }
    uint64_t flags = spin_lock_irqsave(&files->lock);
    int close_count = fdtable_detach_bulk_locked(files, false, to_close,
                                                  close_capacity);
    if (close_count < 0) {
        spin_unlock_irqrestore(&files->lock, flags);
        if (to_close != small_close) kfree(to_close);
        panic("fdtable_files_put: bulk detach failed (%d)", close_count);
    }
    spin_unlock_irqrestore(&files->lock, flags);

    if (files != &fdtable_boot_files) {
        for (int i = 0; i < close_count; i++) {
            fdtable_wake_if_last_slot(to_close[i]);
            if (files->release_owner_pid >= 0)
                vfs_release_process_file_locks(to_close[i],
                                               files->release_owner_pid);
            fdtable_slot_put(to_close[i]);
        }
#ifdef CONFIG_FDTABLE_CHUNKED
        fdtable_high_release_all(files);
#endif
        fdtable_free_storage(files);
    }
    if (to_close != small_close) kfree(to_close);
}


static int fdtable_fd_limit(task_t *task)
{
    return a20_fdtable_fd_limit(task ? 1 : 0, task ? task->limits.nofile : 0,
                                MAX_FILES);
}

#ifdef CONFIG_DESKTOP_TABLE_BENCH
uint64_t fdtable_bench_memory_bytes(task_t *task)
{
    files_struct_t *files = task ? (files_struct_t *)task->files : NULL;
    if (!files)
        return 0;
    uint64_t bytes = sizeof(*files);
    if (files->fd != files->inline_fd) {
        size_t mask_offset =
            (files->capacity * (sizeof(vfile_t *) + sizeof(uint8_t)) + 7) & ~(size_t)7;
        bytes += mask_offset + FDTABLE_WORDS(files->capacity) * sizeof(uint64_t);
    }
#ifdef CONFIG_FDTABLE_CHUNKED
    bytes += slot_arena_memory_bytes(&files->high);
#endif
    return bytes;
}

void fdtable_bench_query(task_t *task, struct fdtable_bench_stats *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!task || !task->files)
        return;
    files_struct_t *files = (files_struct_t *)task->files;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    out->install_wait_worst = files->bench_install_wait_worst;
    out->install_hold_worst = files->bench_install_hold_worst;
    out->install_hold_total = files->bench_install_hold_total;
    out->install_count = files->bench_install_count;
    out->lookup_wait_worst = files->bench_lookup_wait_worst;
    out->lookup_hold_worst = files->bench_lookup_hold_worst;
    out->lookup_hold_total = files->bench_lookup_hold_total;
    out->lookup_count = files->bench_lookup_count;
    spin_unlock_irqrestore(&files->lock, flags);
}
#endif

/* Single source for the Linux descriptor ceiling.  The Rust rlimit policy
 * calls this instead of carrying its own 4096 constant, so chunked server
 * builds expose the same hard limit that fdtable allocation enforces. */
uint64_t a20_fdtable_max_files(void)
{
    return MAX_FILES;
}




void fdtable_init(task_t *task)
{
    if (!task)
        return;
    files_struct_t *replacement = fdtable_alloc_files();
    files_struct_t *old = fdtable_publish_private(task, replacement);
    if (old)
        fdtable_files_put(old);
    fdtable_init_stdio(task);
}

void fdtable_init_stdio(task_t *task)
{
    files_struct_t *files = fdtable_files(task);
    if (!files)
        return;
    for (int fd = 0; fd < 3 && fd < MAX_FILES; fd++) {
        vfile_t *s = devfs_create_stdio(fd);
        if (!s)
            continue;
        uint64_t flags = spin_lock_irqsave(&files->lock);
        int result = fdtable_stdio_install_locked(files, fd, s);
        spin_unlock_irqrestore(&files->lock, flags);
        if (result < 0)
            panic("fdtable_init_stdio: slot %d inconsistent (%d)", fd,
                  result);
    }
}

static files_struct_t *fdtable_pin_task_files(const task_t *task)
{
    if (!task)
        return NULL;
    task_t *mutable_task = (task_t *)task;
    uint64_t flags = spin_lock_irqsave(&mutable_task->park_lock);
    files_struct_t *files = (files_struct_t *)task->files;
    if (files)
        refcount_inc(&files->refcount);
    spin_unlock_irqrestore(&mutable_task->park_lock, flags);
    return files;
}

/* Acquire one files_struct task-owner reference while its task pointer is
 * stable. The returned reference is intended to be transferred to another
 * task's ->files pointer; NULL with result 0 means the source has no table. */
static files_struct_t *fdtable_acquire_task_files_owner(const task_t *task,
                                                        int *result)
{
    if (result)
        *result = 0;
    if (!task)
        return NULL;
    task_t *mutable_task = (task_t *)task;
    uint64_t task_flags = spin_lock_irqsave(&mutable_task->park_lock);
    files_struct_t *files = (files_struct_t *)task->files;
    if (files) {
        uint64_t files_flags = spin_lock_irqsave(&files->lock);
        int acquire_result = fdtable_owner_acquire_locked(files);
        spin_unlock_irqrestore(&files->lock, files_flags);
        if (acquire_result < 0) {
            if (result)
                *result = acquire_result;
            files = NULL;
        }
    }
    spin_unlock_irqrestore(&mutable_task->park_lock, task_flags);
    return files;
}

/* Publish a completed private table. The task park lock protects ->files;
 * owner metadata remains protected by the old table lock. The returned old
 * owner reference must be released after both locks are dropped. */
/* Caller holds task->park_lock; old table owner release nests its table lock. */
static files_struct_t *fdtable_publish_private_locked(
    task_t *task, files_struct_t *replacement)
{
    files_struct_t *old = (files_struct_t *)task->files;
    task->files = replacement;
    if (old) {
        uint64_t old_flags = spin_lock_irqsave(&old->lock);
        int remaining = fdtable_owner_release_locked(old, proc_task_tgid(task));
        if (remaining < 0) {
            spin_unlock_irqrestore(&old->lock, old_flags);
            panic("fdtable publish: invalid old owner count");
        }
        spin_unlock_irqrestore(&old->lock, old_flags);
    }
    return old;
}

static files_struct_t *fdtable_publish_private(task_t *task,
                                              files_struct_t *replacement)
{
    uint64_t flags = spin_lock_irqsave(&task->park_lock);
    files_struct_t *old = fdtable_publish_private_locked(task, replacement);
    spin_unlock_irqrestore(&task->park_lock, flags);
    return old;
}

int fdtable_copy_checked(task_t *dst, const task_t *src)
{
    if (!dst)
        return -EINVAL;
    if (!src)
        return -ESRCH;
    files_struct_t *src_files = fdtable_pin_task_files(src);
    if (!src_files)
        return -ESRCH;
    files_struct_t *dst_files = fdtable_try_alloc_files();
    if (!dst_files) {
        fdtable_files_put(src_files);
        return -ENOMEM;
    }

    /* The private table is already registered, including before it is
     * published in dst->files. Hold its lock while cloning so a retained-file
     * scan sees either the empty table or the complete inherited slot set.
     * dst->park_lock separately serializes replacement of the task pointer;
     * no tasklist lock participates in this operation. */
    uint64_t dst_flags = spin_lock_irqsave(&dst->park_lock);
    uint64_t flags = spin_lock_irqsave(&src_files->lock);
    uint64_t dst_file_flags = spin_lock_irqsave(&dst_files->lock);
    int result = fdtable_clone_locked(src_files, dst_files);
    spin_unlock_irqrestore(&dst_files->lock, dst_file_flags);
    spin_unlock_irqrestore(&src_files->lock, flags);
#ifdef FDTABLE_HOST_TEST
    extern void fdtable_host_after_clone_before_publish(task_t *,
                                                        const task_t *,
                                                        files_struct_t *);
    if (result == 0)
        fdtable_host_after_clone_before_publish(dst, src, dst_files);
#endif
    if (result < 0) {
        spin_unlock_irqrestore(&dst->park_lock, dst_flags);
        fdtable_files_put(dst_files);
        fdtable_files_put(src_files);
        return result;
    }

    files_struct_t *old_dst = fdtable_publish_private_locked(dst, dst_files);
    spin_unlock_irqrestore(&dst->park_lock, dst_flags);
    if (old_dst)
        fdtable_files_put(old_dst);
    fdtable_files_put(src_files);
    return 0;
}

void fdtable_copy(task_t *dst, const task_t *src)
{
    if (!dst)
        return;
    if (!src) {
        files_struct_t *files = fdtable_try_alloc_files();
        if (!files)
            panic("fdtable_copy: no memory");
        files_struct_t *old = fdtable_publish_private(dst, files);
        if (old)
            fdtable_files_put(old);
        fdtable_init_stdio(dst);
        return;
    }
    int result = fdtable_copy_checked(dst, src);
    if (result == -ESRCH) {
        /* Preserve the legacy empty-source behavior without reading
         * src->files outside src->park_lock. */
        files_struct_t *files = fdtable_try_alloc_files();
        if (!files)
            panic("fdtable_copy: no memory");
        files_struct_t *old = fdtable_publish_private(dst, files);
        if (old)
            fdtable_files_put(old);
        fdtable_init_stdio(dst);
        return;
    }
    if (result < 0)
        panic("fdtable_copy: checked copy failed (%d)", result);
}

void fdtable_share(task_t *dst, const task_t *src)
{
    if (!dst || !src || dst == src)
        return;
    int acquire_result = 0;
    files_struct_t *source = fdtable_acquire_task_files_owner(src,
                                                              &acquire_result);
    if (acquire_result < 0)
        return;
#ifdef FDTABLE_HOST_TEST
    extern void fdtable_host_after_share_acquire(task_t *, files_struct_t *);
    fdtable_host_after_share_acquire((task_t *)src, source);
#endif
    /* The source task owner is acquired before releasing dst's previous
     * owner. This keeps the table alive if src tears down between acquisition
     * and publication, and avoids an empty-table window in dst. */
    uint64_t flags = spin_lock_irqsave(&dst->park_lock);
    files_struct_t *old = (files_struct_t *)dst->files;
    dst->files = source;
    if (old) {
        uint64_t old_flags = spin_lock_irqsave(&old->lock);
        int remaining = fdtable_owner_release_locked(old, dst->pid);
        spin_unlock_irqrestore(&old->lock, old_flags);
        if (remaining < 0) {
            spin_unlock_irqrestore(&dst->park_lock, flags);
            panic("fdtable_share: invalid destination owner count");
        }
    }
    spin_unlock_irqrestore(&dst->park_lock, flags);
    if (old)
        fdtable_files_put(old);
}

int fdtable_unshare(task_t *task)
{
    if (!task)
        return -ESRCH;
    files_struct_t *old = fdtable_pin_task_files(task);
    if (!old)
        return -EBADF;
    uint64_t owner_flags = spin_lock_irqsave(&old->lock);
    bool shared = fdtable_owner_is_shared_locked(old);
    spin_unlock_irqrestore(&old->lock, owner_flags);
    if (!shared) {
        fdtable_files_put(old);
        return 0;
    }

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
    if (__atomic_load_n(&fdtable_unshare_test_fail, __ATOMIC_ACQUIRE)) {
        fdtable_files_put(old);
        return -ENOMEM;
    }
#endif

    files_struct_t *files = fdtable_try_alloc_files();
    if (!files) {
        fdtable_files_put(old);
        return -ENOMEM;
    }
    uint64_t flags = spin_lock_irqsave(&old->lock);
    uint64_t new_flags = spin_lock_irqsave(&files->lock);
    int clone_result = fdtable_clone_locked(old, files);
    spin_unlock_irqrestore(&files->lock, new_flags);
    spin_unlock_irqrestore(&old->lock, flags);
    if (clone_result < 0) {
        fdtable_files_put(files);
        fdtable_files_put(old);
        return clone_result;
    }
    /* The swap is the task's own park_lock critical section; the owner count
     * on the retired table stays under that table's lock. */
    uint64_t task_flags = spin_lock_irqsave(&task->park_lock);
    if (task->files != old) {
        spin_unlock_irqrestore(&task->park_lock, task_flags);
        fdtable_files_put(files);
        fdtable_files_put(old);
        return -EAGAIN;
    }
    uint64_t old_flags = spin_lock_irqsave(&old->lock);
    int remaining = fdtable_owner_release_locked(old, proc_task_tgid(task));
    if (remaining < 0) {
        spin_unlock_irqrestore(&old->lock, old_flags);
        spin_unlock_irqrestore(&task->park_lock, task_flags);
        fdtable_files_put(files);
        fdtable_files_put(old);
        return -EAGAIN;
    }
    task->files = files;
    spin_unlock_irqrestore(&old->lock, old_flags);
    spin_unlock_irqrestore(&task->park_lock, task_flags);
    /* Drop the replaced task-owner reference and then our source pin. */
    fdtable_files_put(old);
    fdtable_files_put(old);
    return 0;
}

void fdtable_release_files(task_t *task)
{
    if (!task || !task->files)
        return;
    uint64_t flags = spin_lock_irqsave(&task->park_lock);
    files_struct_t *files = (files_struct_t *)task->files;
    task->files = NULL;
    if (files) {
        uint64_t files_flags = spin_lock_irqsave(&files->lock);
        int remaining = fdtable_owner_release_locked(files, proc_task_tgid(task));
        spin_unlock_irqrestore(&files->lock, files_flags);
        if (remaining < 0) {
            spin_unlock_irqrestore(&task->park_lock, flags);
            panic("fdtable_release_files: invalid owner count");
        }
    }
    spin_unlock_irqrestore(&task->park_lock, flags);
    fdtable_files_put(files);
}

void fdtable_close_all(task_t *task)
{
    if (!task)
        return;
    /* Genuine per-task teardown, reached from process exit and from
     * proc_destroy_task().  It drops the mount-namespace reference, which
     * mntns_release_task() NULLs, so both paths reaching it is safe. */
    mntns_release_task(task);
    /* Same hook for the pid namespace: the task's ids in every container it
     * is a member of must come back as soon as the task is gone, or a long
     * running container would leak ids until PIDNS_CHILD_MAX. */
    pidns_release_task(task);
    /* And the user namespace reference, on the same reasoning: a namespace
     * that outlives its last task would keep its parent pinned. */
    resource_ns_release_task(task);
    userns_release_task(task);
    nsproxy_task_release(task);
    /* Release the per-process root/cwd references.  Idempotent, so the
     * exit and destroy paths that both reach this hook are safe. */
    vfs_task_fs_pins_release(task);
    /* The descriptor table itself is the other half, and is separable: a
     * task that is giving its table away rather than going away wants the
     * files without the namespaces (see fdtable_share()). */
    fdtable_release_files(task);
}

void fdtable_close_on_exec(task_t *task)
{
    files_struct_t *files = fdtable_files(task);
    if (!files)
        return;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    /* Size scratch while holding the table lock; bulk detach completes
     * before unlock, so concurrent growth cannot invalidate its capacity. */
    vfile_t *small_close[FDTABLE_INLINE_FILES];
    size_t close_capacity = files->capacity;
    vfile_t **to_close = close_capacity <= FDTABLE_INLINE_FILES ? small_close :
        kmalloc_atomic(sizeof(vfile_t *) * close_capacity);
    if (!to_close) {
        int valid = fdtable_validate_locked(files);
        if (valid < 0) {
            spin_unlock_irqrestore(&files->lock, flags);
            panic("fdtable_close_on_exec: inconsistent descriptor table (%d)",
                  valid);
        }
        int cursor = 0;
        bool closed_any = false;
        for (;;) {
            int fd = -1;
            vfile_t *vf = NULL;
            int result = fdtable_detach_next_locked(files, true,
                                                     (size_t)cursor,
                                                     &fd, &vf);
            if (result < 0) {
                spin_unlock_irqrestore(&files->lock, flags);
                panic("fdtable_close_on_exec: detach failed (%d)", result);
            }
            if (result == 0) {
                spin_unlock_irqrestore(&files->lock, flags);
                break;
            }
            cursor = fd + 1;
            spin_unlock_irqrestore(&files->lock, flags);
            /* OOM cursor cleanup keeps only this detached reference on the
             * stack; notify eventpoll and finalize outside files_struct.lock. */
            wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
            fdtable_wake_if_last_slot(vf);
            vfs_release_process_file_locks(vf, proc_task_tgid(task));
            fdtable_slot_put(vf);
            closed_any = true;
            flags = spin_lock_irqsave(&files->lock);
        }
        if (closed_any) {
            wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
        }
        fdtable_init_stdio(task);
        return;
    }
    int close_count = fdtable_detach_bulk_locked(files, true, to_close,
                                                  close_capacity);
    if (close_count < 0) {
        spin_unlock_irqrestore(&files->lock, flags);
        if (to_close != small_close) kfree(to_close);
        panic("fdtable_close_on_exec: bulk detach failed (%d)", close_count);
    }
    spin_unlock_irqrestore(&files->lock, flags);
    if (close_count) {
        wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
    }
    for (int i = 0; i < close_count; i++) {
        fdtable_wake_if_last_slot(to_close[i]);
        vfs_release_process_file_locks(to_close[i], proc_task_tgid(task));
        fdtable_slot_put(to_close[i]);
    }
    if (to_close != small_close) kfree(to_close);
#ifdef CONFIG_FDTABLE_CHUNKED
    for (;;) {
        uint64_t f = spin_lock_irqsave(&files->lock);
        int fd = fdtable_high_find_cloexec(files);
        vfile_t *vf = fd >= 0 ? fdtable_high_detach(files, fd, NULL) : NULL;
        if (vf)
            fdtable_slot_detach(vf);
        spin_unlock_irqrestore(&files->lock, f);
        if (!vf)
            break;
        wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
        fdtable_wake_if_last_slot(vf);
        vfs_release_process_file_locks(vf, proc_task_tgid(task));
        fdtable_slot_put(vf);
    }
#endif
    fdtable_init_stdio(task);
}

void fdtable_close_all_fds(task_t *task)
{
    files_struct_t *files = fdtable_active_files(task);
    if (!files)
        return;

    vfile_t *small_close[FDTABLE_INLINE_FILES];
    size_t capacity = files->capacity;
    vfile_t **batch = capacity <= FDTABLE_INLINE_FILES
                          ? small_close
                          : kmalloc_atomic(sizeof(vfile_t *) * capacity);
    if (batch) {
        uint64_t flags = spin_lock_irqsave(&files->lock);
        int count = fdtable_detach_bulk_locked(files, false, batch, capacity);
        spin_unlock_irqrestore(&files->lock, flags);
        if (count < 0)
            panic("fdtable_close_all_fds: bulk detach failed (%d)", count);
        if (count) {
            wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
            for (int i = 0; i < count; i++) {
                fdtable_wake_if_last_slot(batch[i]);
                vfs_release_process_file_locks(batch[i], proc_task_tgid(task));
                fdtable_slot_put(batch[i]);
            }
        }
        if (batch != small_close)
            kfree(batch);
    } else {
        int cursor = 0;
        for (;;) {
            uint64_t flags = spin_lock_irqsave(&files->lock);
            int fd = -1;
            vfile_t *vf = NULL;
            int result = fdtable_detach_next_locked(files, false,
                                                     (size_t)cursor,
                                                     &fd, &vf);
            spin_unlock_irqrestore(&files->lock, flags);
            if (result < 0)
                panic("fdtable_close_all_fds: detach failed (%d)", result);
            if (result == 0)
                break;
            cursor = fd + 1;
            wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
            fdtable_wake_if_last_slot(vf);
            vfs_release_process_file_locks(vf, proc_task_tgid(task));
            fdtable_slot_put(vf);
        }
    }

#ifdef CONFIG_FDTABLE_CHUNKED
    uint32_t high_cursor = 0;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&files->lock);
        vfile_t *vf = fdtable_high_detach_any(files, &high_cursor);
        spin_unlock_irqrestore(&files->lock, flags);
        if (!vf)
            break;
        wait_queue_wake_all(&files->readiness_waiters, 0, PROC_WAKE_EVENT);
        fdtable_wake_if_last_slot(vf);
        vfs_release_process_file_locks(vf, proc_task_tgid(task));
        fdtable_slot_put(vf);
    }
#endif
}

int fdtable_get(task_t *task, int fd)
{
    if (fd < 0 || fd >= MAX_FILES)
        return -EBADF;
    files_struct_t *files;
    if (task)
        files = (files_struct_t *)task->files;
    else {
        task_t *cur = proc_current();
        if (cur)
            files = (files_struct_t *)cur->files;
        else
            files = fdtable_boot();
    }
    if (!files)
        return -EBADF;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    int r;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(fd))
        r = fdtable_high_get(files, fd, NULL) ? fd : -EBADF;
    else
#endif
        r = (size_t)fd < files->capacity && files->fd[fd] ? fd : -EBADF;
    spin_unlock_irqrestore(&files->lock, flags);
    return r;
}

int fdtable_get_current(int fd)
{
    return fdtable_get(proc_current(), fd);
}

wait_queue_t *fdtable_current_readiness_queue(void)
{
    task_t *task = proc_current();
    files_struct_t *files = task ? (files_struct_t *)task->files
                                 : fdtable_boot();
    return files ? &files->readiness_waiters : NULL;
}

wait_queue_t *fdtable_global_close_readiness_queue(void)
{
    return &fdtable_global_close_waiters;
}

static vfile_t *fdtable_lookup_locked(files_struct_t *files, int fd,
                                      int *cloexec_out, vfile_t *expected,
                                      uint64_t identity)
{
    vfile_t *vf = NULL;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(fd)) {
        vf = fdtable_high_get(files, fd, cloexec_out);
    } else
#endif
    {
        vf = (size_t)fd < files->capacity ? files->fd[fd] : NULL;
        if (vf && cloexec_out)
            *cloexec_out = files->cloexec[fd] != 0;
    }
    if (!vf)
        return NULL;
    if (expected)
        return vf == expected && vf->identity == identity ? vf : NULL;
    vfile_get(vf);
    return vf;
}

static vfile_t *fdtable_lookup_file(task_t *task, int fd, int *cloexec_out,
                                    vfile_t *expected, uint64_t identity)
{
    if (fd < 0 || fd >= MAX_FILES)
        return NULL;
    task_t *cur = proc_current();
    bool is_self = (!task || task == cur);
    if (!task)
        task = cur;
    if (task) {
#if !defined(FDTABLE_HOST_TEST) && !defined(CONFIG_DESKTOP_TABLE_BENCH)
        /* Only a task itself replaces or retires its own ->files pointer
         * (exec/unshare/exit), so self lookups can take files->lock directly
         * without contending on task->park_lock. Cross-task lookups keep
         * task->park_lock to borrow task->files safely. */
        if (is_self) {
            files_struct_t *files = (files_struct_t *)task->files;
            if (!files)
                return NULL;
            uint64_t flags = spin_lock_irqsave(&files->lock);
            vfile_t *vf = fdtable_lookup_locked(files, fd, cloexec_out,
                                                expected, identity);
            spin_unlock_irqrestore(&files->lock, flags);
            return vf;
        }
#else
        (void)is_self;
#endif
        /* park_lock protects the task's ownership of the descriptor table.
         * Resolve the slot while it is borrowed, then release both locks
         * with only the requested file reference retained. */
        uint64_t task_flags = spin_lock_irqsave(&task->park_lock);
        files_struct_t *files = (files_struct_t *)task->files;
        vfile_t *vf = NULL;
        if (files) {
#ifdef CONFIG_DESKTOP_TABLE_BENCH
            uint64_t bench_wait_start = timer_get_ticks();
#endif
            spin_lock(&files->lock);
#ifdef CONFIG_DESKTOP_TABLE_BENCH
            uint64_t bench_hold_start = timer_get_ticks();
#endif
            vf = fdtable_lookup_locked(files, fd, cloexec_out, expected, identity);
#ifdef CONFIG_DESKTOP_TABLE_BENCH
            uint64_t bench_wait = bench_hold_start - bench_wait_start;
            uint64_t bench_hold = timer_get_ticks() - bench_hold_start;
            if (bench_wait > files->bench_lookup_wait_worst)
                files->bench_lookup_wait_worst = bench_wait;
            if (bench_hold > files->bench_lookup_hold_worst)
                files->bench_lookup_hold_worst = bench_hold;
            files->bench_lookup_hold_total += bench_hold;
            files->bench_lookup_count++;
#endif
            spin_unlock(&files->lock);
        }
        spin_unlock_irqrestore(&task->park_lock, task_flags);
        return vf;
    }

    files_struct_t *files = fdtable_boot();
    uint64_t flags = spin_lock_irqsave(&files->lock);
    vfile_t *vf = fdtable_lookup_locked(files, fd, cloexec_out, expected, identity);
    spin_unlock_irqrestore(&files->lock, flags);
    return vf;
}

bool fdtable_current_matches_file(int fd, vfile_t *vf, uint64_t identity)
{
    return vf && fdtable_lookup_file(NULL, fd, NULL, vf, identity) != NULL;
}

struct vfile *fdtable_get_file_ref(task_t *task, int fd, int *cloexec_out)
{
    return fdtable_lookup_file(task, fd, cloexec_out, NULL, 0);
}

int fdtable_next_open(task_t *task, int start_fd, int *out_fd,
                      vfile_t **out_vf)
{
    if (!out_fd || !out_vf)
        return -EINVAL;
    *out_fd = -1;
    *out_vf = NULL;
    if (start_fd < 0)
        start_fd = 0;
    if (start_fd >= MAX_FILES)
        return 0;
    if (!task)
        task = proc_current();

    int found = 0;
    if (task) {
        uint64_t task_flags = spin_lock_irqsave(&task->park_lock);
        files_struct_t *files = (files_struct_t *)task->files;
        if (files) {
            spin_lock(&files->lock);
            for (size_t fd = (size_t)start_fd; fd < files->capacity; fd++) {
                vfile_t *vf = files->fd[fd];
                if (!vf)
                    continue;
                vfile_get(vf);
                *out_fd = (int)fd;
                *out_vf = vf;
                found = 1;
                break;
            }
#ifdef CONFIG_FDTABLE_CHUNKED
            if (!found && (size_t)start_fd < MAX_FILES)
                found = fdtable_high_next(files, start_fd, out_fd, out_vf);
#endif
            spin_unlock(&files->lock);
        }
        spin_unlock_irqrestore(&task->park_lock, task_flags);
        return found;
    }

    files_struct_t *files = fdtable_boot();
    uint64_t flags = spin_lock_irqsave(&files->lock);
    for (size_t fd = (size_t)start_fd; fd < files->capacity; fd++) {
        vfile_t *vf = files->fd[fd];
        if (!vf)
            continue;
        vfile_get(vf);
        *out_fd = (int)fd;
        *out_vf = vf;
        found = 1;
        break;
    }
#ifdef CONFIG_FDTABLE_CHUNKED
    if (!found && (size_t)start_fd < MAX_FILES)
        found = fdtable_high_next(files, start_fd, out_fd, out_vf);
#endif
    spin_unlock_irqrestore(&files->lock, flags);
    return found;
}

vfile_t *fdtable_get_current_file_ref(int fd)
{
    return fdtable_get_file_ref(NULL, fd, NULL);
}

int fdtable_get_current_file_pair(int first_fd, int second_fd,
                                  vfile_t **first_out, vfile_t **second_out)
{
    if (first_fd < 0 || first_fd >= MAX_FILES ||
        second_fd < 0 || second_fd >= MAX_FILES)
        return -EBADF;

    task_t *task = proc_current();
    files_struct_t *files = task ? NULL : fdtable_boot();
    spinlock_t *outer = task ? &task->park_lock : &files->lock;
    uint64_t flags = spin_lock_irqsave(outer);
    if (task) {
        files = (files_struct_t *)task->files;
        if (files)
            spin_lock(&files->lock);
    }
    int result = -EBADF;
    if (files) {
        vfile_t *first = NULL, *second = NULL;
#ifdef CONFIG_FDTABLE_CHUNKED
        if (fdtable_fd_is_high(first_fd) || fdtable_fd_is_high(second_fd)) {
            first = fdtable_high_get(files, first_fd, NULL);
            second = fdtable_high_get(files, second_fd, NULL);
        } else
#endif
        if ((size_t)first_fd < files->capacity &&
            (size_t)second_fd < files->capacity) {
            first = files->fd[first_fd];
            second = files->fd[second_fd];
        }
        if (first && second) {
            vfile_get(first);
            vfile_get(second);
            *first_out = first;
            *second_out = second;
            result = 0;
        }
    }
    if (task && files)
        spin_unlock(&files->lock);
    spin_unlock_irqrestore(outer, flags);
    return result;
}

int fdtable_with_current_vfile(int local_fd, vfile_t *expected_vf,
                               int (*callback)(vfile_t *, void *),
                               void *context)
{
    if (local_fd < 0 || local_fd >= MAX_FILES || !expected_vf || !callback)
        return -EBADF;

    task_t *task = proc_current();
    files_struct_t *files;
    bool files_pinned = false;
    if (task) {
        /* Pin the table before dropping park_lock so concurrent exec/unshare
         * cannot retire its storage while this operation waits for files.lock. */
        uint64_t task_flags = spin_lock_irqsave(&task->park_lock);
        files = (files_struct_t *)task->files;
        if (files && !refcount_inc_not_zero(&files->refcount))
            files = NULL;
        files_pinned = files != NULL;
        spin_unlock_irqrestore(&task->park_lock, task_flags);
    } else {
        /* The boot table is pinned for kernel lifetime. Initialization occurs
         * only on this no-task operation path, never in a readiness query. */
        files = fdtable_boot();
    }
    if (!files)
        return -EBADF;

    /* Lock order: task->park_lock (released above), then files->lock, then the
     * callback may take envelope.lock. No caller may acquire files->lock while
     * holding envelope.lock. The callback must not allocate, sleep, copy user
     * data, signal tasks, or invoke VFS. expected_vf is caller-pinned. */
    uint64_t flags = spin_lock_irqsave(&files->lock);
    vfile_t *vf;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(local_fd))
        vf = fdtable_high_get(files, local_fd, NULL);
    else
#endif
        vf = (size_t)local_fd < files->capacity ? files->fd[local_fd] : NULL;
    int result = (!vf || vf != expected_vf || vf->identity != expected_vf->identity)
                     ? -EBADF
                     : callback(vf, context);
    spin_unlock_irqrestore(&files->lock, flags);
    if (files_pinned)
        fdtable_files_put(files);
    return result;
}

bool fdtable_current_has_free_slot(void)
{
    task_t *task = proc_current();
    files_struct_t *files = fdtable_active_files(task);
    if (!files)
        return false;
    uint64_t lock_flags = spin_lock_irqsave(&files->lock);
    int limit = fdtable_fd_limit(task);
    bool free = false;
    if (limit > 0) {
        int fd = a20_fdtable_find_free_rust(files->open_mask,
                                            files->capacity, 0);
        free = (fd >= 0 && fd < limit) || files->capacity < (size_t)limit;
#ifdef CONFIG_FDTABLE_CHUNKED
        if (!free && limit > FDTABLE_FLAT_FILES)
            free = fdtable_high_find_free(
                       files, fdtable_high_search_start(files, FDTABLE_FLAT_FILES),
                       limit) >= 0;
#endif
    }
    spin_unlock_irqrestore(&files->lock, lock_flags);
    return free;
}

int fdtable_install_vfile(task_t *task, vfile_t *vf, int flags)
{
    if (!vf)
        return -EBADF;
    files_struct_t *files = fdtable_active_files(task);
    if (!files)
        return -ESRCH;
#ifdef CONFIG_DESKTOP_TABLE_BENCH
    uint64_t bench_wait_start = timer_get_ticks();
#endif
    uint64_t lock_flags = spin_lock_irqsave(&files->lock);
#ifdef CONFIG_DESKTOP_TABLE_BENCH
    uint64_t bench_hold_start = timer_get_ticks();
#endif
    int limit = fdtable_fd_limit(task);
    int fd;
    /* Preserve the inherited search hint when it lies beyond inline storage. */
    if (files->next_fd >= (int)files->capacity && files->next_fd < limit) {
        fd = fdtable_grow_locked(files, (size_t)files->next_fd + 1);
        if (fd < 0 && fd != -EMFILE) {
            spin_unlock_irqrestore(&files->lock, lock_flags);
            return fd;
        }
    }
    for (;;) {
        fd = a20_fdtable_install_rust((void **)files->fd, files->cloexec,
                                      files->open_mask, &files->next_fd,
                                      files->capacity, (size_t)limit, vf,
                                      (flags & O_CLOEXEC) != 0);
        if (fd != -EMFILE || files->capacity >= (size_t)limit)
            break;
        fd = fdtable_grow_locked(files, files->capacity + 1);
        if (fd < 0)
            break;
    }
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fd == -EMFILE && limit > FDTABLE_FLAT_FILES)
        fd = fdtable_high_install(
            files, fdtable_high_search_start(files, FDTABLE_FLAT_FILES),
            limit, vf, (flags & O_CLOEXEC) != 0);
#endif
    if (fd >= 0) {
        /* Reference semantics: the slot TAKES OVER the caller's reference.
         * On failure the caller keeps it.  A close then drops exactly one
         * reference per slot. */
        fdtable_slot_attach(vf);
#ifdef CONFIG_DESKTOP_TABLE_BENCH
        uint64_t bench_wait = bench_hold_start - bench_wait_start;
        uint64_t bench_hold = timer_get_ticks() - bench_hold_start;
        if (bench_wait > files->bench_install_wait_worst)
            files->bench_install_wait_worst = bench_wait;
        if (bench_hold > files->bench_install_hold_worst)
            files->bench_install_hold_worst = bench_hold;
        files->bench_install_hold_total += bench_hold;
        files->bench_install_count++;
#endif
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return fd;
    }
#ifdef CONFIG_DESKTOP_TABLE_BENCH
    {
        uint64_t bench_wait = bench_hold_start - bench_wait_start;
        uint64_t bench_hold = timer_get_ticks() - bench_hold_start;
        if (bench_wait > files->bench_install_wait_worst)
            files->bench_install_wait_worst = bench_wait;
        if (bench_hold > files->bench_install_hold_worst)
            files->bench_install_hold_worst = bench_hold;
        files->bench_install_hold_total += bench_hold;
        files->bench_install_count++;
    }
#endif
    spin_unlock_irqrestore(&files->lock, lock_flags);
    return fd;
}

int fdtable_install_current_vfile(vfile_t *vf, int flags)
{
    return fdtable_install_vfile(proc_current(), vf, flags);
}

int fdtable_install_at(task_t *task, int fd, vfile_t *vf, int flags)
{
    if (!vf || fd < 0 || fd >= MAX_FILES)
        return -EBADF;
    files_struct_t *files = fdtable_active_files(task);
    if (!files)
        return -ESRCH;
    int limit = fdtable_fd_limit(task);
    if (fd >= limit)
        return -EMFILE;

    uint64_t lock_flags = spin_lock_irqsave(&files->lock);
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(fd)) {
        int r = fdtable_high_publish(files, fd, vf, (flags & O_CLOEXEC) != 0);
        if (r < 0) {
            spin_unlock_irqrestore(&files->lock, lock_flags);
            return r;
        }
        fdtable_slot_attach(vf);
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return 0;
    }
#endif
    int grow = fdtable_grow_locked(files, (size_t)fd + 1);
    if (grow < 0) {
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return grow;
    }
    if (files->fd[fd]) {
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return -EBADF;
    }
    files->fd[fd] = vf;
    files->cloexec[fd] = (flags & O_CLOEXEC) != 0;
    (void)a20_fdtable_mark_alloc_rust(files->open_mask, &files->next_fd,
                                      files->capacity, fd);
    fdtable_slot_attach(vf);
    spin_unlock_irqrestore(&files->lock, lock_flags);
    return 0;
}

int fdtable_install_at_current(int fd, vfile_t *vf, int flags)
{
    return fdtable_install_at(proc_current(), fd, vf, flags);
}

int fdtable_close(task_t *task, int fd)
{
    if (!task || !task->files)
        return -EBADF;
    return fdtable_close_files((files_struct_t *)task->files, fd, proc_task_tgid(task));
}

/*
 * Release one descriptor slot in @files.  Split out of fdtable_close() because
 * a descriptor opened with no current task lands in the boot table rather than
 * in any task's files_struct, and that slot has to be releasable too -- see
 * fdtable_close_active().  @pid is used only for tracing and to scope the
 * per-process file locks; the boot table passes 0.
 */
int fdtable_close_files(files_struct_t *files, int fd, int pid)
{
    return fdtable_close_files_if_file(files, fd, pid, NULL);
}

int fdtable_close_files_if_file(files_struct_t *files, int fd, int pid,
                                vfile_t *expected_vf)
{
    if (!files || fd < 0 || fd >= MAX_FILES)
        return -EBADF;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    vfile_t *vf = NULL;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(fd)) {
        vf = fdtable_high_detach(files, fd, expected_vf);
        if (!vf) {
            spin_unlock_irqrestore(&files->lock, flags);
            return -EBADF;
        }
        fdtable_slot_detach(vf);
    } else
#endif
    {
        int detach_result = expected_vf ?
            a20_fdtable_detach_if_rust((void **)files->fd, files->cloexec,
                                       files->open_mask, &files->next_fd,
                                       files->capacity, fd, expected_vf, (void **)&vf) :
            a20_fdtable_detach_rust((void **)files->fd, files->cloexec,
                                    files->open_mask, &files->next_fd,
                                    files->capacity, fd, (void **)&vf);
        if (detach_result < 0) {
            spin_unlock_irqrestore(&files->lock, flags);
            return detach_result;
        }
        fdtable_slot_detach(vf);
    }
    spin_unlock_irqrestore(&files->lock, flags);
    /* Drop the envelope class registry entry for this slot before it can be
     * handed to a new descriptor.  env_kind_of() keys on the fd NUMBER, so a
     * byte left behind would classify the next occupant of this slot as the
     * descriptor that just left. */
    env_kind_unregister(fd);
    fdtable_notify_replaced_slot(files, fd);
    fdtable_wake_if_last_slot(vf);
    ktrace_fd("[FD] close: pid=%d lfd=%d\n", pid, fd);
    vfs_release_process_file_locks(vf, pid);
    /* The slot is already detached and locks are released. Report final-close
     * errors without restoring or touching a possible replacement slot. */
    return fdtable_slot_put(vf);
}

int fdtable_close_current(int fd)
{
    return fdtable_close(proc_current(), fd);
}

int fdtable_close_if_file(task_t *task, int fd, vfile_t *expected_vf)
{
    if (!task || !task->files)
        return -EBADF;
    return fdtable_close_files_if_file((files_struct_t *)task->files, fd,
                                       proc_task_tgid(task), expected_vf);
}

int fdtable_close_current_if_file(int fd, vfile_t *expected_vf)
{
    return fdtable_close_if_file(proc_current(), fd, expected_vf);
}

#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
int fdtable_test_replace_current_if_file(int fd, vfile_t *expected_vf,
                                         vfile_t *replacement_vf)
{
    task_t *task = proc_current();
    if (!task || !expected_vf || !replacement_vf || fd < 0 ||
        fd >= MAX_FILES)
        return -EINVAL;
    files_struct_t *files = fdtable_active_files(task);
    if (!files)
        return -EBADF;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    if ((size_t)fd >= files->capacity || files->fd[fd] != expected_vf ||
        files->fd[fd]->identity != expected_vf->identity) {
        spin_unlock_irqrestore(&files->lock, flags);
        return -EBADF;
    }
    uint8_t cloexec = files->cloexec[fd];
    vfile_get(replacement_vf);
    fdtable_slot_attach(replacement_vf);
    files->fd[fd] = replacement_vf;
    fdtable_slot_detach(expected_vf);
    files->cloexec[fd] = cloexec;
    spin_unlock_irqrestore(&files->lock, flags);

    env_kind_unregister(fd);
    fdtable_notify_replaced_slot(files, fd);
    fdtable_wake_if_last_slot(expected_vf);
    vfs_release_process_file_locks(expected_vf, proc_task_tgid(task));
    return fdtable_slot_put(expected_vf);
}
#endif

/* Release a slot in whichever table the caller is actually using.  With no
 * current task that is the boot table, which has no owning task, so
 * fdtable_close() cannot express it -- the slot used to survive the close,
 * leaving a permanently occupied slot and an unreleased vfile reference behind
 * for every descriptor opened before the first task existed. */
int fdtable_close_active(int fd)
{
    task_t *cur = proc_current();
    if (cur)
        return fdtable_close(cur, fd);
    return fdtable_close_files(fdtable_boot(), fd, 0);
}

int fdtable_dup(task_t *task, int oldfd, int minfd, int flags)
{
    if (!task)
        return -ESRCH;
    files_struct_t *files = (files_struct_t *)task->files;
    if (!files)
        return -EBADF;
    if (flags & ~O_CLOEXEC)
        return -EINVAL;
    if (oldfd < 0 || oldfd >= MAX_FILES)
        return -EBADF;
    if (minfd < 0)
        minfd = 0;
    uint64_t lock_flags = spin_lock_irqsave(&files->lock);
    int limit = fdtable_fd_limit(task);
    int fd;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(oldfd)) {
        vfile_t *old = fdtable_high_get(files, oldfd, NULL);
        if (!old) {
            spin_unlock_irqrestore(&files->lock, lock_flags);
            return -EBADF;
        }
        int start = fdtable_high_search_start(files, minfd);
        fd = fdtable_high_find_free(files, start, limit);
        int pub = fd >= 0 ? fdtable_high_publish(files, fd, old,
                                                (flags & O_CLOEXEC) != 0) : -1;
        if (fd >= 0 && pub >= 0) {
            vfile_get(old);
            fdtable_slot_attach(old);
        } else {
            fd = fd < 0 ? fd : -ENOMEM;
        }
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return fd;
    }
#endif
    for (;;) {
        fd = a20_fdtable_dup_rust((void **)files->fd, files->cloexec,
                                  files->open_mask, &files->next_fd,
                                  files->capacity, (size_t)limit, oldfd, minfd,
                                  (flags & O_CLOEXEC) != 0,
                                  fdtable_rust_get_slot);
        if (fd != -EMFILE || minfd >= limit || files->capacity >= (size_t)limit)
            break;
        size_t needed = (size_t)minfd >= files->capacity ? (size_t)minfd + 1 :
                                                                       files->capacity + 1;
        fd = fdtable_grow_locked(files, needed);
        if (fd < 0)
            break;
    }
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fd == -EMFILE && limit > FDTABLE_FLAT_FILES) {
        vfile_t *old = (size_t)oldfd < files->capacity ? files->fd[oldfd] : NULL;
        int start = fdtable_high_search_start(files, minfd);
        if (old) {
            fd = fdtable_high_find_free(files, start, limit);
            if (fd >= 0) {
                vfile_get(old);
                fdtable_slot_attach(old);
                if (fdtable_high_publish(files, fd, old,
                                         (flags & O_CLOEXEC) != 0) < 0) {
                    fdtable_slot_detach(old);
                    vfs_put_file(old);
                    fd = -ENOMEM;
                }
            }
        }
    }
#endif
    spin_unlock_irqrestore(&files->lock, lock_flags);
    return fd;
}

int fdtable_dup_current(int oldfd, int minfd, int flags)
{
    return fdtable_dup(proc_current(), oldfd, minfd, flags);
}

static int fdtable_dup_to_common(task_t *task, int oldfd, int newfd, int flags,
                                 bool is_dup2)
{
    if (!task)
        return -ESRCH;
    files_struct_t *files = (files_struct_t *)task->files;
    if (!files)
        return -EBADF;
    if (flags & ~O_CLOEXEC)
        return -EINVAL;
    if (oldfd < 0 || oldfd >= MAX_FILES || newfd < 0 || newfd >= MAX_FILES)
        return -EBADF;
    if (is_dup2 && oldfd == newfd) {
        uint64_t lock_flags = spin_lock_irqsave(&files->lock);
        vfile_t *old = NULL;
#ifdef CONFIG_FDTABLE_CHUNKED
        if (fdtable_fd_is_high(oldfd))
            old = fdtable_high_get(files, oldfd, NULL);
        else
#endif
            old = ((size_t)oldfd < files->capacity) ? files->fd[oldfd] : NULL;
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return old ? oldfd : -EBADF;
    }
    if (newfd >= fdtable_fd_limit(task))
        return -EBADF;
    if (oldfd == newfd)
        return -EINVAL;

#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(newfd)) {
        uint64_t lock_flags = spin_lock_irqsave(&files->lock);
        vfile_t *old = fdtable_fd_is_high(oldfd) ?
            fdtable_high_get(files, oldfd, NULL) :
            ((size_t)oldfd < files->capacity ? files->fd[oldfd] : NULL);
        if (!old) {
            spin_unlock_irqrestore(&files->lock, lock_flags);
            return -EBADF;
        }
        vfile_t *displaced = fdtable_high_detach(files, newfd, NULL);
        if (displaced)
            fdtable_slot_detach(displaced);
        vfile_get(old);
        fdtable_slot_attach(old);
        int published = fdtable_high_publish(files, newfd, old,
                                             (flags & O_CLOEXEC) != 0);
        spin_unlock_irqrestore(&files->lock, lock_flags);
        if (published < 0) {
            fdtable_slot_detach(old);
            fdtable_slot_put(old);
            if (displaced) {
                fdtable_notify_replaced_slot(files, newfd);
                env_kind_unregister(newfd);
                fdtable_wake_if_last_slot(displaced);
                vfs_release_process_file_locks(displaced, proc_task_tgid(task));
                fdtable_slot_put(displaced);
            }
            return published;
        }
        if (displaced) {
            fdtable_notify_replaced_slot(files, newfd);
            env_kind_unregister(newfd);
            fdtable_wake_if_last_slot(displaced);
            vfs_release_process_file_locks(displaced, proc_task_tgid(task));
            fdtable_slot_put(displaced);
        }
        return newfd;
    }

    if (fdtable_fd_is_high(oldfd)) {
        uint64_t lock_flags = spin_lock_irqsave(&files->lock);
        vfile_t *old = fdtable_high_get(files, oldfd, NULL);
        if (!old) {
            spin_unlock_irqrestore(&files->lock, lock_flags);
            return -EBADF;
        }
        int grown = fdtable_grow_locked(files, (size_t)newfd + 1);
        if (grown < 0) {
            spin_unlock_irqrestore(&files->lock, lock_flags);
            return grown;
        }
        vfile_t *old_new_vf = NULL;
        if (files->fd[newfd]) {
            int dr = a20_fdtable_detach_rust(
                (void **)files->fd, files->cloexec, files->open_mask,
                &files->next_fd, files->capacity, newfd,
                (void **)&old_new_vf);
            if (dr < 0) {
                spin_unlock_irqrestore(&files->lock, lock_flags);
                return dr;
            }
            if (old_new_vf)
                fdtable_slot_detach(old_new_vf);
        }
        vfile_get(old);
        fdtable_slot_attach(old);
        files->fd[newfd] = old;
        files->cloexec[newfd] = (flags & O_CLOEXEC) != 0 ? 1 : 0;
        a20_fdtable_mark_alloc_rust(files->open_mask, &files->next_fd,
                                    files->capacity, newfd);
        spin_unlock_irqrestore(&files->lock, lock_flags);
        if (old_new_vf) {
            fdtable_notify_replaced_slot(files, newfd);
            env_kind_unregister(newfd);
            fdtable_wake_if_last_slot(old_new_vf);
            vfs_release_process_file_locks(old_new_vf, proc_task_tgid(task));
            fdtable_slot_put(old_new_vf);
        }
        return newfd;
    }
#endif

    uint64_t lock_flags = spin_lock_irqsave(&files->lock);
    if ((size_t)oldfd >= files->capacity || !files->fd[oldfd]) {
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return -EBADF;
    }
    int grown = fdtable_grow_locked(files, (size_t)newfd + 1);
    if (grown < 0) {
        spin_unlock_irqrestore(&files->lock, lock_flags);
        return grown;
    }
    vfile_t *old_new_vf = NULL;
    int rust_result = a20_fdtable_dup_to_rust(
        (void **)files->fd, files->cloexec, files->open_mask,
        &files->next_fd, files->capacity, (size_t)fdtable_fd_limit(task),
        oldfd, newfd, (flags & O_CLOEXEC) != 0, fdtable_rust_get_slot,
        (void **)&old_new_vf);
    if (old_new_vf)
        fdtable_slot_detach(old_new_vf);
    spin_unlock_irqrestore(&files->lock, lock_flags);
    if (rust_result < 0)
        return rust_result;
    if (old_new_vf) {
        fdtable_notify_replaced_slot(files, newfd);
        env_kind_unregister(newfd);
        fdtable_wake_if_last_slot(old_new_vf);
        vfs_release_process_file_locks(old_new_vf, proc_task_tgid(task));
        fdtable_slot_put(old_new_vf);
    }
    return rust_result;
}

int fdtable_dup_to(task_t *task, int oldfd, int newfd, int flags)
{
    return fdtable_dup_to_common(task, oldfd, newfd, flags, false);
}

int fdtable_dup2(task_t *task, int oldfd, int newfd)
{
    return fdtable_dup_to_common(task, oldfd, newfd, 0, true);
}

int fdtable_get_cloexec(task_t *task, int fd)
{
    if (!task || !task->files || fd < 0 || fd >= MAX_FILES)
        return -EBADF;
    files_struct_t *files = (files_struct_t *)task->files;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    int ret;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(fd)) {
        int cloexec = 0;
        ret = fdtable_high_get(files, fd, &cloexec) ? cloexec : -EBADF;
    } else
#endif
        ret = a20_fdtable_cloexec_rust((void **)files->fd, files->cloexec,
                                       files->capacity, fd, -1);
    spin_unlock_irqrestore(&files->lock, flags);
    return ret;
}

int fdtable_set_cloexec(task_t *task, int fd, int cloexec)
{
    if (!task || !task->files || fd < 0 || fd >= MAX_FILES)
        return -EBADF;
    files_struct_t *files = (files_struct_t *)task->files;
    uint64_t flags = spin_lock_irqsave(&files->lock);
    int ret;
#ifdef CONFIG_FDTABLE_CHUNKED
    if (fdtable_fd_is_high(fd)) {
        struct fdtable_chunk *chunk = fdtable_high_chunk(files, fd);
        if (!chunk || !chunk->fd[fdtable_chunk_offset(fd)])
            ret = -EBADF;
        else {
            chunk->cloexec[fdtable_chunk_offset(fd)] = cloexec ? 1 : 0;
            ret = 0;
        }
    } else
#endif
        ret = a20_fdtable_cloexec_rust((void **)files->fd, files->cloexec,
                                       files->capacity, fd, cloexec != 0);
    spin_unlock_irqrestore(&files->lock, flags);
    return ret;
}

size_t fdtable_open_fd_count(void)
{
    size_t count = 0;
    /* E2: tasklist_lock walks the global list and each task's ->files is
     * park_lock-owned; the table's own lock is taken nested inside
     * (tasklist_lock -> park_lock -> files->lock). */
    uint64_t flags = spin_lock_irqsave(&tasklist_lock);
    for (task_t *t = proc_first_task_locked(); t;
         t = proc_next_task_locked(t)) {
        uint64_t tf = spin_lock_irqsave(&t->park_lock);
        files_struct_t *files = (files_struct_t *)t->files;
        if (files) {
            uint64_t ff = spin_lock_irqsave(&files->lock);
            for (size_t word = 0; word < FDTABLE_WORDS(files->capacity); word++)
                count += (size_t)__builtin_popcountll(files->open_mask[word]);
#ifdef CONFIG_FDTABLE_CHUNKED
            count += slot_arena_used(&files->high);
#endif
            spin_unlock_irqrestore(&files->lock, ff);
        }
        spin_unlock_irqrestore(&t->park_lock, tf);
    }
    spin_unlock_irqrestore(&tasklist_lock, flags);
    uint64_t boot_flags = spin_lock_irqsave(&fdtable_boot_files.lock);
    for (size_t word = 0; word < FDTABLE_WORDS(fdtable_boot_files.capacity); word++)
        count += (size_t)__builtin_popcountll(fdtable_boot_files.open_mask[word]);
#ifdef CONFIG_FDTABLE_CHUNKED
    count += slot_arena_used(&fdtable_boot_files.high);
#endif
    spin_unlock_irqrestore(&fdtable_boot_files.lock, boot_flags);
    return count;
}

bool fdtable_file_has_open_slot(vfile_t *vf)
{
    return vf && __atomic_load_n(&vf->fd_slots, __ATOMIC_ACQUIRE) != 0;
}
