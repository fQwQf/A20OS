#include "core/types.h"
#include "core/string.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "sys/usercopy.h"
#include "ipc/ipc.h"
#include "proc/proc.h"
#include "ipc/objstats.h"
#include "fs/readiness.h"
#include "fs/vfs.h"
#include "core/poll.h"

extern int64_t a20_eventq_cancel_rust(a20_eventq_t *eq,
                                      a20_handle_t target_h);
extern void a20_eventq_destroy_object_rust(void *object, uint16_t object_type);
extern void a20_eventq_destroy_types_rust(void *object, uint32_t type_mask);
extern void a20_event_notify_rust(void *object, uint16_t target_type,
                                  uint32_t event_type, uint64_t data0,
                                  uint64_t data1);
extern void a20_event_notify_rust_locked(void *object, uint16_t target_type,
                                         uint32_t event_type, uint64_t data0,
                                         uint64_t data1, uint64_t bucket_flags);
extern void a20_fs_notify_rust(void *vnode, uint32_t event_type,
                               const char *name, uint64_t data0,
                               uint64_t data1);
extern void a20_fs_notify_rust_locked(void *vnode, uint32_t event_type,
                                      const char *name, uint64_t data0,
                                      uint64_t data1, uint64_t bucket_flags);

#define A20_EVQ_HASH_BITS  8
#define A20_EVQ_HASH_SIZE  (1u << A20_EVQ_HASH_BITS)
#define A20_EVQ_HASH_MASK  (A20_EVQ_HASH_SIZE - 1)

typedef struct a20_obj_watch_node {
    void                       *object;
    a20_watch_entry_t          *entry;
    struct a20_obj_watch_node  *next;
} a20_obj_watch_node_t;

/* One lock per bucket instead of a single global hash lock: every operation
 * (watch/cancel/notify/destroy) touches exactly one bucket, so per-bucket
 * locks keep watch delivery on unrelated objects parallel.  The lock order
 * contract is unchanged and now reads "hash bucket -> owner eq->lock"; no
 * operation ever holds two different bucket locks. */
static spinlock_t              g_evq_hash_locks[A20_EVQ_HASH_SIZE];
static a20_obj_watch_node_t   *g_evq_hash[A20_EVQ_HASH_SIZE];
static uint32_t                g_evq_watch_count;
static int                     g_evq_hash_initialized;

static void evq_hash_init(void)
{
    if (!g_evq_hash_initialized) {
        for (uint32_t i = 0; i < A20_EVQ_HASH_SIZE; i++)
            spin_init(&g_evq_hash_locks[i]);
        memset(g_evq_hash, 0, sizeof(g_evq_hash));
        g_evq_hash_initialized = 1;
    }
}

static uint32_t evq_hash_ptr(void *ptr)
{
    uintptr_t v = (uintptr_t)ptr;
    v = ((v >> 4) ^ (v >> 16)) & A20_EVQ_HASH_MASK;
    return (uint32_t)v;
}

static void evq_hash_insert_locked(void *object, a20_watch_entry_t *entry,
                                   a20_obj_watch_node_t *node)
{
    uint32_t idx = evq_hash_ptr(object);
    node->object = object;
    node->entry = entry;
    node->next = g_evq_hash[idx];
    g_evq_hash[idx] = node;
    __atomic_fetch_add(&g_evq_watch_count, 1u, __ATOMIC_RELEASE);
}

static bool evq_hash_remove_locked(void *object, a20_watch_entry_t *entry)
{
    uint32_t idx = evq_hash_ptr(object);
    a20_obj_watch_node_t **pp = &g_evq_hash[idx];
    while (*pp) {
        if ((*pp)->entry == entry) {
            a20_obj_watch_node_t *del = *pp;
            *pp = del->next;
            __atomic_fetch_sub(&g_evq_watch_count, 1u, __ATOMIC_RELEASE);
            kfree(del);
            return true;
        }
        pp = &(*pp)->next;
    }
    return false;
}

typedef struct a20_eventq_notify_ring_view {
    a20_pending_event_t *ring;
    uint32_t *cap;
    uint32_t *head;
    uint32_t *tail;
    uint32_t *count;
} a20_eventq_notify_ring_view_t;
_Static_assert(__builtin_offsetof(a20_watch_entry_t, target_handle) == 0,
               "Rust event queue watch handle ABI");
_Static_assert(__builtin_offsetof(a20_watch_entry_t, target_object) ==
                   ((sizeof(void *) + 3) & ~(sizeof(void *) - 1)),
               "Rust event queue watch object ABI");
_Static_assert(__builtin_offsetof(a20_eventq_notify_ring_view_t, count) ==
                   4 * sizeof(void *), "Rust event queue ring view ABI");
_Static_assert(sizeof(a20_eventq_notify_ring_view_t) == 5 * sizeof(void *),
               "Rust event queue ring view size");
_Static_assert(__builtin_offsetof(a20_pending_event_t, fs_name) == 48,
               "Rust event queue event payload ABI");
_Static_assert(sizeof(a20_pending_event_t) == 80,
               "Rust event queue event size");


uint64_t a20_eventq_cancel_lock_queue(a20_eventq_t *eq)
{ return spin_lock_irqsave(&eq->lock); }
void a20_eventq_cancel_unlock_queue(a20_eventq_t *eq, uint64_t flags)
{ spin_unlock_irqrestore(&eq->lock, flags); }
static uint64_t evq_readiness_mask(void)
{
    return A20_EVENT_MASK(A20_EVENT_READABLE) |
           A20_EVENT_MASK(A20_EVENT_WRITABLE) |
           A20_EVENT_MASK(A20_EVENT_ERROR) |
           A20_EVENT_MASK(A20_EVENT_CLOSED) |
           A20_EVENT_MASK(A20_EVENT_ACCEPT_READY) |
           A20_EVENT_MASK(A20_EVENT_MESSAGE_READY);
}

static uint32_t *eventq_query_count(a20_eventq_t *eq,
                                    const a20_watch_entry_t *watch)
{
    if (a20_object_is_vfile_backed(watch->target_type))
        return watch->event_mask & evq_readiness_mask() ?
               &eq->file_watch_count : NULL;

    return watch->flags & A20_WATCH_F_LEVEL ? &eq->level_watch_count : NULL;
}

static void eventq_watch_added(a20_eventq_t *eq, const a20_watch_entry_t *watch)
{
    eq->watch_count++;
    uint32_t *count = eventq_query_count(eq, watch);
    if (count)
        (*count)++;
}

a20_watch_entry_t **a20_eventq_cancel_watches(a20_eventq_t *eq)
{ return &eq->watches; }

void a20_eventq_watch_removed(a20_eventq_t *eq, const a20_watch_entry_t *watch)
{
    if (eq->watch_count)
        eq->watch_count--;
    uint32_t *count = eventq_query_count(eq, watch);
    if (count)
        (*count)--;
}
uint64_t a20_eventq_cancel_lock_bucket(void *object)
{
    evq_hash_init();
    return spin_lock_irqsave(&g_evq_hash_locks[evq_hash_ptr(object)]);
}
void a20_eventq_cancel_unlock_bucket(void *object, uint64_t flags)
{ spin_unlock_irqrestore(&g_evq_hash_locks[evq_hash_ptr(object)], flags); }
void a20_eventq_cancel_remove_reverse(void *object, a20_watch_entry_t *entry)
{ (void)evq_hash_remove_locked(object, entry); }
void a20_eventq_cancel_free(a20_watch_entry_t *entry) { kfree(entry); }
void a20_eventq_cancel_wake(a20_eventq_t *eq)
{ wait_queue_wake_all(&eq->waiters, 0, PROC_WAKE_EVENT); }
void a20_eventq_notify_bucket_head(void *object, a20_obj_watch_node_t **out)
{ *out = g_evq_hash[evq_hash_ptr(object)]; }
void a20_eventq_destroy_bucket_head(void *object, a20_obj_watch_node_t ***out)
{ *out = &g_evq_hash[evq_hash_ptr(object)]; }
void a20_eventq_destroy_free_node(a20_obj_watch_node_t *node)
{
    __atomic_fetch_sub(&g_evq_watch_count, 1u, __ATOMIC_RELEASE);
    kfree(node);
}
int a20_eventq_destroy_try_ref(a20_eventq_t *eq)
{ return refcount_inc_not_zero(&eq->refcount); }
void a20_eventq_destroy_put(a20_eventq_t *eq) { a20_eventq_release(eq); }
void a20_eventq_notify_ring_view(a20_eventq_t *eq,
                                a20_eventq_notify_ring_view_t *view)
{
    view->ring = eq->ring;
    view->cap = &eq->ring_cap;
    view->head = &eq->ring_head;
    view->tail = &eq->ring_tail;
    view->count = &eq->ring_count;
}
void a20_eventq_notify_wake_one(a20_eventq_t *eq)
{ wait_queue_wake_one(&eq->waiters, 0, PROC_WAKE_EVENT); }

a20_eventq_t *a20_eventq_create(uint32_t capacity_hint)
{
    if (capacity_hint == 0) capacity_hint = A20_EVQ_DEFAULT_CAP;

    a20_eventq_t *eq = kmalloc(sizeof(*eq));
    if (!eq) return NULL;
    memset(eq, 0, sizeof(*eq));

    refcount_set(&eq->refcount, 1);
    spin_init(&eq->lock);
    spin_set_debug(&eq->lock, "a20_eventq", eq);
    wait_queue_init(&eq->waiters);
    spin_set_debug(&eq->waiters.lock, "a20_eventq.waiters", eq);
    eq->ring_cap = capacity_hint;
    eq->ring = kmalloc(eq->ring_cap * sizeof(a20_pending_event_t));
    if (!eq->ring) { kfree(eq); return NULL; }
    memset(eq->ring, 0, eq->ring_cap * sizeof(a20_pending_event_t));
    a20_objstat_add(&g_a20_objstats.eventqs, 1);
    return eq;
}

static int64_t eventq_watch(a20_eventq_t *eq, a20_handle_t target_h, void *target_obj,
                         uint16_t target_type, uint64_t event_mask, uint64_t user_data,
                         uint16_t watch_flags, const char *fs_prefix)
{
    if (!eq || !target_obj) return -A20_ERR_INVALID_ARGUMENT;

    a20_watch_entry_t *w = kmalloc(sizeof(*w));
    if (!w) return -A20_ERR_NO_MEMORY;
    a20_obj_watch_node_t *node = kmalloc(sizeof(*node));
    if (!node) { kfree(w); return -A20_ERR_NO_MEMORY; }

    w->target_handle = target_h;
    w->target_object = target_obj;
    w->target_type = target_type;
    w->event_mask = event_mask;
    w->user_data = user_data;
    w->flags = watch_flags;
    memset(w->fs_prefix, 0, sizeof(w->fs_prefix));
    if (fs_prefix)
        strncpy(w->fs_prefix, fs_prefix, sizeof(w->fs_prefix) - 1);
    w->owner_queue = eq;
    w->next = NULL;

    evq_hash_init();
    uint32_t idx = evq_hash_ptr(target_obj);
    uint64_t hash_flags = spin_lock_irqsave(&g_evq_hash_locks[idx]);
    uint64_t eq_flags = spin_lock_irqsave(&eq->lock);
    /* Only watches on the same queue+object+type update in place.  The
     * reverse bucket already indexes the object, so use it instead of walking
     * the queue's whole watch list: a single queue with many distinct
     * subscriptions would otherwise make each registration O(active_watches). */
    a20_watch_entry_t *old = NULL;
    if (eq->watch_count <= 4096) {
        for (old = eq->watches; old; old = old->next) {
            if (old->target_object == target_obj &&
                old->target_type == target_type)
                break;
        }
    } else {
        for (a20_obj_watch_node_t *it = g_evq_hash[idx]; it; it = it->next) {
            a20_watch_entry_t *candidate = it->entry;
            if (candidate->owner_queue == eq &&
                candidate->target_object == target_obj &&
                candidate->target_type == target_type) {
                old = candidate;
                break;
            }
        }
    }
    if (old) {
        a20_eventq_watch_removed(eq, old);
        old->event_mask = event_mask;
        old->user_data = user_data;
        old->target_handle = target_h;
        old->flags = watch_flags;
        memcpy(old->fs_prefix, w->fs_prefix, sizeof(old->fs_prefix));
        eventq_watch_added(eq, old);
        spin_unlock_irqrestore(&eq->lock, eq_flags);
        spin_unlock_irqrestore(&g_evq_hash_locks[idx], hash_flags);
        kfree(node);
        kfree(w);
        wait_queue_wake_all(&eq->waiters, 0, PROC_WAKE_EVENT);
        return A20_OK;
    }

    evq_hash_insert_locked(target_obj, w, node);
    w->next = eq->watches;
    eq->watches = w;
    eventq_watch_added(eq, w);
    spin_unlock_irqrestore(&eq->lock, eq_flags);
    spin_unlock_irqrestore(&g_evq_hash_locks[idx], hash_flags);
    wait_queue_wake_all(&eq->waiters, 0, PROC_WAKE_EVENT);
    return A20_OK;
}

int64_t a20_eventq_watch(a20_eventq_t *eq, a20_handle_t target_h,
                         void *target_obj, uint16_t target_type,
                         uint64_t event_mask, uint64_t user_data,
                         uint16_t watch_flags)
{
    return eventq_watch(eq, target_h, target_obj, target_type, event_mask,
                       user_data, watch_flags, NULL);
}

int64_t a20_eventq_watch_fs(a20_eventq_t *eq, a20_handle_t target_h,
                            void *vnode, uint64_t event_mask,
                            uint64_t user_data, const char *prefix)
{
    if (!prefix || strlen(prefix) >= sizeof(((a20_watch_entry_t *)0)->fs_prefix))
        return -A20_ERR_INVALID_ARGUMENT;
    return eventq_watch(eq, target_h, vnode, A20_OBJ_DIRECTORY, event_mask,
                       user_data, 0, prefix);
}

uint64_t a20_eventq_level_bits(const void *object, uint16_t type)
{
    uint64_t active = 0;

    switch (type) {
    case A20_OBJ_CHANNEL_ENDPOINT: {
        const a20_channel_ep_t *ep = (const a20_channel_ep_t *)object;
        /* The channel writer publishes msg_count under ep->lock; the event
         * queue does not hold that lock (and must not invert the order).  An
         * acquire load keeps level readiness from observing a stale zero and
         * parking the only receiver while a doorbell is already queued. */
        if (__atomic_load_n(&ep->msg_count, __ATOMIC_ACQUIRE) > 0)
            active |= (1ull << A20_EVENT_READABLE) |
                      (1ull << A20_EVENT_MESSAGE_READY);
        if (ep->peer_closed)
            active |= 1ull << A20_EVENT_CLOSED;
        else if (ep->msg_count < ep->msg_cap)
            active |= 1ull << A20_EVENT_WRITABLE;
        break;
    }
    default:
        break; /* push/readiness paths cover other types */
    }
    return active;
}


static uint64_t evq_ns_to_deadline(uint64_t timeout_ns)
{
    if (timeout_ns == A20_TIMEOUT_INFINITE) return 0; /* no deadline */
    uint64_t sec  = timeout_ns / 1000000000ULL;
    uint64_t nsec = timeout_ns % 1000000000ULL;
    uint64_t ticks;
    if (sec > UINT64_MAX / TICKS_PER_SEC) {
        ticks = UINT64_MAX / 2;
    } else {
        ticks = sec * TICKS_PER_SEC + nsec * TICKS_PER_SEC / 1000000000ULL;
    }
    uint64_t now = timer_get_ticks();
    if (ticks > UINT64_MAX - now) return UINT64_MAX / 2;
    uint64_t deadline = now + ticks;
    return deadline ? deadline : 1; /* 0 is reserved for "no deadline" */
}

typedef struct evq_readiness_watch {
    a20_handle_t handle;
    uint64_t event_mask;
    uint64_t user_data;
} evq_readiness_watch_t;

static short evq_mask_to_poll(uint64_t mask)
{
    short events = 0;
    if (mask & (A20_EVENT_MASK(A20_EVENT_READABLE) |
                A20_EVENT_MASK(A20_EVENT_ACCEPT_READY) |
                A20_EVENT_MASK(A20_EVENT_MESSAGE_READY)))
        events |= POLLIN;
    if (mask & A20_EVENT_MASK(A20_EVENT_WRITABLE))
        events |= POLLOUT;
    if (!events)
        events = POLLIN | POLLOUT;
    return events;
}

static uint64_t evq_poll_to_mask(short events)
{
    uint64_t mask = 0;
    if (events & (POLLIN | POLLPRI))
        mask |= A20_EVENT_MASK(A20_EVENT_READABLE) |
                A20_EVENT_MASK(A20_EVENT_ACCEPT_READY) |
                A20_EVENT_MASK(A20_EVENT_MESSAGE_READY);
    if (events & POLLOUT)
        mask |= A20_EVENT_MASK(A20_EVENT_WRITABLE);
    if (events & POLLERR)
        mask |= A20_EVENT_MASK(A20_EVENT_ERROR);
    if (events & (POLLHUP | POLLNVAL))
        mask |= A20_EVENT_MASK(A20_EVENT_CLOSED);
    return mask;
}

typedef struct evq_wait_probe {
    a20_eventq_t *eq;
    uint64_t generation;
} evq_wait_probe_t;

static bool evq_wait_changed(void *arg)
{
    evq_wait_probe_t *probe = arg;
    a20_eventq_t *eq = probe->eq;
    uint64_t flags = spin_lock_irqsave(&eq->lock);
    bool ready = eq->ring_count != 0;
    spin_unlock_irqrestore(&eq->lock, flags);
    return ready || wait_queue_generation(&eq->waiters) != probe->generation;
}

static uint32_t evq_first_event(uint64_t events)
{
    for (uint32_t event = 0; event < 64; event++)
        if (events & (1ULL << event))
            return event;
    return 0;
}

/* Watch entries are weak: they do not keep a vfile alive.  A wait snapshots
 * the currently live ones under a try-reference so object destruction can
 * never free a vfile between the snapshot and readiness_wait_once().  A
 * failed try-reference means the final release already started; the destroy
 * hook will remove the watch, so skipping it for this round is correct. */
static void evq_release_interests(readiness_interest_t *interests, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (interests[i].vfile) {
            vfs_put_file((vfile_t *)interests[i].vfile);
            interests[i].vfile = NULL;
        }
    }
}

/*
 * a20_eventq_wait — dequeue up to max_events events, blocking while the
 * ring is empty (docs/zh/native-abi/05-ipc.md §3.4).
 * timeout_ns == 0 polls; A20_TIMEOUT_INFINITE waits without a deadline;
 * any other value is a relative timeout in nanoseconds.
 * The queue is referenced for the duration of the call so a concurrent
 * handle_close cannot free it under a blocked waiter.
 */
int64_t a20_eventq_wait(a20_eventq_t *eq, a20_pending_event_t *out,
                        uint32_t max_events, uint64_t timeout_ns)
{
    if (!eq || !out || max_events == 0) return -A20_ERR_INVALID_ARGUMENT;

    refcount_inc(&eq->refcount);
    uint64_t deadline = evq_ns_to_deadline(timeout_ns);
    int64_t result;

    for (;;) {
        uint64_t flags = spin_lock_irqsave(&eq->lock);
        if (eq->ring_count > 0) {
            uint32_t n = 0;
            while (eq->ring_count > 0 && n < max_events) {
                out[n++] = eq->ring[eq->ring_head];
                eq->ring_head = (eq->ring_head + 1) % eq->ring_cap;
                eq->ring_count--;
            }
            spin_unlock_irqrestore(&eq->lock, flags);
            result = (int64_t)n;
            break;
        }
        /* Level-mode watches answer from current object state before we
         * invest in the park path: no transition required.  Lifetime is
         * safe under eq->lock because a20_eventq_on_object_destroy purges
         * watches before the target object is freed. */
        uint32_t watch_cap = eq->file_watch_count;
        a20_pending_event_t lvl;
        bool have_lvl = false;
        for (a20_watch_entry_t *watch = eq->level_watch_count ? eq->watches : NULL;
             watch; watch = watch->next) {
            if (!(watch->flags & A20_WATCH_F_LEVEL) ||
                a20_object_is_vfile_backed(watch->target_type))
                continue;
            uint64_t bits = a20_eventq_level_bits(watch->target_object,
                                                  watch->target_type) &
                            watch->event_mask;
            if (!bits)
                continue;
            lvl = (a20_pending_event_t){
                .source = watch->target_handle,
                .type = evq_first_event(bits),
                .events = bits,
                .user_data = watch->user_data,
            };
            have_lvl = true;
            break;
        }
        /* Channel, timer, and task watches receive events directly in the
         * ring. Keep a generation sampled under the queue lock so a watch
         * added after this scan is included on the next iteration. */
        evq_wait_probe_t probe = {
            .eq = eq,
            .generation = have_lvl ? 0 : wait_queue_generation(&eq->waiters),
        };
        spin_unlock_irqrestore(&eq->lock, flags);
        if (have_lvl) {
            out[0] = lvl;
            result = 1;
            break;
        }

        size_t count = 0;
        readiness_interest_t *interests = NULL;
        evq_readiness_watch_t *watches = NULL;
        if (watch_cap) {
            interests = kcalloc(watch_cap, sizeof(*interests));
            watches = kcalloc(watch_cap, sizeof(*watches));
            if (!interests || !watches) {
                kfree(interests);
                kfree(watches);
                result = -A20_ERR_NO_MEMORY;
                break;
            }

            flags = spin_lock_irqsave(&eq->lock);
            bool retry = eq->ring_count || eq->file_watch_count > watch_cap;
            if (!retry) {
                for (a20_watch_entry_t *watch = eq->watches;
                     watch && count < eq->file_watch_count; watch = watch->next) {
                    uint64_t mask = watch->event_mask & evq_readiness_mask();
                    if (!mask || !a20_object_is_vfile_backed(watch->target_type))
                        continue;
                    vfile_t *target = (vfile_t *)watch->target_object;
                    if (!vfs_try_get_file_ref(target))
                        continue;
                    interests[count] = (readiness_interest_t){
                        .fd = -1,
                        .vfile = target,
                        .events = evq_mask_to_poll(mask),
                        .flags = READINESS_F_GLOBAL_FD,
                    };
                    watches[count] = (evq_readiness_watch_t){
                        .handle = watch->target_handle,
                        .event_mask = watch->event_mask,
                        .user_data = watch->user_data,
                    };
                    count++;
                }
            }
            spin_unlock_irqrestore(&eq->lock, flags);
            if (retry) {
                kfree(interests);
                kfree(watches);
                continue;
            }
        }

        readiness_extra_t queue_event = {
            .source = { &eq->waiters, 0, 0 },
            .ready = evq_wait_changed,
            .arg = &probe,
        };
        int wait_result = readiness_wait_once(
            interests, count, &queue_event, 1, max_events,
            deadline, timeout_ns != A20_TIMEOUT_INFINITE);
        if (wait_result > 0) {
            uint32_t n = 0;
            for (size_t i = 0; i < count && n < max_events; i++) {
                uint64_t active = evq_poll_to_mask(interests[i].revents) &
                                  watches[i].event_mask;
                if (!active)
                    continue;
                memset(&out[n], 0, sizeof(out[n]));
                out[n].source = watches[i].handle;
                out[n].type = evq_first_event(active);
                out[n].events = active;
                out[n].user_data = watches[i].user_data;
                n++;
            }
            evq_release_interests(interests, count);
            kfree(interests);
            kfree(watches);
            if (n) {
                result = n;
                break;
            }
            continue;
        }
        evq_release_interests(interests, count);
        kfree(interests);
        kfree(watches);
        if (wait_result == READINESS_RETRY)
            continue;
        if (wait_result == -EINTR) {
            result = -A20_ERR_INTERRUPTED;
            break;
        }
        if (wait_result < 0) {
            result = wait_result == -ENOMEM ?
                     -A20_ERR_NO_MEMORY : -A20_ERR_WOULD_BLOCK;
            break;
        }
        result = timeout_ns == 0 ?
                 -A20_ERR_WOULD_BLOCK : -A20_ERR_TIMED_OUT;
        break;
    }

    a20_eventq_release(eq);
    return result;
}

int64_t a20_eventq_cancel(a20_eventq_t *eq, a20_handle_t target_h)
{
    return a20_eventq_cancel_rust(eq, target_h);
}

void a20_eventq_release(a20_eventq_t *eq)
{
    if (!eq) return;
    if (!refcount_dec_and_test(&eq->refcount)) return;
    a20_objstat_add(&g_a20_objstats.eventqs, -1);

    /* Remove watches that use this queue as their target before tearing down
     * the queue-owned watch list. */
    a20_eventq_on_object_destroy(eq, A20_OBJ_EVENT_QUEUE);

    /* Steal the queue-owned watch list under eq->lock, then detach each
     * reverse-index node from its bucket. Release owns entries in this
     * detached snapshot even when object-destroy already removed a reverse
     * node; object-destroy leaves an entry absent from eq->watches for this
     * loop to free. After the last node is detached no notify path can reach
     * this queue, so freeing ring and queue below is safe. */
    evq_hash_init();
    uint64_t eq_flags = spin_lock_irqsave(&eq->lock);
    a20_watch_entry_t *w = eq->watches;
    eq->watches = NULL;
    eq->file_watch_count = 0;
    eq->level_watch_count = 0;
    spin_unlock_irqrestore(&eq->lock, eq_flags);
    while (w) {
        a20_watch_entry_t *next = w->next;
        uint32_t idx = evq_hash_ptr(w->target_object);
        uint64_t hash_flags = spin_lock_irqsave(&g_evq_hash_locks[idx]);
        (void)evq_hash_remove_locked(w->target_object, w);
        spin_unlock_irqrestore(&g_evq_hash_locks[idx], hash_flags);
        /* Once the queue list is detached above, release owns every entry in
         * that snapshot. Object-destroy may already have removed its reverse
         * node, but it leaves an entry absent from eq->watches for this owner
         * to free; always release the detached entry exactly once here. */
        kfree(w);
        w = next;
    }
    wait_queue_wake_all(&eq->waiters, 0, PROC_WAKE_EVENT);
    kfree(eq->ring);
    kfree(eq);
}

void a20_event_notify(void *target_object, uint16_t target_type,
                      uint32_t event_type, uint64_t data0, uint64_t data1)
{
    if (__atomic_load_n(&g_evq_watch_count, __ATOMIC_ACQUIRE) == 0)
        return;
    evq_hash_init();
    uint32_t idx = evq_hash_ptr(target_object);
    uint64_t hash_flags = spin_lock_irqsave(&g_evq_hash_locks[idx]);
    if (!g_evq_hash[idx]) {
        spin_unlock_irqrestore(&g_evq_hash_locks[idx], hash_flags);
        return;
    }
    /* Keep the existing bucket lock across the Rust delivery walk. Empty
     * buckets stay on this simple C path without an FFI round trip. */
    a20_event_notify_rust_locked(target_object, target_type, event_type,
                                 data0, data1, hash_flags);
}

/*
 * Filesystem watch event (docs/zh/native-abi/09-native-abi-deepening.md §6).
 * Fires A20_EVENT_FS_* on every event queue watching @vn (a directory vnode)
 * and carries the changed entry name in the event's fs_name field.  @name
 * may be NULL (e.g. self-delete); the name is truncated to 31 bytes.
 */
void a20_fs_notify(void *vn, uint32_t event_type, const char *name,
                   uint64_t data0, uint64_t data1)
{
    if (__atomic_load_n(&g_evq_watch_count, __ATOMIC_ACQUIRE) == 0)
        return;
    evq_hash_init();
    uint32_t idx = evq_hash_ptr(vn);
    uint64_t hash_flags = spin_lock_irqsave(&g_evq_hash_locks[idx]);
    if (!g_evq_hash[idx]) {
        spin_unlock_irqrestore(&g_evq_hash_locks[idx], hash_flags);
        return;
    }
    a20_fs_notify_rust_locked(vn, event_type, name, data0, data1,
                              hash_flags);
}

void a20_eventq_on_object_destroy(void *object, uint16_t object_type)
{
    if (__atomic_load_n(&g_evq_watch_count, __ATOMIC_ACQUIRE) == 0)
        return;
    a20_eventq_destroy_object_rust(object, object_type);
}

void a20_eventq_on_vfile_destroy(struct vfile *vf)
{
    if (__atomic_load_n(&g_evq_watch_count, __ATOMIC_ACQUIRE) == 0)
        return;
    /* File descriptions use several native handle classes. They share the
     * same object pointer, and therefore the same reverse-watch bucket. */
    uint32_t types = (1u << A20_OBJ_FILE) | (1u << A20_OBJ_DIRECTORY) |
                     (1u << A20_OBJ_PIPE_ENDPOINT) | (1u << A20_OBJ_DEVICE) |
                     (1u << A20_OBJ_SOCKET);
    a20_eventq_destroy_types_rust(vf, types);
}
