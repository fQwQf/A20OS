#include "fs/locks.h"

#include "core/consts.h"
#include "core/lock.h"
#include "core/sync.h"
#include "core/string.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "proc/signal.h"

typedef struct fs_file_lock {
    int used;
    int owner_kind;
    int owner_pid;
    uintptr_t key;
    uintptr_t owner;
    short type;
    int64_t start;
    int64_t end;
} fs_file_lock_t;

typedef struct fs_bsd_flock {
    int used;
    uintptr_t key;
    vfile_t *owner;
    int type;
} fs_bsd_flock_t;

#define FS_FILE_LOCK_MAX 2048
#define FS_LOCK_INLINE_RANGES 8
/* Subtracting the requested range can split every range this owner holds on
 * the file in two, and the requested range itself is appended, so the algebra
 * needs room for twice the table plus one. */
#define FS_LOCK_SCRATCH_MAX (FS_FILE_LOCK_MAX * 2 + 1)

typedef struct fs_lock_waiter {
    int owner_kind;
    uintptr_t owner;
    int blocker_kind;
    uintptr_t blocker;
    struct fs_lock_waiter *next;
} fs_lock_waiter_t;

typedef struct {
    int64_t start;
    int64_t end;
    int16_t type;
} fs_lock_range_t;

static fs_file_lock_t g_file_locks[FS_FILE_LOCK_MAX];
static fs_bsd_flock_t g_bsd_flocks[FS_FILE_LOCK_MAX];
static spinlock_t g_file_lock_table_lock = SPINLOCK_INIT;
static wait_queue_t g_file_lock_waiters = WAIT_QUEUE_INIT;
static fs_lock_waiter_t *g_active_waiters;
static uint64_t g_file_lock_generation;
/* Registered waits, including woken tasks that have yet to unlink.
 * Guarded by g_file_lock_table_lock. */
static unsigned g_file_lock_waiting;
/* Protected by g_file_lock_table_lock, like every table mutation. Closing an
 * fd in the common empty-table case must not scan all lock slots. */
static unsigned g_file_lock_used;
static unsigned g_bsd_flock_used;
/* One past the last occupied slot in each table, guarded by the table lock. */
static int g_file_lock_limit;
static int g_bsd_flock_limit;

static void fs_lock_trim_locked(void)
{
    while (g_file_lock_limit && !g_file_locks[g_file_lock_limit - 1].used)
        g_file_lock_limit--;
}

static void fs_flock_trim_locked(void)
{
    while (g_bsd_flock_limit && !g_bsd_flocks[g_bsd_flock_limit - 1].used)
        g_bsd_flock_limit--;
}

static int fs_lock_wait(uint64_t table_flags)
{
    task_t *cur = proc_current();
    if (!cur) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, table_flags);
        proc_yield();
        return 0;
    }
    if (signal_task_has_unblocked(cur)) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, table_flags);
        return -ERESTARTSYS;
    }

    uint64_t generation = g_file_lock_generation;
    spin_unlock_irqrestore(&g_file_lock_table_lock, table_flags);
    proc_wait_token_t token =
        proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, 0);
    if (!token.task)
        return -EAGAIN;

    wait_queue_entry_t entry = {0};
    table_flags = spin_lock_irqsave(&g_file_lock_table_lock);
    if (generation != g_file_lock_generation) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, table_flags);
        (void)proc_park_cancel(token);
        proc_park_finish(token);
        return 0;
    }
    bool linked =
        wait_queue_link(&g_file_lock_waiters, &entry, token, 0);
    if (linked)
        g_file_lock_waiting++;
    spin_unlock_irqrestore(&g_file_lock_table_lock, table_flags);

    proc_wake_reason_t reason;
    if (linked)
        reason = proc_park_commit(token);
    else {
        (void)proc_park_cancel(token);
        reason = PROC_WAKE_CANCEL;
    }
    wait_queue_unlink(&g_file_lock_waiters, &entry);
    if (linked) {
        table_flags = spin_lock_irqsave(&g_file_lock_table_lock);
        g_file_lock_waiting--;
        spin_unlock_irqrestore(&g_file_lock_table_lock, table_flags);
    }
    proc_park_finish(token);
    if (proc_wake_reason_is_task_interrupt(reason) ||
        signal_task_has_unblocked(cur))
        return -ERESTARTSYS;
    /* Neither a park failure nor a failed enqueue may be reported as "keep
     * retrying": the caller re-enters the table scan under the spinlock, so a
     * 0 here burns the whole retry budget without ever sleeping. */
    if (!linked)
        return -EAGAIN;
    return 0;
}

static bool fs_lock_changed_locked(void)
{
    /* A waiter preparing to link retries when the generation changes. Only
     * waiters already registered under this lock need a queue wakeup. */
    g_file_lock_generation++;
    return g_file_lock_waiting != 0;
}

static void fs_lock_wake_waiters(void)
{
    wait_queue_wake_all(&g_file_lock_waiters, 0, PROC_WAKE_EVENT);
}

static uintptr_t fs_lock_key(vfile_t *vf)
{
    if (vf && vf->vnode && vf->vnode->ino)
        return (((uintptr_t)vf->vnode->mnt) >> 3) ^
               ((uintptr_t)vf->vnode->ino << 17) ^
               (uintptr_t)vf->vnode->ino;
    return (uintptr_t)vf;
}

static int64_t fs_file_size(vfile_t *vf)
{
    if (!vf || !vf->vnode) return 0;
    kstat_t st;
    memset(&st, 0, sizeof(st));
    if (vf->vnode->ops && vf->vnode->ops->stat &&
        vf->vnode->ops->stat(vf->vnode, &st) == 0)
        return (int64_t)st.st_size;
    return (int64_t)vf->vnode->size;
}

static int fs_lock_range(vfile_t *vf, const fs_flock_t *lk,
                         int64_t *start, int64_t *end)
{
    int64_t base;
    if (!vf || !lk || !start || !end) return -EINVAL;
    if (lk->l_whence == SEEK_SET) base = 0;
    else if (lk->l_whence == SEEK_CUR) base = (int64_t)vf->offset;
    else if (lk->l_whence == SEEK_END) base = fs_file_size(vf);
    else return -EINVAL;

    int64_t s, e;
    if (__builtin_add_overflow(base, lk->l_start, &s)) return -EOVERFLOW;
    if (lk->l_len == 0) {
        e = 0x7fffffffffffffffLL;
    } else if (lk->l_len > 0) {
        if (__builtin_add_overflow(s, lk->l_len - 1, &e)) return -EOVERFLOW;
    } else {
        if (__builtin_sub_overflow(s, (int64_t)1, &e) ||
            __builtin_add_overflow(s, lk->l_len, &s)) return -EOVERFLOW;
    }
    if (s < 0) return -EINVAL;
    *start = s;
    *end = e;
    return 0;
}

static int fs_lock_overlaps(int64_t a0, int64_t a1, int64_t b0, int64_t b1)
{
    return a0 <= b1 && b0 <= a1;
}

static int fs_lock_conflicts(const fs_file_lock_t *held, uintptr_t key,
                             int owner_kind, uintptr_t owner, short type,
                             int64_t start, int64_t end)
{
    if (!held->used || held->key != key)
        return 0;
    if (held->owner_kind == owner_kind && held->owner == owner)
        return 0;
    if (!fs_lock_overlaps(held->start, held->end, start, end))
        return 0;
    if (held->type == F_RDLCK && type == F_RDLCK)
        return 0;
    return 1;
}

int fs_locks_get(vfile_t *vf, fs_flock_t *lk, int owner_kind, uintptr_t owner)
{
    if (!lk) return -EINVAL;
    if (lk->l_type != F_RDLCK && lk->l_type != F_WRLCK && lk->l_type != F_UNLCK)
        return -EINVAL;

    int64_t start, end;
    int r = fs_lock_range(vf, lk, &start, &end);
    if (r < 0) return r;
    uintptr_t key = fs_lock_key(vf);

    uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (!fs_lock_conflicts(&g_file_locks[i], key, owner_kind, owner,
                               lk->l_type, start, end))
            continue;
        lk->l_type = g_file_locks[i].type;
        lk->l_whence = SEEK_SET;
        lk->l_start = g_file_locks[i].start;
        lk->l_len = (g_file_locks[i].end == 0x7fffffffffffffffLL) ?
                    0 : (g_file_locks[i].end - g_file_locks[i].start + 1);
        lk->l_pid = g_file_locks[i].owner_kind == FS_LOCK_OWNER_NATIVE ?
                    g_file_locks[i].owner_pid :
                    (g_file_locks[i].owner_kind == FS_LOCK_OWNER_PID ?
                     (int)g_file_locks[i].owner : -1);
        spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
        return 0;
    }
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);

    lk->l_type = F_UNLCK;
    return 0;
}

static void fs_lock_install(int slot, uintptr_t key, int owner_kind,
                            uintptr_t owner, int owner_pid,
                            int16_t type, int64_t start, int64_t end)
{
    g_file_locks[slot] = (fs_file_lock_t) {
        .used = 1, .key = key, .owner_kind = owner_kind,
        .owner = owner, .owner_pid = owner_pid,
        .type = type, .start = start, .end = end,
    };
    if (slot >= g_file_lock_limit)
        g_file_lock_limit = slot + 1;
}

/* The caller holds the table lock. -EAGAIN means that no entry was
 * modified and the caller must allocate a larger range buffer and rescan. */
static __attribute__((noinline)) int fs_lock_rewrite_owner_locked(
    uintptr_t key, int owner_kind, uintptr_t owner, int owner_pid,
    int16_t type, int64_t start, int64_t end, fs_lock_range_t *heap_ranges,
    bool *wake_waiters)
{
    fs_lock_range_t inline_ranges[FS_LOCK_INLINE_RANGES];
    fs_lock_range_t *sc = heap_ranges ? heap_ranges : inline_ranges;
    bool new_range = type != F_UNLCK;

    /* Collect the ranges this owner already holds on this file and
     * subtract [start, end] from each, leaving the non-overlapping left and
     * right remnants.  Nothing in the table is mutated yet, so an -ENOLCK
     * outcome below leaves the existing locks exactly as they were. */
    int own_count = 0;
    int count = 0;
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (!g_file_locks[i].used || g_file_locks[i].key != key ||
            g_file_locks[i].owner_kind != owner_kind ||
            g_file_locks[i].owner != owner)
            continue;
        own_count++;
        int64_t s_L = g_file_locks[i].start;
        int64_t e_L = g_file_locks[i].end;
        int16_t t_L = g_file_locks[i].type;
        /* Each old range may leave two remnants. Retry with larger scratch
         * outside the spinlock before changing any records. */
        if (!heap_ranges && count + 2 + new_range > FS_LOCK_INLINE_RANGES) {
            return -EAGAIN;
        }

        if (e_L < start || s_L > end) {
            sc[count].start = s_L;   /* No overlap */
            sc[count].end = e_L;
            sc[count].type = t_L;
            count++;
        } else {
            if (s_L < start) {
                sc[count].start = s_L;
                sc[count].end = start - 1;
                sc[count].type = t_L;
                count++;
            }
            if (e_L > end) {
                sc[count].start = end + 1;
                sc[count].end = e_L;
                sc[count].type = t_L;
                count++;
            }
        }
    }

    /* Add the new lock range if it is not an unlock request */
    if (new_range) {
        sc[count].start = start;
        sc[count].end = end;
        sc[count].type = type;
        count++;
    }

    /* Sort by start address to facilitate merging.  Insertion sort: the
     * remnants arrive in table order, which is already almost sorted. */
    for (int i = 1; i < count; i++) {
        fs_lock_range_t tmp = sc[i];
        int j = i - 1;
        while (j >= 0 && sc[j].start > tmp.start) {
            sc[j + 1] = sc[j];
            j--;
        }
        sc[j + 1] = tmp;
    }

    /* Merge adjacent or overlapping locks of the same type, in place. */
    int merged_count = 0;
    for (int i = 0; i < count; i++) {
        if (merged_count > 0 &&
            sc[merged_count - 1].type == sc[i].type &&
            (sc[merged_count - 1].end == INT64_MAX ||
             sc[merged_count - 1].end + 1 >= sc[i].start)) {
            if (sc[i].end > sc[merged_count - 1].end)
                sc[merged_count - 1].end = sc[i].end;
        } else {
            sc[merged_count] = sc[i];
            merged_count++;
        }
    }

    /* The result has to fit once this owner's old ranges are withdrawn. */
    int used = (int)__atomic_load_n(&g_file_lock_used, __ATOMIC_RELAXED);
    if (used - own_count + merged_count > FS_FILE_LOCK_MAX)
        return -ENOLCK;

    /* Withdraw this owner's old ranges and write the merged ones back. */
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (g_file_locks[i].used && g_file_locks[i].key == key &&
            g_file_locks[i].owner_kind == owner_kind &&
            g_file_locks[i].owner == owner)
            g_file_locks[i].used = 0;
    }
    int write_idx = 0;
    for (int i = 0; i < FS_FILE_LOCK_MAX && write_idx < merged_count; i++) {
        if (!g_file_locks[i].used) {
            fs_lock_install(i, key, owner_kind, owner, owner_pid,
                            sc[write_idx].type, sc[write_idx].start, sc[write_idx].end);
            write_idx++;
        }
    }
    fs_lock_trim_locked();

    __atomic_store_n(&g_file_lock_used, used - own_count + merged_count, __ATOMIC_RELEASE);
    *wake_waiters = (own_count || !new_range) && fs_lock_changed_locked();
    return 0;
}

int fs_locks_set(vfile_t *vf, const fs_flock_t *lk, int owner_kind,
                 uintptr_t owner, int wait)
{
    if (!lk) return -EINVAL;
    if (lk->l_type != F_RDLCK && lk->l_type != F_WRLCK && lk->l_type != F_UNLCK)
        return -EINVAL;

    int64_t start, end;
    int r = fs_lock_range(vf, lk, &start, &end);
    if (r < 0) return r;
    uintptr_t key = fs_lock_key(vf);
    task_t *current = owner_kind == FS_LOCK_OWNER_NATIVE ? proc_current() : NULL;
    int owner_pid = current ? (current->tgid > 0 ? current->tgid : current->pid) : -1;

    fs_lock_range_t *heap_ranges = NULL;

retry:
    uint64_t flags;
scan:
    flags = spin_lock_irqsave(&g_file_lock_table_lock);
    bool new_range = lk->l_type != F_UNLCK;
    int free_slot = -1;
    int remove_slot = -1;
    bool rewrite = false;

    /* Find conflicts and classify changes that can be applied to one slot. */
    for (int i = 0; i < g_file_lock_limit; i++) {
        fs_file_lock_t *held = &g_file_locks[i];
        if (!held->used) {
            if (free_slot < 0)
                free_slot = i;
            continue;
        }
        if (held->key != key)
            continue;
        if (held->owner_kind == owner_kind && held->owner == owner) {
            if (fs_lock_overlaps(held->start, held->end, start, end)) {
                /* A same-type range already covered by this owner cannot
                 * change the allocation or unblock another owner. */
                if (new_range && held->type == lk->l_type &&
                    held->start <= start && end <= held->end) {
                    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
                    if (heap_ranges)
                        kfree(heap_ranges);
                    return 0;
                }
                if (!new_range && start <= held->start && end >= held->end &&
                    remove_slot < 0)
                    remove_slot = i;
                else
                    rewrite = true;
            } else if (new_range && held->type == lk->l_type &&
                       (held->end == start - 1 || held->start - 1 == end)) {
                rewrite = true;
            }
            continue;
        }
        if (new_range && fs_lock_conflicts(held, key, owner_kind, owner,
                                           lk->l_type, start, end)) {
            if (!wait) {
                spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
                if (heap_ranges)
                    kfree(heap_ranges);
                return -EAGAIN;
            }
            /* Exact wait-for-graph cycle detection across currently blocked
             * F_SETLKW waiters (depth-bounded at 64). */
            int bkind = held->owner_kind;
            uintptr_t blocker = held->owner;
            int cur_kind = bkind;
            uintptr_t cur_owner = blocker;
            for (int depth = 0; depth < 64 && cur_owner; depth++) {
                if (cur_kind == owner_kind && cur_owner == owner) {
                    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
                    if (heap_ranges)
                        kfree(heap_ranges);
                    return -EDEADLK;
                }
                fs_lock_waiter_t *w = g_active_waiters;
                while (w && !(w->owner_kind == cur_kind && w->owner == cur_owner))
                    w = w->next;
                if (!w)
                    break;
                cur_kind = w->blocker_kind;
                cur_owner = w->blocker;
            }
            fs_lock_waiter_t node = {
                .owner_kind = owner_kind,
                .owner = owner,
                .blocker_kind = bkind,
                .blocker = blocker,
                .next = g_active_waiters,
            };
            g_active_waiters = &node;
            r = fs_lock_wait(flags);
            {
                uint64_t uflags = spin_lock_irqsave(&g_file_lock_table_lock);
                fs_lock_waiter_t **pp = &g_active_waiters;
                while (*pp && *pp != &node)
                    pp = &(*pp)->next;
                if (*pp == &node)
                    *pp = node.next;
                spin_unlock_irqrestore(&g_file_lock_table_lock, uflags);
            }
            if (r < 0) {
                if (heap_ranges)
                    kfree(heap_ranges);
                return r;
            }
            goto retry;
        }
    }

    bool wake_waiters = false;
    r = 0;
    if (rewrite) {
        r = fs_lock_rewrite_owner_locked(key, owner_kind, owner, owner_pid,
                                        lk->l_type, start, end, heap_ranges,
                                        &wake_waiters);
        if (r == -EAGAIN) {
            spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
            heap_ranges = kmalloc(sizeof(*heap_ranges) * FS_LOCK_SCRATCH_MAX);
            if (!heap_ranges)
                return -ENOMEM;
            goto scan;
        }
    } else if (new_range) {
        int slot = free_slot >= 0 ? free_slot : g_file_lock_limit;
        if (slot == FS_FILE_LOCK_MAX) {
            r = -ENOLCK;
        } else {
            fs_lock_install(slot, key, owner_kind, owner, owner_pid,
                            lk->l_type, start, end);
            unsigned used = __atomic_load_n(&g_file_lock_used, __ATOMIC_RELAXED);
            __atomic_store_n(&g_file_lock_used, used + 1, __ATOMIC_RELEASE);
        }
    } else if (remove_slot >= 0) {
        g_file_locks[remove_slot].used = 0;
        fs_lock_trim_locked();
        unsigned used = __atomic_load_n(&g_file_lock_used, __ATOMIC_RELAXED);
        __atomic_store_n(&g_file_lock_used, used - 1, __ATOMIC_RELEASE);
        wake_waiters = fs_lock_changed_locked();
    }
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
    if (wake_waiters)
        fs_lock_wake_waiters();
    if (heap_ranges)
        kfree(heap_ranges);
    return r;
}

/* Native process locks follow the shared capability table, so exiting one
 * pthread cannot release another thread's locks or leave them tied to a TID. */
void fs_locks_release_native(void *owner, vfile_t *file)
{
    /* Linearize an empty release at this acquire load. A concurrent new
     * lock is committed by the release-store while holding the table lock,
     * and may legitimately be ordered after this close/release operation. */
    if (!__atomic_load_n(&g_file_lock_used, __ATOMIC_ACQUIRE))
        return;
    uintptr_t key = file ? fs_lock_key(file) : 0;
    uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
    if (!g_file_lock_used) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
        return;
    }
    int changed = 0;
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (g_file_locks[i].used && g_file_locks[i].owner_kind == FS_LOCK_OWNER_NATIVE &&
            g_file_locks[i].owner == (uintptr_t)owner && (!file || g_file_locks[i].key == key)) {
            g_file_locks[i].used = 0;
            __atomic_fetch_sub(&g_file_lock_used, 1, __ATOMIC_RELEASE);
            changed = 1;
        }
    }
    if (changed)
        fs_lock_trim_locked();
    bool wake_waiters = changed && fs_lock_changed_locked();
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
    if (wake_waiters)
        fs_lock_wake_waiters();
}

bool fs_locks_has_active(void)
{
    return __atomic_load_n(&g_file_lock_used, __ATOMIC_ACQUIRE) != 0;
}

void fs_locks_release_process(int pid)
{
    /* Linearize an empty release at this acquire load. A concurrent new
     * lock is committed by the release-store while holding the table lock,
     * and may legitimately be ordered after this close/release operation. */
    if (!__atomic_load_n(&g_file_lock_used, __ATOMIC_ACQUIRE))
        return;
    uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
    if (!g_file_lock_used) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
        return;
    }
    int changed = 0;
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (g_file_locks[i].used &&
            g_file_locks[i].owner_kind == FS_LOCK_OWNER_PID &&
            g_file_locks[i].owner == (uintptr_t)pid) {
            g_file_locks[i].used = 0;
            __atomic_fetch_sub(&g_file_lock_used, 1, __ATOMIC_RELEASE);
            changed = 1;
        }
    }
    if (changed)
        fs_lock_trim_locked();
    bool wake_waiters = changed && fs_lock_changed_locked();
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
    if (wake_waiters)
        fs_lock_wake_waiters();
}

void fs_locks_release_process_file(vfile_t *vf, int pid)
{
    /* Linearize an empty release at this acquire load. A concurrent new
     * lock is committed by the release-store while holding the table lock,
     * and may legitimately be ordered after this close/release operation. */
    if (!__atomic_load_n(&g_file_lock_used, __ATOMIC_ACQUIRE))
        return;
    uintptr_t key = fs_lock_key(vf);
    uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
    if (!g_file_lock_used) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
        return;
    }
    int changed = 0;
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (g_file_locks[i].used &&
            g_file_locks[i].key == key &&
            g_file_locks[i].owner_kind == FS_LOCK_OWNER_PID &&
            g_file_locks[i].owner == (uintptr_t)pid) {
            g_file_locks[i].used = 0;
            __atomic_fetch_sub(&g_file_lock_used, 1, __ATOMIC_RELEASE);
            changed = 1;
        }
    }
    if (changed)
        fs_lock_trim_locked();
    bool wake_waiters = changed && fs_lock_changed_locked();
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
    if (wake_waiters)
        fs_lock_wake_waiters();
}

void fs_locks_release_file(vfile_t *vf, uintptr_t owner)
{
    if (!__atomic_load_n(&g_file_lock_used, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_bsd_flock_used, __ATOMIC_ACQUIRE))
        return;
    uintptr_t key = fs_lock_key(vf);
    task_t *cur = proc_current();
    int cur_pid = cur ? cur->pid : -1;
    uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
    if (!g_file_lock_used && !g_bsd_flock_used) {
        spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
        return;
    }
    int changed = 0;
    for (int i = 0; i < g_file_lock_limit; i++) {
        if (g_file_locks[i].used &&
            g_file_locks[i].owner_kind == FS_LOCK_OWNER_OFD &&
            g_file_locks[i].owner == owner) {
            g_file_locks[i].used = 0;
            __atomic_fetch_sub(&g_file_lock_used, 1, __ATOMIC_RELEASE);
            changed = 1;
        }
        if (g_file_locks[i].used &&
            g_file_locks[i].key == key &&
            g_file_locks[i].owner_kind == FS_LOCK_OWNER_PID &&
            g_file_locks[i].owner == (uintptr_t)cur_pid) {
            g_file_locks[i].used = 0;
            __atomic_fetch_sub(&g_file_lock_used, 1, __ATOMIC_RELEASE);
            changed = 1;
        }
    }
    fs_lock_trim_locked();
    for (int i = 0; i < g_bsd_flock_limit; i++) {
        if (g_bsd_flocks[i].used &&
            g_bsd_flocks[i].key == key &&
            g_bsd_flocks[i].owner == vf) {
            g_bsd_flocks[i].used = 0;
            __atomic_fetch_sub(&g_bsd_flock_used, 1, __ATOMIC_RELEASE);
            changed = 1;
        }
    }
    if (changed)
        fs_flock_trim_locked();
    bool wake_waiters = changed && fs_lock_changed_locked();
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
    if (wake_waiters)
        fs_lock_wake_waiters();
}

int fs_flocks_apply(vfile_t *vf, int operation)
{
    if (!vf) return -EBADF;
    int op = operation & (LOCK_SH | LOCK_EX | LOCK_UN);
    if ((operation & ~(LOCK_SH | LOCK_EX | LOCK_NB | LOCK_UN)) || op == 0)
        return -EINVAL;
    if ((op & (op - 1)) != 0)
        return -EINVAL;

    uintptr_t key = fs_lock_key(vf);
    if (op == LOCK_UN) {
        uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
        int changed = 0;
        for (int i = 0; i < g_bsd_flock_limit; i++) {
            if (g_bsd_flocks[i].used &&
                g_bsd_flocks[i].key == key &&
                g_bsd_flocks[i].owner == vf) {
                g_bsd_flocks[i].used = 0;
                __atomic_fetch_sub(&g_bsd_flock_used, 1, __ATOMIC_RELEASE);
                changed = 1;
            }
        }
        if (changed)
            fs_flock_trim_locked();
        bool wake_waiters = changed && fs_lock_changed_locked();
        spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
        if (wake_waiters)
            fs_lock_wake_waiters();
        return 0;
    }

    int type = (op == LOCK_EX) ? F_WRLCK : F_RDLCK;

retry:
    uint64_t flags = spin_lock_irqsave(&g_file_lock_table_lock);
    for (int i = 0; i < g_bsd_flock_limit; i++) {
        if (!g_bsd_flocks[i].used || g_bsd_flocks[i].key != key ||
            g_bsd_flocks[i].owner == vf)
            continue;
        if (g_bsd_flocks[i].type == F_RDLCK && type == F_RDLCK)
            continue;
        if (operation & LOCK_NB) {
            spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
            return -EAGAIN;
        }
        int r = fs_lock_wait(flags);
        if (r < 0)
            return r;
        goto retry;
    }

    for (int i = 0; i < g_bsd_flock_limit; i++) {
        if (g_bsd_flocks[i].used &&
            g_bsd_flocks[i].key == key &&
            g_bsd_flocks[i].owner == vf) {
            g_bsd_flocks[i].type = type;
            bool wake_waiters = fs_lock_changed_locked();
            spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
            if (wake_waiters)
                fs_lock_wake_waiters();
            return 0;
        }
    }

    for (int i = 0; i < FS_FILE_LOCK_MAX; i++) {
        if (!g_bsd_flocks[i].used) {
            g_bsd_flocks[i].used = 1;
            __atomic_fetch_add(&g_bsd_flock_used, 1, __ATOMIC_RELEASE);
            g_bsd_flocks[i].key = key;
            g_bsd_flocks[i].owner = vf;
            g_bsd_flocks[i].type = type;
            if (i >= g_bsd_flock_limit)
                g_bsd_flock_limit = i + 1;
            bool wake_waiters = fs_lock_changed_locked();
            spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
            if (wake_waiters)
                fs_lock_wake_waiters();
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_file_lock_table_lock, flags);
    return -ENOLCK;
}
