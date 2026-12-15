/*
 * Linux 6.14+ /dev/ntsync kernel synchronization driver.
 *
 * Implements Windows NT synchronization primitives (semaphore, recursive mutex
 * with owner tracking and EOWNERDEAD abandonment, manual/auto-reset event)
 * plus atomic WAIT_ANY / WAIT_ALL, alertable waits, and realtime/monotonic
 * timeouts.  Each open("/dev/ntsync") creates an independent ntsync_dev_t
 * domain whose child objects are exported as anonymous vfile descriptors.
 *
 * Locking & wakeup invariants:
 * - All object state transitions and waiter-list mutations within a device
 *   domain are serialized by ntsync_dev_t.lock, eliminating lock-ordering
 *   hazards across arbitrary WAIT_ALL object sets.
 * - Each waiting task preallocates a detached wake node before taking
 *   dev->lock.  Satisfied waiters are detached into a FIFO wake list within
 *   one indivisible dev->lock transaction (so manual-reset pulse never drops
 *   dev->lock mid-pulse regardless of waiter count), and woken only after
 *   releasing dev->lock, keeping scheduler lock order strictly outside it.
 */
#include "fs/ntsync.h"

#include "core/consts.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "core/string.h"
#include "core/timekeeping.h"
#include "core/timer.h"
#include "fs/anonfd.h"
#include "fs/fdtable.h"
#include "fs/file.h"
#include "mm/slab.h"
#include "proc/park.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

enum ntsync_obj_type {
    NTSYNC_TYPE_SEM = 1,
    NTSYNC_TYPE_MUTEX = 2,
    NTSYNC_TYPE_EVENT = 3,
};

struct ntsync_q;
struct ntsync_obj;

typedef struct ntsync_q_entry {
    struct ntsync_q_entry *prev;
    struct ntsync_q_entry *next;
    struct ntsync_q *q;
    struct ntsync_obj *obj;
    uint32_t index;
    uint8_t is_all;
    uint8_t linked;
} ntsync_q_entry_t;

typedef struct ntsync_list {
    ntsync_q_entry_t *head;
    ntsync_q_entry_t *tail;
} ntsync_list_t;

typedef struct ntsync_dev {
    refcount_t refs;
    spinlock_t lock;
} ntsync_dev_t;

typedef struct ntsync_obj {
    ntsync_dev_t *dev;
    enum ntsync_obj_type type;
    union {
        struct {
            uint32_t count;
            uint32_t max;
        } sem;
        struct {
            uint32_t owner;
            uint32_t count;
            uint8_t abandoned;
        } mutex;
        struct {
            uint8_t manual;
            uint8_t signaled;
        } event;
    } u;
    ntsync_list_t any_waiters;
    ntsync_list_t all_waiters;
} ntsync_obj_t;

typedef struct ntsync_wake_node {
    struct ntsync_wake_node *next;
    task_t *task;
    uint64_t seq;
} ntsync_wake_node_t;

typedef struct ntsync_wake_list {
    ntsync_wake_node_t *head;
    ntsync_wake_node_t *tail;
} ntsync_wake_list_t;

typedef struct ntsync_q {
    proc_wait_token_t token;
    ntsync_wake_node_t *wake_node; /* preallocated by waiter; ownership moves to waker */
    uint32_t owner;
    uint32_t count;
    uint32_t total; /* count + (has_alert ? 1 : 0) */
    int signaled;   /* -1 while waiting, >= 0 once satisfied */
    uint8_t all;
    uint8_t has_alert;
    uint8_t ownerdead;
    uint8_t overflow;
    ntsync_q_entry_t entries[NTSYNC_MAX_WAIT_COUNT + 1U];
} ntsync_q_t;

static vfile_ops_t g_ntsync_obj_ops;

static void ntsync_dev_get(ntsync_dev_t *dev)
{
    if (dev)
        refcount_inc(&dev->refs);
}

static void ntsync_dev_put(ntsync_dev_t *dev)
{
    if (dev && refcount_dec_and_test(&dev->refs))
        kfree(dev);
}

static void ntsync_list_append(ntsync_list_t *list, ntsync_q_entry_t *e)
{
    e->prev = list->tail;
    e->next = NULL;
    if (list->tail)
        list->tail->next = e;
    else
        list->head = e;
    list->tail = e;
    e->linked = 1;
}

static void ntsync_list_remove(ntsync_list_t *list, ntsync_q_entry_t *e)
{
    if (!e->linked)
        return;
    if (e->prev)
        e->prev->next = e->next;
    else
        list->head = e->next;
    if (e->next)
        e->next->prev = e->prev;
    else
        list->tail = e->prev;
    e->prev = NULL;
    e->next = NULL;
    e->linked = 0;
}

static void ntsync_q_unlink_all_locked(ntsync_q_t *q)
{
    for (uint32_t i = 0; i < q->total; i++) {
        ntsync_q_entry_t *e = &q->entries[i];
        if (!e->linked)
            continue;
        ntsync_list_t *list = e->is_all ? &e->obj->all_waiters : &e->obj->any_waiters;
        ntsync_list_remove(list, e);
    }
}

static void ntsync_wake_list_push_locked(ntsync_wake_list_t *list, ntsync_q_t *q)
{
    ntsync_wake_node_t *wn = q->wake_node;
    if (!wn)
        return;
    q->wake_node = NULL;
    if (!q->token.task || !q->token.seq) {
        wn->task = NULL;
        wn->seq = 0;
    } else {
        proc_get(q->token.task);
        wn->task = q->token.task;
        wn->seq = q->token.seq;
    }
    wn->next = NULL;
    if (list->tail)
        list->tail->next = wn;
    else
        list->head = wn;
    list->tail = wn;
}

static void ntsync_wake_list_flush(ntsync_wake_list_t *list)
{
    ntsync_wake_node_t *wn = list->head;
    list->head = NULL;
    list->tail = NULL;
    while (wn) {
        ntsync_wake_node_t *next = wn->next;
        if (wn->task) {
            proc_try_wake(wn->task, wn->seq, PROC_WAKE_EVENT);
            proc_put(wn->task);
        }
        kfree(wn);
        wn = next;
    }
}

static bool ntsync_is_signaled_locked(const ntsync_obj_t *obj, uint32_t owner)
{
    switch (obj->type) {
    case NTSYNC_TYPE_SEM:
        return obj->u.sem.count > 0;
    case NTSYNC_TYPE_MUTEX:
        if (obj->u.mutex.owner && obj->u.mutex.owner != owner)
            return false;
        return obj->u.mutex.count < UINT32_MAX;
    case NTSYNC_TYPE_EVENT:
        return obj->u.event.signaled != 0;
    default:
        return false;
    }
}

static bool ntsync_would_overflow_locked(const ntsync_obj_t *obj, uint32_t owner)
{
    return obj->type == NTSYNC_TYPE_MUTEX &&
           obj->u.mutex.owner == owner &&
           obj->u.mutex.count == UINT32_MAX;
}

/* Caller has verified ntsync_is_signaled_locked(obj, owner) is true. */
static void ntsync_acquire_locked(ntsync_obj_t *obj, uint32_t owner, uint8_t *ownerdead)
{
    switch (obj->type) {
    case NTSYNC_TYPE_SEM:
        obj->u.sem.count--;
        break;
    case NTSYNC_TYPE_MUTEX:
        if (obj->u.mutex.owner == owner) {
            obj->u.mutex.count++;
        } else {
            if (obj->u.mutex.abandoned) {
                obj->u.mutex.abandoned = 0;
                if (ownerdead)
                    *ownerdead = 1;
            }
            obj->u.mutex.owner = owner;
            obj->u.mutex.count = 1;
        }
        break;
    case NTSYNC_TYPE_EVENT:
        if (!obj->u.event.manual)
            obj->u.event.signaled = 0;
        break;
    }
}

/*
 * Satisfy all eligible WAIT_ALL and WAIT_ANY waiters on @obj inside one
 * indivisible dev->lock transaction.  Each waiter's preallocated wake node is
 * transferred onto @wakes so arbitrarily many waiters can be woken after
 * dev->lock is released without ever exposing an intermediate pulse state.
 */
static void ntsync_wake_waiters_locked(ntsync_obj_t *obj, ntsync_wake_list_t *wakes)
{
    /* 1. Check WAIT_ALL waiters first so they are not starved by WAIT_ANY. */
    ntsync_q_entry_t *e = obj->all_waiters.head;
    while (e) {
        ntsync_q_entry_t *next = e->next;
        ntsync_q_t *q = e->q;

        if (q->signaled >= 0 || q->overflow) {
            e = next;
            continue;
        }

        bool can_acquire = (q->count > 0);
        bool overflow = false;
        for (uint32_t i = 0; i < q->count; i++) {
            ntsync_obj_t *o = q->entries[i].obj;
            if (ntsync_would_overflow_locked(o, q->owner)) {
                overflow = true;
                break;
            }
            if (!ntsync_is_signaled_locked(o, q->owner)) {
                can_acquire = false;
                break;
            }
        }

        if (overflow) {
            q->overflow = 1;
            ntsync_q_unlink_all_locked(q);
            ntsync_wake_list_push_locked(wakes, q);
            e = next;
            continue;
        }

        if (can_acquire) {
            uint8_t dead = 0;
            for (uint32_t i = 0; i < q->count; i++)
                ntsync_acquire_locked(q->entries[i].obj, q->owner, &dead);
            q->ownerdead = dead;
            q->signaled = 0;
            ntsync_q_unlink_all_locked(q);
            ntsync_wake_list_push_locked(wakes, q);
        }

        e = next;
    }

    /* 2. Check WAIT_ANY waiters in FIFO order. */
    e = obj->any_waiters.head;
    while (e) {
        ntsync_q_t *q = e->q;

        if (q->signaled >= 0 || q->overflow) {
            e = e->next;
            continue;
        }

        if (ntsync_would_overflow_locked(obj, q->owner)) {
            q->overflow = 1;
            ntsync_q_unlink_all_locked(q);
            ntsync_wake_list_push_locked(wakes, q);
            e = obj->any_waiters.head;
            continue;
        }

        if (!ntsync_is_signaled_locked(obj, q->owner)) {
            if (obj->type == NTSYNC_TYPE_MUTEX && obj->u.mutex.owner != 0) {
                /* Owned by some thread; a waiter with matching owner might sit later. */
                e = e->next;
                continue;
            }
            break;
        }

        uint8_t dead = 0;
        ntsync_acquire_locked(obj, q->owner, &dead);
        q->ownerdead = dead;
        q->signaled = (int)e->index;
        ntsync_q_unlink_all_locked(q);
        ntsync_wake_list_push_locked(wakes, q);
        /* Restart from head because WAIT_ANY may hold duplicate entries of obj. */
        e = obj->any_waiters.head;
    }
}

static void ntsync_wake_obj(ntsync_obj_t *obj, bool clear_event_after)
{
    ntsync_dev_t *dev = obj->dev;
    ntsync_wake_list_t wakes = { NULL, NULL };

    ntsync_wake_waiters_locked(obj, &wakes);
    if (clear_event_after)
        obj->u.event.signaled = 0;
    spin_unlock(&dev->lock);
    ntsync_wake_list_flush(&wakes);
}

static int ntsync_calc_deadline_ticks(uint64_t timeout_ns, uint32_t flags,
                                      uint64_t *deadline_ticks_out)
{
    if (timeout_ns == UINT64_MAX) {
        *deadline_ticks_out = 0;
        return 0;
    }
    if (timeout_ns == 0)
        return -ETIMEDOUT;

    uint64_t now_ts[2];
    if (flags & NTSYNC_WAIT_REALTIME)
        timekeeping_get_realtime(now_ts);
    else
        timekeeping_get_monotonic(now_ts);

    uint64_t now_ns = now_ts[0] * 1000000000ULL + now_ts[1];
    if (timeout_ns <= now_ns)
        return -ETIMEDOUT;

    uint64_t delta_ns = timeout_ns - now_ns;
    uint64_t hz = TICKS_PER_SEC;
    uint64_t sec = delta_ns / 1000000000ULL;
    uint64_t rem_ns = delta_ns % 1000000000ULL;

    if (hz == 0 || sec > (UINT64_MAX / 2ULL) / hz) {
        *deadline_ticks_out = 0;
        return 0;
    }

    uint64_t delta_ticks = sec * hz + (rem_ns * hz + 999999999ULL) / 1000000000ULL;
    if (delta_ticks == 0)
        delta_ticks = 1;

    uint64_t now_ticks = timer_get_ticks();
    uint64_t dl = now_ticks + delta_ticks;
    if (dl < now_ticks)
        dl = 0;
    *deadline_ticks_out = dl;
    return 0;
}

static int ntsync_try_immediate_locked(ntsync_obj_t **objs, uint32_t count,
                                       ntsync_obj_t *alert, bool all,
                                       uint32_t owner, uint32_t *out_index,
                                       uint8_t *out_ownerdead)
{
    *out_ownerdead = 0;

    if (!all) {
        for (uint32_t i = 0; i < count; i++) {
            if (ntsync_would_overflow_locked(objs[i], owner))
                return -EOVERFLOW;
            if (ntsync_is_signaled_locked(objs[i], owner)) {
                ntsync_acquire_locked(objs[i], owner, out_ownerdead);
                *out_index = i;
                return 1;
            }
        }
        if (alert) {
            if (ntsync_would_overflow_locked(alert, owner))
                return -EOVERFLOW;
            if (ntsync_is_signaled_locked(alert, owner)) {
                ntsync_acquire_locked(alert, owner, out_ownerdead);
                *out_index = count;
                return 1;
            }
        }
        return 0;
    }

    /* WAIT_ALL */
    if (count > 0) {
        bool all_ready = true;
        for (uint32_t i = 0; i < count; i++) {
            if (ntsync_would_overflow_locked(objs[i], owner))
                return -EOVERFLOW;
            if (!ntsync_is_signaled_locked(objs[i], owner)) {
                all_ready = false;
                break;
            }
        }
        if (all_ready) {
            for (uint32_t i = 0; i < count; i++)
                ntsync_acquire_locked(objs[i], owner, out_ownerdead);
            *out_index = 0;
            return 1;
        }
    }

    if (alert) {
        if (ntsync_would_overflow_locked(alert, owner))
            return -EOVERFLOW;
        if (ntsync_is_signaled_locked(alert, owner)) {
            ntsync_acquire_locked(alert, owner, out_ownerdead);
            *out_index = count;
            return 1;
        }
    }

    return 0;
}

static int ntsync_wait_objs(ntsync_dev_t *dev, void *user_arg, bool all)
{
    struct ntsync_wait_args args;
    if (!user_arg)
        return -EFAULT;
    if (copy_from_user(&args, user_arg, sizeof(args)) < 0)
        return -EFAULT;

    if ((args.flags & ~NTSYNC_WAIT_REALTIME) != 0)
        return -EINVAL;
    if (args.pad != 0)
        return -EINVAL;
    if (args.count > NTSYNC_MAX_WAIT_COUNT)
        return -EINVAL;
    if (args.count > 0 && args.objs == 0)
        return -EFAULT;

    int fds[NTSYNC_MAX_WAIT_COUNT];
    if (args.count > 0) {
        if (copy_from_user(fds, (void *)(uintptr_t)args.objs,
                           (size_t)args.count * sizeof(int)) < 0)
            return -EFAULT;
    }

    vfile_t *vfiles[NTSYNC_MAX_WAIT_COUNT + 1U];
    ntsync_obj_t *objs[NTSYNC_MAX_WAIT_COUNT];
    ntsync_obj_t *alert = NULL;
    uint32_t nvfiles = 0;
    int rc = 0;

    for (uint32_t i = 0; i < args.count; i++) {
        vfile_t *vf = fdtable_get_current_file_ref(fds[i]);
        if (!vf) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        vfiles[nvfiles++] = vf;
        if (vf->ops != &g_ntsync_obj_ops || !vf->priv) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        ntsync_obj_t *obj = (ntsync_obj_t *)vf->priv;
        if (obj->dev != dev) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        if (obj->type == NTSYNC_TYPE_MUTEX && args.owner == 0) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        objs[i] = obj;
    }

    if (args.alert != 0) {
        vfile_t *avf = fdtable_get_current_file_ref((int)args.alert);
        if (!avf) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        vfiles[nvfiles++] = avf;
        if (avf->ops != &g_ntsync_obj_ops || !avf->priv) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        alert = (ntsync_obj_t *)avf->priv;
        if (alert->dev != dev) {
            rc = -EINVAL;
            goto put_vfiles;
        }
        if (alert->type == NTSYNC_TYPE_MUTEX && args.owner == 0) {
            rc = -EINVAL;
            goto put_vfiles;
        }
    }

    /* WAIT_ALL forbids duplicate objects (matches Linux drivers/misc/ntsync.c). */
    if (all && args.count > 1) {
        for (uint32_t i = 0; i < args.count; i++) {
            for (uint32_t j = i + 1; j < args.count; j++) {
                if (objs[i] == objs[j]) {
                    rc = -EINVAL;
                    goto put_vfiles;
                }
            }
        }
    }

    /* Fast path: try immediate acquisition without allocating waiter state. */
    uint32_t out_index = 0;
    uint8_t out_ownerdead = 0;
    spin_lock(&dev->lock);
    int imm = ntsync_try_immediate_locked(objs, args.count, alert, all,
                                          args.owner, &out_index, &out_ownerdead);
    spin_unlock(&dev->lock);
    if (imm < 0) {
        rc = imm;
        goto put_vfiles;
    }
    if (imm > 0) {
        args.index = out_index;
        if (copy_to_user(user_arg, &args, sizeof(args)) < 0)
            rc = -EFAULT;
        else
            rc = out_ownerdead ? -EOWNERDEAD : 0;
        goto put_vfiles;
    }

    if (args.timeout == 0) {
        rc = -ETIMEDOUT;
        goto put_vfiles;
    }

    ntsync_q_t *q = kcalloc(1, sizeof(*q));
    if (!q) {
        rc = -ENOMEM;
        goto put_vfiles;
    }

    q->owner = args.owner;
    q->count = args.count;
    q->all = all ? 1 : 0;
    q->has_alert = alert ? 1 : 0;
    q->total = args.count + (alert ? 1U : 0U);

    for (uint32_t i = 0; i < args.count; i++) {
        q->entries[i].q = q;
        q->entries[i].obj = objs[i];
        q->entries[i].index = i;
        q->entries[i].is_all = all ? 1 : 0;
    }
    if (alert) {
        q->entries[args.count].q = q;
        q->entries[args.count].obj = alert;
        q->entries[args.count].index = args.count;
        q->entries[args.count].is_all = 0;
    }

    for (;;) {
        uint64_t deadline = 0;
        int trc = ntsync_calc_deadline_ticks(args.timeout, args.flags, &deadline);
        if (trc < 0) {
            rc = trc;
            break;
        }

        if (!q->wake_node) {
            q->wake_node = kcalloc(1, sizeof(*q->wake_node));
            if (!q->wake_node) {
                rc = -ENOMEM;
                break;
            }
        }

        proc_wait_token_t token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
        if (!token.task) {
            rc = (token.prepare_error == PROC_PARK_PREPARE_TIMEOUT_CAPACITY)
                     ? -EAGAIN
                     : -ENOMEM;
            break;
        }

        spin_lock(&dev->lock);
        imm = ntsync_try_immediate_locked(objs, args.count, alert, all,
                                          args.owner, &out_index, &out_ownerdead);
        if (imm != 0) {
            spin_unlock(&dev->lock);
            (void)proc_park_cancel(token);
            proc_park_finish(token);
            if (imm < 0) {
                rc = imm;
            } else {
                args.index = out_index;
                if (copy_to_user(user_arg, &args, sizeof(args)) < 0)
                    rc = -EFAULT;
                else
                    rc = out_ownerdead ? -EOWNERDEAD : 0;
            }
            break;
        }

        q->token = token;
        q->signaled = -1;
        q->ownerdead = 0;
        q->overflow = 0;
        for (uint32_t i = 0; i < q->total; i++) {
            ntsync_q_entry_t *e = &q->entries[i];
            ntsync_list_t *list = e->is_all ? &e->obj->all_waiters : &e->obj->any_waiters;
            ntsync_list_append(list, e);
        }
        spin_unlock(&dev->lock);

        proc_wake_reason_t reason = proc_park_commit(token);

        spin_lock(&dev->lock);
        ntsync_q_unlink_all_locked(q);
        int signaled = q->signaled;
        uint8_t dead = q->ownerdead;
        uint8_t ovf = q->overflow;
        q->token.task = NULL;
        q->token.seq = 0;
        spin_unlock(&dev->lock);

        proc_park_finish(token);

        if (ovf) {
            rc = -EOVERFLOW;
            break;
        }
        if (signaled >= 0) {
            args.index = (uint32_t)signaled;
            if (copy_to_user(user_arg, &args, sizeof(args)) < 0)
                rc = -EFAULT;
            else
                rc = dead ? -EOWNERDEAD : 0;
            break;
        }
        if (proc_wake_reason_is_task_interrupt(reason)) {
            rc = -ERESTARTSYS;
            break;
        }
        /* Spurious wake or timer tick expiry: loop and recheck clock deadline. */
    }

    if (q->wake_node)
        kfree(q->wake_node);
    kfree(q);

put_vfiles:
    for (uint32_t i = 0; i < nvfiles; i++)
        vfs_put_file(vfiles[i]);
    return rc;
}

static int ntsync_obj_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    ntsync_obj_t *obj = vf ? (ntsync_obj_t *)vf->priv : NULL;
    if (!obj || !obj->dev)
        return -EBADF;
    ntsync_dev_t *dev = obj->dev;

    switch (req) {
    case NTSYNC_IOC_SEM_RELEASE: {
        if (obj->type != NTSYNC_TYPE_SEM)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        uint32_t addend = 0;
        if (copy_from_user(&addend, arg, sizeof(addend)) < 0)
            return -EFAULT;

        spin_lock(&dev->lock);
        if (addend > obj->u.sem.max - obj->u.sem.count) {
            spin_unlock(&dev->lock);
            return -EOVERFLOW;
        }
        uint32_t prev = obj->u.sem.count;
        obj->u.sem.count += addend;
        if (addend > 0)
            ntsync_wake_obj(obj, false);
        else
            spin_unlock(&dev->lock);

        if (copy_to_user(arg, &prev, sizeof(prev)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_SEM_READ: {
        if (obj->type != NTSYNC_TYPE_SEM)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        struct ntsync_sem_args out;
        spin_lock(&dev->lock);
        out.count = obj->u.sem.count;
        out.max = obj->u.sem.max;
        spin_unlock(&dev->lock);
        if (copy_to_user(arg, &out, sizeof(out)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_MUTEX_UNLOCK: {
        if (obj->type != NTSYNC_TYPE_MUTEX)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        struct ntsync_mutex_args args;
        if (copy_from_user(&args, arg, sizeof(args)) < 0)
            return -EFAULT;
        if (args.owner == 0)
            return -EINVAL;

        spin_lock(&dev->lock);
        if (obj->u.mutex.owner != args.owner) {
            spin_unlock(&dev->lock);
            return -EPERM;
        }
        args.count = obj->u.mutex.count;
        obj->u.mutex.count--;
        if (obj->u.mutex.count == 0) {
            obj->u.mutex.owner = 0;
            ntsync_wake_obj(obj, false);
        } else {
            spin_unlock(&dev->lock);
        }

        if (copy_to_user(arg, &args, sizeof(args)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_MUTEX_KILL: {
        if (obj->type != NTSYNC_TYPE_MUTEX)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        uint32_t owner = 0;
        if (copy_from_user(&owner, arg, sizeof(owner)) < 0)
            return -EFAULT;
        if (owner == 0)
            return -EINVAL;

        spin_lock(&dev->lock);
        if (obj->u.mutex.owner != owner) {
            spin_unlock(&dev->lock);
            return -EPERM;
        }
        obj->u.mutex.owner = 0;
        obj->u.mutex.count = 0;
        obj->u.mutex.abandoned = 1;
        ntsync_wake_obj(obj, false);
        return 0;
    }

    case NTSYNC_IOC_MUTEX_READ: {
        if (obj->type != NTSYNC_TYPE_MUTEX)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        struct ntsync_mutex_args out;
        spin_lock(&dev->lock);
        if (obj->u.mutex.abandoned) {
            spin_unlock(&dev->lock);
            return -EOWNERDEAD;
        }
        out.owner = obj->u.mutex.owner;
        out.count = obj->u.mutex.count;
        spin_unlock(&dev->lock);
        if (copy_to_user(arg, &out, sizeof(out)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_EVENT_SET: {
        if (obj->type != NTSYNC_TYPE_EVENT)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        spin_lock(&dev->lock);
        uint32_t prev = obj->u.event.signaled;
        obj->u.event.signaled = 1;
        ntsync_wake_obj(obj, false);
        if (copy_to_user(arg, &prev, sizeof(prev)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_EVENT_RESET: {
        if (obj->type != NTSYNC_TYPE_EVENT)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        spin_lock(&dev->lock);
        uint32_t prev = obj->u.event.signaled;
        obj->u.event.signaled = 0;
        spin_unlock(&dev->lock);
        if (copy_to_user(arg, &prev, sizeof(prev)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_EVENT_PULSE: {
        if (obj->type != NTSYNC_TYPE_EVENT)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        spin_lock(&dev->lock);
        uint32_t prev = obj->u.event.signaled;
        obj->u.event.signaled = 1;
        ntsync_wake_obj(obj, true);
        if (copy_to_user(arg, &prev, sizeof(prev)) < 0)
            return -EFAULT;
        return 0;
    }

    case NTSYNC_IOC_EVENT_READ: {
        if (obj->type != NTSYNC_TYPE_EVENT)
            return -EINVAL;
        if (!arg)
            return -EFAULT;
        struct ntsync_event_args out;
        spin_lock(&dev->lock);
        out.manual = obj->u.event.manual;
        out.signaled = obj->u.event.signaled;
        spin_unlock(&dev->lock);
        if (copy_to_user(arg, &out, sizeof(out)) < 0)
            return -EFAULT;
        return 0;
    }

    default:
        return -ENOTTY;
    }
}

static int ntsync_obj_close(vfile_t *vf)
{
    if (!vf || !vf->priv)
        return 0;
    ntsync_obj_t *obj = (ntsync_obj_t *)vf->priv;
    vf->priv = NULL;
    ntsync_dev_put(obj->dev);
    kfree(obj);
    return 0;
}

static vfile_ops_t g_ntsync_obj_ops = {
    .ioctl = ntsync_obj_ioctl,
    .close = ntsync_obj_close,
};

static int ntsync_install_obj(ntsync_dev_t *dev, ntsync_obj_t *obj, const char *anon_name)
{
    vfile_t *vf = vfile_alloc();
    if (!vf) {
        kfree(obj);
        return -ENOMEM;
    }
    ntsync_dev_get(dev);
    obj->dev = dev;
    vf->flags = O_RDWR;
    vf->ops = &g_ntsync_obj_ops;
    vf->priv = obj;
    strncpy(vf->path, anon_name, sizeof(vf->path) - 1);
    vf->path[sizeof(vf->path) - 1] = '\0';
    vfile_ref_init(vf, 1);
    return anonfd_install_vfile(vf, O_CLOEXEC);
}

static int ntsync_dev_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    ntsync_dev_t *dev = vf ? (ntsync_dev_t *)vf->priv : NULL;
    if (!dev)
        return -EBADF;

    switch (req) {
    case NTSYNC_IOC_CREATE_SEM: {
        if (!arg)
            return -EFAULT;
        struct ntsync_sem_args args;
        if (copy_from_user(&args, arg, sizeof(args)) < 0)
            return -EFAULT;
        if (args.count > args.max)
            return -EINVAL;
        ntsync_obj_t *obj = kcalloc(1, sizeof(*obj));
        if (!obj)
            return -ENOMEM;
        obj->type = NTSYNC_TYPE_SEM;
        obj->u.sem.count = args.count;
        obj->u.sem.max = args.max;
        return ntsync_install_obj(dev, obj, "anon_inode:[ntsync-sem]");
    }

    case NTSYNC_IOC_CREATE_MUTEX: {
        if (!arg)
            return -EFAULT;
        struct ntsync_mutex_args args;
        if (copy_from_user(&args, arg, sizeof(args)) < 0)
            return -EFAULT;
        if ((!args.owner) != (!args.count))
            return -EINVAL;
        ntsync_obj_t *obj = kcalloc(1, sizeof(*obj));
        if (!obj)
            return -ENOMEM;
        obj->type = NTSYNC_TYPE_MUTEX;
        obj->u.mutex.owner = args.owner;
        obj->u.mutex.count = args.count;
        return ntsync_install_obj(dev, obj, "anon_inode:[ntsync-mutex]");
    }

    case NTSYNC_IOC_CREATE_EVENT: {
        if (!arg)
            return -EFAULT;
        struct ntsync_event_args args;
        if (copy_from_user(&args, arg, sizeof(args)) < 0)
            return -EFAULT;
        ntsync_obj_t *obj = kcalloc(1, sizeof(*obj));
        if (!obj)
            return -ENOMEM;
        obj->type = NTSYNC_TYPE_EVENT;
        obj->u.event.manual = args.manual ? 1 : 0;
        obj->u.event.signaled = args.signaled ? 1 : 0;
        return ntsync_install_obj(dev, obj, "anon_inode:[ntsync-event]");
    }

    case NTSYNC_IOC_WAIT_ANY:
        return ntsync_wait_objs(dev, arg, false);

    case NTSYNC_IOC_WAIT_ALL:
        return ntsync_wait_objs(dev, arg, true);

    default:
        return -ENOTTY;
    }
}

static int ntsync_dev_close(vfile_t *vf)
{
    if (!vf || !vf->priv)
        return 0;
    ntsync_dev_t *dev = (ntsync_dev_t *)vf->priv;
    vf->priv = NULL;
    ntsync_dev_put(dev);
    return 0;
}

int ntsync_dev_open(vfile_t *vf)
{
    ntsync_dev_t *dev = kcalloc(1, sizeof(*dev));
    if (!dev)
        return -ENOMEM;
    refcount_set(&dev->refs, 1);
    dev->lock = (spinlock_t)SPINLOCK_INIT;
    vf->ops = &g_ntsync_dev_ops;
    vf->priv = dev;
    return 0;
}

vfile_ops_t g_ntsync_dev_ops = {
    .ioctl = ntsync_dev_ioctl,
    .close = ntsync_dev_close,
};
