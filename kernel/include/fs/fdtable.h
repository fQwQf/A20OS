#ifndef _FDTABLE_H
#define _FDTABLE_H

#include "core/types.h"
#include "core/refcount.h"
#include "core/lock.h"
#include "core/sync.h"
#include "core/slot_arena.h"
#include "proc/proc.h"

typedef struct vfile vfile_t;

#define FDTABLE_INLINE_FILES ((MAX_FILES < 64) ? MAX_FILES : 64)

/*
 * files_struct lifetime invariants:
 * - task_t.files points to one files_struct. fork-like sharing increments
 *   refcount; fdtable_unshare() creates a private copy before mutation when a
 *   task needs copy-on-write fd semantics.
 * - lock protects fd[], cloexec[], open_mask, and next_fd. Code that installs,
 *   duplicates, closes, or changes close-on-exec state must hold it.
 * - fd slots store vfile pointers directly; there is no global file-number
 *   space. An open slot holds exactly one vfile reference; install takes it
 *   from the caller (on failure the caller keeps it), and close, exec, and
 *   exit paths drop exactly one reference per open slot. References that pin
 *   a file outside any slot (VMAs, exec, native handles) hold their own
 *   vfile_get()/vfile_put() pair.
 */

/*
 * When there is no current task (boot paths before the first kthread),
 * fd operations resolve against this boot table so vfs_open()/stdio behave
 * the same way the old global table did for kernel context.
 */
typedef struct files_struct {
    spinlock_t lock;
    wait_queue_t readiness_waiters;
    refcount_t refcount;
    int     owners;
    int     release_owner_pid;
    /* All array pointers and capacity are protected by lock. Arrays grow as
     * one allocation; readers must not retain pointers after unlocking. */
    size_t capacity;
    struct vfile **fd;
    uint8_t *cloexec;
    uint64_t *open_mask;
    struct vfile *inline_fd[FDTABLE_INLINE_FILES];
    uint8_t inline_cloexec[FDTABLE_INLINE_FILES];
    uint64_t inline_mask[(FDTABLE_INLINE_FILES + 63) / 64];
    int     next_fd;
#ifdef CONFIG_FDTABLE_CHUNKED
    /* High descriptors share the Native handle table's chunked slot arena.
     * Slots are offsets from FDTABLE_FLAT_FILES. */
    struct slot_arena high;
#endif
#ifdef CONFIG_DESKTOP_TABLE_BENCH
    uint64_t bench_install_wait_worst;
    uint64_t bench_install_hold_worst;
    uint64_t bench_install_hold_total;
    uint64_t bench_install_count;
    uint64_t bench_lookup_wait_worst;
    uint64_t bench_lookup_hold_worst;
    uint64_t bench_lookup_hold_total;
    uint64_t bench_lookup_count;
#endif
} files_struct_t;

#ifdef CONFIG_FDTABLE_CHUNKED
#define FDTABLE_CHUNK_SLOTS 256
#define FDTABLE_CHUNK_MAX ((MAX_FILES - FDTABLE_FLAT_FILES + FDTABLE_CHUNK_SLOTS - 1) / FDTABLE_CHUNK_SLOTS)
#ifdef CONFIG_DUAL_ABI_WAIT_TEST
void fdtable_test_set_chunk_fail(int enabled);
#endif
#endif

struct vfile;

void fdtable_init(task_t *task);
void fdtable_init_stdio(task_t *task);
/* Checked inheritance copy. Validates slot/bitmap/cloexec correspondence;
 * source next_fd is a trusted search hint copied verbatim (allocation clamps
 * and falls back to the bitmap). The private destination starts next_fd=0.
 * Builds a private table and publishes it only after
 * validation/reference acquisition succeeds. Replaces an existing dst table
 * on success; on error dst->files, its owner count, and all of its slot refs
 * are unchanged. src must remain a live task for the duration of the call;
 * its files_struct is independently pinned under src->park_lock. Returns
 * -ENOMEM for table-allocation failure, -EBADF for malformed source, and
 * -ESRCH when src or its descriptor table is absent. A future fallible
 * reference callback error is propagated; production vfile_get() is
 * infallible. */
int fdtable_copy_checked(task_t *dst, const task_t *src);
/* Panic-on-error compatibility entry point for legacy void initializers. */
void fdtable_copy(task_t *dst, const task_t *src);
void fdtable_share(task_t *dst, const task_t *src);
int  fdtable_unshare(task_t *task);
#ifdef CONFIG_DUAL_ABI_WAIT_TEST
/* Test-only: force the next shared-table unshare to take its -ENOMEM path. */
void fdtable_test_set_unshare_fail(int enabled);
#endif
#ifdef CONFIG_DESKTOP_TABLE_BENCH
struct fdtable_bench_stats {
    uint64_t install_wait_worst;
    uint64_t install_hold_worst;
    uint64_t install_hold_total;
    uint64_t install_count;
    uint64_t lookup_wait_worst;
    uint64_t lookup_hold_worst;
    uint64_t lookup_hold_total;
    uint64_t lookup_count;
};
uint64_t fdtable_bench_memory_bytes(task_t *task);
void fdtable_bench_query(task_t *task, struct fdtable_bench_stats *out);
#endif
/* Drop just the descriptor table, leaving the task's namespace references and
 * fs pins alone.  fdtable_share() needs this; fdtable_close_all() does not. */
void fdtable_release_files(task_t *task);
/* Full per-task teardown: namespaces, fs pins and the descriptor table.  Only
 * for a task that is genuinely going away (process exit, proc_destroy_task). */
void fdtable_close_all(task_t *task);
/* Close every descriptor but keep the table, namespace refs and fs pins.
 * Used when an ABI transition retires the Linux name space. */
void fdtable_close_all_fds(task_t *task);
void fdtable_close_on_exec(task_t *task);

/* Resolve an open fd to a referenced vfile, or return NULL.  The reference
 * is dropped with vfs_put_file().  When @task is NULL the boot table (or,
 * failing that, the current task's table) is used. */
struct vfile *fdtable_get_file_ref(task_t *task, int fd, int *cloexec);
struct vfile *fdtable_get_current_file_ref(int fd);
/* Ordered enumeration of occupied slots: find the next open descriptor at or
 * after @start_fd and return its referenced vfile.  Returns 1 and fills both
 * outputs, 0 at the end, or a negative errno.  Callers drop the returned
 * reference with vfs_put_file(). */
int fdtable_next_open(task_t *task, int start_fd, int *out_fd,
                      vfile_t **out_vf);
/* On success both descriptors are pinned from one table snapshot. */
int fdtable_get_current_file_pair(int first_fd, int second_fd,
                                  struct vfile **first, struct vfile **second);
/* Run a short nonblocking callback while local_fd still names expected_vf.
 * The callback runs with files_struct.lock held (therefore it may take
 * envelope.lock, but must never allocate, sleep, copy user data, signal tasks,
 * or call VFS). expected_vf must remain pinned by the caller. */
int fdtable_with_current_vfile(int local_fd, vfile_t *expected_vf,
                               int (*callback)(vfile_t *, void *),
                               void *context);
/* Validate that @fd is open in @task; returns @fd or -EBADF.  Same-task
 * callers can feed the result straight back into the vfs_* fd API. */
int  fdtable_get(task_t *task, int fd);
int  fdtable_get_current(int fd);

/* True when the current task could publish another descriptor under its
 * current limit.  This is an admission check for open paths that must not
 * create/truncate a file before discovering EMFILE; the final install still
 * rechecks under the table lock. */
bool fdtable_current_has_free_slot(void);

/* Install @vf into the lowest free slot >= next_fd (respecting RLIMIT_NOFILE).
 * On success the slot takes over the caller's reference and the fd is
 * returned; on failure (EMFILE) the caller still owns @vf. */
int  fdtable_install_vfile(task_t *task, vfile_t *vf, int flags);
int  fdtable_install_current_vfile(vfile_t *vf, int flags);
/* Install @vf at an exact descriptor number.  Used by the Native->Linux exec
 * transition to rebuild fd 0/1/2 from the process's stdio handles.  The slot
 * takes over the caller's reference on success. */
int  fdtable_install_at(task_t *task, int fd, vfile_t *vf, int flags);
int  fdtable_install_at_current(int fd, vfile_t *vf, int flags);
int  fdtable_close(task_t *task, int fd);
int  fdtable_close_current(int fd);
/* Release a slot in @files directly.  For descriptors that live in the boot
 * table, which fdtable_close() cannot reach because it has no owning task. */
int  fdtable_close_files(files_struct_t *files, int fd, int pid);
/* Close only when the descriptor still names expected_vf. Used to roll back
 * fd installs after a copyout failure without closing a concurrent reuse. */
int  fdtable_close_files_if_file(files_struct_t *files, int fd, int pid,
                                 vfile_t *expected_vf);
int  fdtable_close_if_file(task_t *task, int fd, vfile_t *expected_vf);
int  fdtable_close_current_if_file(int fd, vfile_t *expected_vf);
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
/* Test-only atomic slot replacement used to inject reuse at mediation. */
int fdtable_test_replace_current_if_file(int fd, vfile_t *expected_vf,
                                         vfile_t *replacement_vf);
#endif
/* Release a slot in the caller's table: the current task's, or the boot table
 * when there is no current task. */
int  fdtable_close_active(int fd);
int  fdtable_dup(task_t *task, int oldfd, int minfd, int flags);
int  fdtable_dup_current(int oldfd, int minfd, int flags);
int  fdtable_dup_to(task_t *task, int oldfd, int newfd, int flags);
int  fdtable_dup2(task_t *task, int oldfd, int newfd);
int  fdtable_get_cloexec(task_t *task, int fd);
int  fdtable_set_cloexec(task_t *task, int fd, int cloexec);
/* A poll registers one interest mask for all its local descriptors. Slots
 * sharing a bit can cause a harmless rescan. No allocation is needed. */
static inline uintptr_t fdtable_readiness_bit(int fd)
{
    return (uintptr_t)1 << ((unsigned)fd % (8 * sizeof(uintptr_t)));
}

wait_queue_t *fdtable_current_readiness_queue(void);
/* Global wake source for readiness watches that retain a VFile directly and
 * must observe its final descriptor-slot close in any task's table. */
wait_queue_t *fdtable_global_close_readiness_queue(void);
/* True when @fd currently resolves to the pinned @vf and @identity. */
bool fdtable_current_matches_file(int fd, vfile_t *vf, uint64_t identity);
/* True if a descriptor slot currently owns this file. The caller pins vf. */
bool fdtable_file_has_open_slot(vfile_t *vf);
/* System-wide count of open fd slots across every task table (plus the boot
 * table).  Backs /proc-style fd accounting. */
size_t fdtable_open_fd_count(void);

#endif /* _FDTABLE_H */
