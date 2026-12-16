#include "fs/eventpoll.h"
#include "core/consts.h"
#include "core/errno.h"
#include "core/fcntl.h"
#include "core/string.h"
#include "sys/usercopy.h"
#include "proc/proc_internal.h"
#include "fs/vfs/file.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/fdtable.h"
#include "fs/readiness.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "proc/signal.h"


#define EPOLL_MAX_NESTING 4
#define EPOLL_WORD_BITS (sizeof(unsigned long) * 8)
#define EPOLL_WORDS(capacity) (((capacity) + EPOLL_WORD_BITS - 1) / EPOLL_WORD_BITS)
#if KERNEL_STACK_SIZE >= 8192
#define EPOLL_INLINE_INTERESTS 4
#else
#define EPOLL_INLINE_INTERESTS 0
#endif

_Static_assert(EPOLL_ABS_MAX_FDS <= READINESS_MAX_GLOBAL_ITEMS,
               "EPOLL_ABS_MAX_FDS exceeds READINESS_MAX_GLOBAL_ITEMS");

/* Serialize graph validation with every ctl edge mutation. */
static spinlock_t g_epoll_graph_lock = SPINLOCK_INIT;

typedef struct epoll epoll_t;
static epoll_t *g_epoll_registry;
static size_t g_epoll_watch_count;
static void epoll_registry_remove_locked(epoll_t *ep);

typedef struct epoll_item {
    int fd;
    int registered;
    uint64_t identity;
    struct eventpoll_event ev;
    readiness_state_t state;
} epoll_item_t;

typedef struct epoll_watch {
    size_t count;
    bool armed;
    wait_queue_watch_t links[];
} epoll_watch_t;

struct epoll {
    spinlock_t lock;
    int count;
    wait_queue_t control_waiters;
    wait_queue_t notified_waiters;
    unsigned notified_sleepers;
    uint64_t change_seq;
    uint64_t delivery_seq;
    epoll_item_t *items;
    vfile_t **targets;
    epoll_watch_t **watches;
    unsigned long *pending;
    unsigned long *unobserved;
    uint32_t capacity;
    uint32_t quota;
    unsigned next_ready;
    int notified_count;
    bool probing;
    epoll_t *registry_next;
    bool in_registry;
};

typedef struct {
    int index;
    int fd;
    uint64_t identity;
    struct eventpoll_event ev;
    readiness_state_t state;
    vfile_t *target;
    int pruned;
} epoll_wait_item_t;

#ifdef CONFIG_EVENTPOLL_STATE_RUST
int a20_eventpoll_find_free_rust(void *items, size_t max_items);
int a20_eventpoll_add_rust(void *items, int *count, size_t max_items, int fd,
                           uint64_t identity, uint32_t events, uint64_t data);
int a20_eventpoll_mod_rust(void *items, size_t max_items, int fd,
                           uint64_t identity, uint32_t events, uint64_t data);
int a20_eventpoll_del_rust(void *items, int *count, size_t max_items, int fd,
                           uint64_t identity);
int a20_eventpoll_del_index_rust(void *items, int *count, size_t max_items,
                                 size_t index, int fd, uint64_t identity);
bool a20_eventpoll_commit_rust(void *items, int *count, size_t max_items,
                               size_t index, int fd, uint64_t identity,
                               const void *state, bool invalid);
short a20_eventpoll_filter_ready_rust(short raw, uint64_t generation,
                                      void *state);

static short epoll_filter_ready_rust(short raw, uint64_t generation,
                                     void *state)
{
    return a20_eventpoll_filter_ready_rust(raw, generation, state);
}
#endif

static short epoll_events_to_poll(uint32_t events);
static uint32_t poll_events_to_epoll(short pe, uint32_t orig_events);

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
static int epoll_test_grow_fail;
void eventpoll_test_set_grow_fail(int enabled)
{
    __atomic_store_n(&epoll_test_grow_fail, enabled ? 1 : 0,
                     __ATOMIC_RELEASE);
}
#endif

#ifdef CONFIG_DUAL_ABI_BENCH_100K
static uint64_t epoll_bench_resize_bytes;
static uint32_t epoll_bench_resize_count;
void eventpoll_bench_reset_resize(void)
{
    epoll_bench_resize_bytes = 0;
    epoll_bench_resize_count = 0;
}
void eventpoll_bench_query_resize(uint64_t *copy_bytes, uint32_t *resizes)
{
    if (copy_bytes) *copy_bytes = epoll_bench_resize_bytes;
    if (resizes) *resizes = epoll_bench_resize_count;
}
#endif

typedef struct epoll_grow_buf {
    epoll_item_t   *items;
    vfile_t       **targets;
    epoll_watch_t **watches;
    size_t          cap;
} epoll_grow_buf_t;

static void epoll_grow_buf_free(epoll_grow_buf_t *buf)
{
    if (!buf)
        return;
    kfree(buf->items);
    kfree(buf->targets);
    kfree(buf->watches);
    buf->items = NULL;
    buf->targets = NULL;
    buf->watches = NULL;
    buf->cap = 0;
}

static size_t epoll_next_capacity(size_t current, size_t quota, size_t needed)
{
    if (needed > quota)
        return 0;
    size_t cap = current ? current : EPOLL_INITIAL_OBS_CAP;
    if (cap > quota)
        cap = quota;
    while (cap < needed) {
        size_t next = cap > quota / 2 ? quota : cap * 2;
        if (next <= cap)
            return 0;
        cap = next;
    }
    return cap;
}

/* Allocate grown registration arrays outside ep->lock / g_epoll_graph_lock
 * with normal sleepable kmalloc() so growth never does atomic allocation
 * under a spinlock. Registration entries remain contiguous for the Rust
 * epoll state machine; wait/readiness staging is chunked separately. */
static int epoll_grow_buf_alloc(epoll_grow_buf_t *buf, size_t cap)
{
    if (!buf || !cap)
        return -EINVAL;
#ifdef CONFIG_DUAL_ABI_WAIT_TEST
    if (__atomic_load_n(&epoll_test_grow_fail, __ATOMIC_ACQUIRE))
        return -ENOMEM;
#endif
    epoll_item_t *items = kmalloc(cap * sizeof(*items));
    vfile_t **targets = kmalloc(cap * sizeof(*targets));
    epoll_watch_t **watches = kmalloc(cap * sizeof(*watches));
    if (!items || !targets || !watches) {
        kfree(items);
        kfree(targets);
        kfree(watches);
        return -ENOMEM;
    }
    memset(items, 0, cap * sizeof(*items));
    memset(targets, 0, cap * sizeof(*targets));
    memset(watches, 0, cap * sizeof(*watches));
    buf->items = items;
    buf->targets = targets;
    buf->watches = watches;
    buf->cap = cap;
    return 0;
}

/* Swap a pre-allocated registration table into @ep under ep->lock.
 * Returns the displaced old arrays in @old_out so the caller frees them
 * after dropping spinlocks. */
static void epoll_install_grow_buf_locked(epoll_t *ep, epoll_grow_buf_t *buf,
                                          epoll_grow_buf_t *old_out)
{
    if (ep->capacity) {
#ifdef CONFIG_DUAL_ABI_BENCH_100K
        epoll_bench_resize_bytes +=
            ep->capacity * (sizeof(epoll_item_t) + sizeof(vfile_t *) +
                            sizeof(epoll_watch_t *));
        epoll_bench_resize_count++;
#endif
        memcpy(buf->items, ep->items, ep->capacity * sizeof(*buf->items));
        memcpy(buf->targets, ep->targets, ep->capacity * sizeof(*buf->targets));
        memcpy(buf->watches, ep->watches, ep->capacity * sizeof(*buf->watches));
    }
    old_out->items = ep->items;
    old_out->targets = ep->targets;
    old_out->watches = ep->watches;
    old_out->cap = ep->capacity;

    ep->items = buf->items;
    ep->targets = buf->targets;
    ep->watches = buf->watches;
    ep->capacity = (uint32_t)buf->cap;

    buf->items = NULL;
    buf->targets = NULL;
    buf->watches = NULL;
    buf->cap = 0;
}

static epoll_watch_t *epoll_watch_prepare(vfile_t *target, uint32_t events)
{
    if (!target->ops || !target->ops->poll_notify_sources)
        return NULL;

    readiness_source_t sources[READINESS_MAX_FILE_SOURCES];
    size_t count = target->ops->poll_notify_sources(
        target, epoll_events_to_poll(events), sources, READINESS_MAX_FILE_SOURCES);
    if (!count || count > READINESS_MAX_FILE_SOURCES)
        return NULL;
    for (size_t i = 0; i < count; i++)
        if (!sources[i].queue || sources[i].key || sources[i].deadline)
            return NULL;

    epoll_watch_t *watch = kmalloc(sizeof(*watch) + count * sizeof(*watch->links));
    if (watch) {
        watch->count = count;
        watch->armed = false;
        for (size_t i = 0; i < count; i++)
            watch->links[i].queue = sources[i].queue;
    }
    return watch;
}

/* ep->lock serializes slot changes. Detachment also synchronizes with
 * notifiers before freeing the watch or dropping the target reference. */
static void epoll_watch_disarm(epoll_t *ep, unsigned index)
{
    epoll_watch_t *watch = ep->watches[index];
    if (!watch || !watch->armed)
        return;
    for (size_t i = 0; i < watch->count; i++)
        wait_queue_watch_detach(&watch->links[i]);
    unsigned long mask = 1UL << (index % EPOLL_WORD_BITS);
    __atomic_fetch_and(&ep->pending[index / EPOLL_WORD_BITS], ~mask,
                       __ATOMIC_RELAXED);
    watch->armed = false;
}

static void epoll_watch_remove(epoll_t *ep, unsigned index)
{
    ep->unobserved[index / EPOLL_WORD_BITS] &= ~(1UL << (index % EPOLL_WORD_BITS));
    epoll_watch_t *watch = ep->watches[index];
    if (!watch)
        return;
    epoll_watch_disarm(ep, index);
    ep->watches[index] = NULL;
    ep->notified_count--;
    kfree(watch);
}

static void epoll_watch_install(epoll_t *ep, unsigned index, epoll_watch_t *watch)
{
    unsigned word = index / EPOLL_WORD_BITS;
    unsigned long mask = 1UL << (index % EPOLL_WORD_BITS);
    if (!watch) {
        ep->unobserved[word] |= mask;
        return;
    }
    unsigned long *pending = &ep->pending[word];
    for (size_t i = 0; i < watch->count; i++) {
        wait_queue_watch_t *link = &watch->links[i];
        wait_queue_watch_attach(link->queue, link, pending, mask,
                                 &ep->notified_waiters);
    }
    watch->armed = true;
    ep->watches[index] = watch;
    ep->notified_count++;
    __atomic_fetch_or(pending, mask, __ATOMIC_RELAXED);
}

/* Serialize delivery state from both probing paths under ep->lock.
 * A legacy snapshot may outlive a change to the interest set that made
 * this epoll instance eligible for notification-based probes. */
static void epoll_commit_delivery(epoll_t *ep, unsigned index,
                                  const readiness_state_t *next)
{
    epoll_item_t *item = &ep->items[index];
    if (!next->mode || (item->state.active == next->active &&
                        item->state.generation == next->generation &&
                        item->state.enabled == next->enabled))
        return;
#ifdef CONFIG_EVENTPOLL_STATE_RUST
    (void)a20_eventpoll_commit_rust(ep->items, &ep->count, ep->capacity,
                                   index, item->fd,
                                   item->identity, next, false);
#else
    item->state = *next;
#endif
    ep->delivery_seq++;
    if (!next->enabled)
        epoll_watch_disarm(ep, index);
}

/* Probe the union of notification candidates and ordinary watches in
 * registration order starting from the same rotating cursor. */
static int epoll_probe_candidates(epoll_t *ep, struct eventpoll_event *out,
                                  int max, bool *all_notified)
{
    uint64_t flags = spin_lock_irqsave(&ep->lock);
    if (ep->probing || (ep->count && !ep->notified_count)) {
        spin_unlock_irqrestore(&ep->lock, flags);
        return -EOPNOTSUPP;
    }
    *all_notified = ep->notified_count == ep->count;
    ep->probing = true;
    uint64_t sequence = ep->change_seq;
    uint64_t delivery = ep->delivery_seq;
    unsigned words = EPOLL_WORDS(ep->capacity);
    if (!words) {
        ep->probing = false;
        spin_unlock_irqrestore(&ep->lock, flags);
        return 0;
    }
    unsigned first = (ep->next_ready / EPOLL_WORD_BITS) % words;
    unsigned long start_mask = ~0UL << (ep->next_ready % EPOLL_WORD_BITS);
    int ready = 0;

    for (unsigned pass = 0; pass <= words && ready < max; pass++) {
        unsigned word = (first + pass) % words;
        unsigned long *pending = &ep->pending[word];
        unsigned long bits = __atomic_load_n(pending, __ATOMIC_ACQUIRE) |
                             ep->unobserved[word];
        if (pass == 0)
            bits &= start_mask;
        else if (pass == words)
            bits &= ~start_mask;

        while (bits && ready < max) {
            unsigned bit = __builtin_ctzl(bits);
            unsigned long mask = 1UL << bit;
            unsigned index = word * EPOLL_WORD_BITS + bit;
            bits &= ~mask;
            if (ep->watches[index])
                __atomic_fetch_and(pending, ~mask, __ATOMIC_ACQ_REL);
            readiness_state_t state = ep->items[index].state;
            if (!state.enabled)
                continue;
            vfile_t *target = ep->targets[index];
            struct eventpoll_event interest = ep->items[index].ev;
            vfile_get(target);
            spin_unlock_irqrestore(&ep->lock, flags);

            short requested = epoll_events_to_poll(interest.events);
            short raw = 0;
            int sampled = 0;
            if (fdtable_file_has_open_slot(target)) {
                if (state.mode) {
                    uint64_t generation;
                    sampled = readiness_sample_pinned(
                        target, requested, (state.mode & READINESS_MODE_EDGE) != 0,
                        &raw, &generation);
                    if (!sampled && (raw & POLLNVAL))
                        sampled = READINESS_RETRY;
                    if (!sampled) {
#ifdef CONFIG_EVENTPOLL_STATE_RUST
                        raw = epoll_filter_ready_rust(raw, generation, &state);
#else
                        raw = readiness_state_filter(raw, generation, &state);
#endif
                    }
                } else {
                    int result = vfs_poll_file(target, requested);
                    raw = result > 0 ? (short)result : 0;
                    raw &= requested | POLLERR | POLLHUP;
                }
            }
            uint32_t events = poll_events_to_epoll(raw, interest.events);
            vfs_put_file(target);

            flags = spin_lock_irqsave(&ep->lock);
            if (ep->change_seq != sequence || ep->delivery_seq != delivery ||
                sampled) {
                epoll_watch_t *watch = ep->watches[index];
                if (watch && watch->armed)
                    __atomic_fetch_or(pending, mask, __ATOMIC_RELAXED);
                if (!ready)
                    ready = -EOPNOTSUPP;
                goto done;
            }
            epoll_commit_delivery(ep, index, &state);
            delivery = ep->delivery_seq;
            if (events) {
                if (!state.mode && ep->watches[index])
                    __atomic_fetch_or(pending, mask, __ATOMIC_RELAXED);
                out[ready++] = (struct eventpoll_event){.events = events, .data = interest.data};
                ep->next_ready = ep->capacity ? (index + 1) % ep->capacity : 0;
            }
        }
    }
done:
    ep->probing = false;
    spin_unlock_irqrestore(&ep->lock, flags);
    return ready;
}

static bool epoll_has_pending(const epoll_t *ep)
{
    for (unsigned i = 0; i < EPOLL_WORDS(ep->capacity); i++)
        if (__atomic_load_n(&ep->pending[i], __ATOMIC_ACQUIRE))
            return true;
    return false;
}

static bool epoll_notifications_ready(void *arg)
{
    epoll_t *ep = arg;
    uint64_t flags = spin_lock_irqsave(&ep->lock);
    bool ready = ep->probing || ep->notified_count != ep->count ||
                 epoll_has_pending(ep);
    spin_unlock_irqrestore(&ep->lock, flags);
    return ready;
}

static int epoll_park_notified(epoll_t *ep, uint64_t deadline, bool timed)
{
    readiness_extra_t notifications = {
        .source = { &ep->notified_waiters, 0, 0 },
        .ready = epoll_notifications_ready,
        .arg = ep,
    };
    /* Advertise the waiter before checking the condition. A concurrent ctl
     * will either be observed by the recheck or wake the linked waiter. */
    __atomic_add_fetch(&ep->notified_sleepers, 1, __ATOMIC_RELEASE);
    int result = readiness_wait_once(NULL, 0, &notifications, 1, 0, deadline, timed);
    __atomic_sub_fetch(&ep->notified_sleepers, 1, __ATOMIC_RELEASE);
    return result;
}

static int epoll_poll(vfile_t *vf, short events)
{
    epoll_t *ep = vf ? vf->priv : NULL;
    if (!ep) return POLLNVAL;
    if (!(events & POLLIN)) return 0;

    for (uint32_t i = 0; i < ep->capacity; i++) {
        uint64_t flags = spin_lock_irqsave(&ep->lock);
        if (!ep->items[i].registered || !ep->items[i].state.enabled) {
            spin_unlock_irqrestore(&ep->lock, flags);
            continue;
        }
        uint64_t identity = ep->items[i].identity;
        struct eventpoll_event ev = ep->items[i].ev;
        vfile_t *target = ep->targets[i];
        if (target)
            vfile_get(target);
        spin_unlock_irqrestore(&ep->lock, flags);

        if (!target)
            continue;
        if (!fdtable_file_has_open_slot(target)) {
            vfs_put_file(target);
            continue;
        }
        short requested = epoll_events_to_poll(ev.events);
        int ready = target->identity == identity ?
                    vfs_poll_file(target, requested) : 0;
        vfs_put_file(target);
        if (ready > 0 &&
            poll_events_to_epoll((short)ready, ev.events))
            return POLLIN;
    }
    return 0;
}

static int epoll_close(vfile_t *vf)
{
    epoll_t *ep = vf ? vf->priv : NULL;
    if (ep) {
        spin_lock(&g_epoll_graph_lock);
        epoll_registry_remove_locked(ep);
        __atomic_sub_fetch(&g_epoll_watch_count, (size_t)ep->count,
                           __ATOMIC_RELEASE);
        spin_unlock(&g_epoll_graph_lock);
        for (uint32_t i = 0; i < ep->capacity; i++) {
            epoll_watch_remove(ep, i);
            if (ep->targets[i])
                vfs_put_file(ep->targets[i]);
        }
        kfree(ep->items); kfree(ep->targets); kfree(ep->watches);
        kfree(ep->pending); kfree(ep->unobserved);
        kfree(ep);
    }
    return 0;
}

static size_t epoll_poll_sources(vfile_t *vf, short events,
                                 readiness_source_t *sources, size_t max)
{
    epoll_t *ep = vf ? vf->priv : NULL;
    if (!ep || !sources || max == 0 || !(events & POLLIN))
        return 0;

    size_t count = 0;
    for (uint32_t i = 0; i < ep->capacity; i++) {
        uint64_t flags = spin_lock_irqsave(&ep->lock);
        if (!ep->items[i].registered || !ep->items[i].state.enabled) {
            spin_unlock_irqrestore(&ep->lock, flags);
            continue;
        }
        uint64_t identity = ep->items[i].identity;
        struct eventpoll_event ev = ep->items[i].ev;
        vfile_t *target = ep->targets[i];
        if (target)
            vfile_get(target);
        spin_unlock_irqrestore(&ep->lock, flags);

        if (!target)
            continue;
        if (!fdtable_file_has_open_slot(target)) {
            vfs_put_file(target);
            continue;
        }
        bool pollable = target->identity == identity && target->ops &&
                        target->ops->poll_sources;
        size_t n = 0;
        if (pollable)
            n = target->ops->poll_sources(
                target, epoll_events_to_poll(ev.events),
                count < max ? sources + count : NULL,
                count < max ? max - count : 0);
        vfs_put_file(target);
        if (!pollable || count + n > max)
            return 0;
        count += n;
    }
    return count;
}

static vfile_ops_t g_epoll_ops = {
    .poll = epoll_poll,
    .poll_sources = epoll_poll_sources,
    .close = epoll_close,
};

int epoll_slot_contains_file(struct task_t *owner, struct vfile *epoll_vf,
                             uint64_t file_identity)
{
    if (!owner || !epoll_vf || epoll_vf->ops != &g_epoll_ops ||
        !epoll_vf->priv)
        return -EBADF;
    epoll_t *ep = epoll_vf->priv;
    for (uint32_t i = 0; i < ep->capacity; i++) {
        uint64_t flags = spin_lock_irqsave(&ep->lock);
        int registered = ep->items[i].registered;
        int match = registered && ep->items[i].identity == file_identity;
        spin_unlock_irqrestore(&ep->lock, flags);
        if (match)
            return 1;
    }
    return 0;
}

static int vfile_is_epoll(vfile_t *vf)
{
    return vf && vf->ops == &g_epoll_ops;
}

/*
 * Acquire both the epoll_t pointer AND a reference to the underlying
 * vfile so the caller can safely use ep for an extended period.
 * Caller must call epoll_put_ref() when done.
 */
static int epoll_get_ref(int epfd, epoll_t **out_ep, vfile_t **out_vf)
{
    vfile_t *vf = fdtable_get_current_file_ref(epfd);
    if (!vf)
        return -EBADF;
    if (!vfile_is_epoll(vf)) {
        vfs_put_file(vf);
        return -EINVAL;
    }
    *out_ep = vf->priv;
    *out_vf = vf;
    return 0;
}

static void epoll_put_ref(vfile_t *vf)
{
    if (vf)
        vfs_put_file(vf);
}

static int epoll_check_cycle(uint64_t root_identity, vfile_t *target_vf,
                             int depth)
{
    if (depth >= EPOLL_MAX_NESTING)
        return -EINVAL;
    if (!target_vf)
        return 0;
    if (target_vf->identity == root_identity)
        return -ELOOP;
    if (!vfile_is_epoll(target_vf) || !target_vf->priv)
        return 0;
    epoll_t *target_ep = target_vf->priv;

    for (uint32_t i = 0; i < target_ep->capacity; i++) {
        uint64_t flags = spin_lock_irqsave(&target_ep->lock);
        int registered = target_ep->items[i].registered;
        vfile_t *watched = registered ? target_ep->targets[i] : NULL;
        if (watched)
            vfile_get(watched);
        spin_unlock_irqrestore(&target_ep->lock, flags);
        if (!watched)
            continue;
        int r = epoll_check_cycle(root_identity, watched, depth + 1);
        vfs_put_file(watched);
        if (r < 0) {
            return r;
        }
    }
    return 0;
}

static int epoll_find(epoll_t *ep, int fd, uint64_t identity)
{
    int remaining = ep->count;
    for (uint32_t i = 0; remaining > 0 && i < ep->capacity; i++) {
        const epoll_item_t *item = &ep->items[i];
        if (!item->registered)
            continue;
        if (item->fd == fd && item->identity == identity)
            return i;
        remaining--;
    }
    return -1;
}

static int epoll_find_free(epoll_t *ep)
{
#ifdef CONFIG_EVENTPOLL_STATE_RUST
    return a20_eventpoll_find_free_rust(ep->items, ep->capacity);
#else
    for (uint32_t i = 0; i < ep->capacity; i++)
        if (!ep->items[i].registered)
            return i;
    return -1;
#endif
}

static short epoll_events_to_poll(uint32_t events)
{
    short pe = 0;
    if (events & EPOLLIN)    pe |= POLLIN;
    if (events & EPOLLOUT)   pe |= POLLOUT;
    if (events & EPOLLERR)   pe |= POLLERR;
    if (events & EPOLLHUP)   pe |= POLLHUP;
    if (events & EPOLLRDHUP) pe |= POLLRDHUP;
    if (!pe) pe = POLLIN | POLLOUT;
    return pe;
}

static uint32_t poll_events_to_epoll(short pe, uint32_t orig_events)
{
    uint32_t ev = 0;
    if (pe & POLLIN)  ev |= EPOLLIN;
    if (pe & POLLOUT) ev |= EPOLLOUT;
    if (pe & POLLERR) ev |= EPOLLERR;
    if (pe & POLLHUP) ev |= EPOLLHUP;
    if ((pe & POLLRDHUP) && (orig_events & EPOLLRDHUP))
        ev |= EPOLLRDHUP;
    return ev;
}

#ifndef CONFIG_EVENTPOLL_STATE_RUST
static uint32_t epoll_readiness_mode(uint32_t events)
{
    uint32_t mode = 0;
    if (events & EPOLLET)
        mode |= READINESS_MODE_EDGE;
    if (events & EPOLLONESHOT)
        mode |= READINESS_MODE_ONESHOT;
    return mode;
}
#endif

static void epoll_change_locked(epoll_t *ep)
{
    __atomic_add_fetch(&ep->change_seq, 1, __ATOMIC_RELEASE);
}

static void epoll_wake_changed(epoll_t *ep)
{
    wait_queue_wake_all(&ep->control_waiters, 0, PROC_WAKE_EVENT);
    if (__atomic_load_n(&ep->notified_sleepers, __ATOMIC_ACQUIRE))
        wait_queue_wake_all(&ep->notified_waiters, 0, PROC_WAKE_EVENT);
}

static void epoll_registry_add_locked(epoll_t *ep)
{
    ep->registry_next = g_epoll_registry;
    g_epoll_registry = ep;
    ep->in_registry = true;
}

static void epoll_registry_remove_locked(epoll_t *ep)
{
    if (!ep->in_registry)
        return;
    epoll_t **cursor = &g_epoll_registry;
    while (*cursor && *cursor != ep)
        cursor = &(*cursor)->registry_next;
    if (*cursor == ep)
        *cursor = ep->registry_next;
    ep->registry_next = NULL;
    ep->in_registry = false;
}

void eventpoll_file_final_slot_closed(vfile_t *vf)
{
    if (!vf)
        return;

    /* Detach one edge at a time to avoid a dynamically sized scratch array.
     * Release vfile references only after both locks have been dropped. */
    for (;;) {
        epoll_t *changed_ep = NULL;
        vfile_t *release = NULL;
        spin_lock(&g_epoll_graph_lock);
        /* A concurrent dup/install may have acquired a descriptor slot after
         * fdtable first observed zero slots. ADD revalidates under this lock,
         * so this check linearizes final-close pruning against registration. */
        if (fdtable_file_has_open_slot(vf)) {
            spin_unlock(&g_epoll_graph_lock);
            break;
        }
        for (epoll_t *ep = g_epoll_registry; ep && !release;
             ep = ep->registry_next) {
            uint64_t flags = spin_lock_irqsave(&ep->lock);
            int remaining = ep->count;
            for (uint32_t i = 0; remaining > 0 && i < ep->capacity; i++) {
                epoll_item_t *item = &ep->items[i];
                if (!item->registered)
                    continue;
                remaining--;
                if (item->identity != vf->identity || ep->targets[i] != vf)
                    continue;
#ifdef CONFIG_EVENTPOLL_STATE_RUST
                if (a20_eventpoll_del_index_rust(
                        ep->items, &ep->count, ep->capacity, (size_t)i,
                        item->fd, item->identity) < 0)
                    continue;
#else
                item->registered = 0;
                item->fd = -1;
                item->identity = 0;
                ep->count--;
#endif
                epoll_watch_remove(ep, i);
                release = ep->targets[i];
                ep->targets[i] = NULL;
                __atomic_sub_fetch(&g_epoll_watch_count, 1,
                                   __ATOMIC_RELEASE);
                epoll_change_locked(ep);
                changed_ep = ep;
                break;
            }
            spin_unlock_irqrestore(&ep->lock, flags);
        }
        if (changed_ep)
            epoll_wake_changed(changed_ep);
        spin_unlock(&g_epoll_graph_lock);
        if (!release)
            break;
        vfs_put_file(release);
    }
}

int eventpoll_file_has_watch(vfile_t *vf)
{
    if (!vf)
        return false;
    if (__atomic_load_n(&g_epoll_watch_count, __ATOMIC_ACQUIRE) == 0)
        return false;

    bool found = false;
    spin_lock(&g_epoll_graph_lock);
    for (epoll_t *ep = g_epoll_registry; ep && !found;
         ep = ep->registry_next) {
        uint64_t flags = spin_lock_irqsave(&ep->lock);
        int remaining = ep->count;
        for (uint32_t i = 0; remaining > 0 && i < ep->capacity; i++) {
            if (!ep->items[i].registered)
                continue;
            remaining--;
            if (ep->items[i].identity == vf->identity && ep->targets[i] == vf) {
                found = true;
                break;
            }
        }
        spin_unlock_irqrestore(&ep->lock, flags);
    }
    spin_unlock(&g_epoll_graph_lock);
    return found;
}

typedef struct {
    readiness_interest_t *inline_interests;
    epoll_wait_item_t *inline_snapshots;
    readiness_interest_t **interest_chunks;
    epoll_wait_item_t **snapshot_chunks;
    size_t chunk_count;
    size_t capacity;
} epoll_wait_scratch_t;

static inline epoll_wait_item_t *
epoll_snapshot_at(epoll_wait_item_t *const *chunks, size_t chunk_count,
                  size_t idx)
{
    if (chunk_count <= 1)
        return &chunks[0][idx];
    return &chunks[idx >> READINESS_INTEREST_CHUNK_SHIFT]
                  [idx & READINESS_INTEREST_CHUNK_MASK];
}

static void epoll_scratch_free(epoll_wait_scratch_t *s)
{
    if (s->interest_chunks && s->interest_chunks != &s->inline_interests) {
        for (size_t c = 0; c < s->chunk_count; c++)
            kfree(s->interest_chunks[c]);
        kfree(s->interest_chunks);
    }
    if (s->snapshot_chunks && s->snapshot_chunks != &s->inline_snapshots) {
        for (size_t c = 0; c < s->chunk_count; c++)
            kfree(s->snapshot_chunks[c]);
        kfree(s->snapshot_chunks);
    }
    s->interest_chunks = NULL;
    s->snapshot_chunks = NULL;
    s->chunk_count = 0;
    s->capacity = 0;
}

static int epoll_scratch_grow(epoll_wait_scratch_t *s, size_t need)
{
    if (need <= s->capacity)
        return 0;
    size_t want_chunks = (need + READINESS_INTEREST_CHUNK_SIZE - 1) >>
                         READINESS_INTEREST_CHUNK_SHIFT;
    if (!want_chunks)
        want_chunks = 1;
    readiness_interest_t **new_ic = kcalloc(want_chunks, sizeof(*new_ic));
    epoll_wait_item_t **new_sc = kcalloc(want_chunks, sizeof(*new_sc));
    if (!new_ic || !new_sc) {
        kfree(new_ic);
        kfree(new_sc);
        return -ENOMEM;
    }
    size_t keep = (s->chunk_count &&
                   s->interest_chunks != &s->inline_interests) ?
                  s->chunk_count : 0;
    for (size_t c = 0; c < keep; c++) {
        new_ic[c] = s->interest_chunks[c];
        new_sc[c] = s->snapshot_chunks[c];
    }
    for (size_t c = keep; c < want_chunks; c++) {
        new_ic[c] = kmalloc(READINESS_INTEREST_CHUNK_SIZE *
                            sizeof(readiness_interest_t));
        new_sc[c] = kmalloc(READINESS_INTEREST_CHUNK_SIZE *
                            sizeof(epoll_wait_item_t));
        if (!new_ic[c] || !new_sc[c]) {
            for (size_t k = keep; k <= c; k++) {
                kfree(new_ic[k]);
                kfree(new_sc[k]);
            }
            kfree(new_ic);
            kfree(new_sc);
            return -ENOMEM;
        }
    }
    if (keep > 0) {
        kfree(s->interest_chunks);
        kfree(s->snapshot_chunks);
    }
    s->interest_chunks = new_ic;
    s->snapshot_chunks = new_sc;
    s->chunk_count = want_chunks;
    s->capacity = want_chunks * READINESS_INTEREST_CHUNK_SIZE;
    return 0;
}

typedef struct {
    epoll_t *ep;
    uint64_t sequence;
    epoll_wait_item_t **snapshot_chunks;
    size_t snapshot_chunk_count;
    size_t count;
    bool check_notifications;
} epoll_change_probe_t;

static bool epoll_change_pending(void *arg)
{
    epoll_change_probe_t *probe = arg;
    if (__atomic_load_n(&probe->ep->change_seq, __ATOMIC_ACQUIRE) !=
        probe->sequence)
        return true;
    if (probe->check_notifications) {
        /* Couple the empty check to the lock that protects candidate
         * removal and reinsertion while another caller samples a file. */
        uint64_t flags = spin_lock_irqsave(&probe->ep->lock);
        bool pending = probe->ep->probing || epoll_has_pending(probe->ep);
        spin_unlock_irqrestore(&probe->ep->lock, flags);
        if (pending)
            return true;
    }
    for (size_t i = 0; i < probe->count; i++) {
        vfile_t *target = epoll_snapshot_at(
            probe->snapshot_chunks, probe->snapshot_chunk_count, i)->target;
        if (!target || !fdtable_file_has_open_slot(target))
            return true;
    }
    return false;
}

int eventpoll_create_quota(int flags, uint32_t quota)
{
    if (flags & ~O_CLOEXEC) return -EINVAL;
    if (quota > EPOLL_ABS_MAX_FDS) return -EINVAL;
    vfile_t *vf = vfile_alloc();
    if (!vf) return -ENOMEM;

    epoll_t *ep = (epoll_t *)kmalloc(sizeof(*ep));
    if (!ep) { vfile_free(vf); return -ENOMEM; }
    memset(ep, 0, sizeof(*ep));
    spin_init(&ep->lock);
    wait_queue_init(&ep->control_waiters);
    wait_queue_init(&ep->notified_waiters);
    ep->quota = quota;
    size_t words = EPOLL_WORDS(quota);
    if (words) {
        ep->pending = kmalloc(words * sizeof(*ep->pending));
        ep->unobserved = kmalloc(words * sizeof(*ep->unobserved));
        if (!ep->pending || !ep->unobserved) {
            kfree(ep->pending);
            kfree(ep->unobserved);
            kfree(ep);
            vfile_free(vf);
            return -ENOMEM;
        }
        memset(ep->pending, 0, words * sizeof(*ep->pending));
        memset(ep->unobserved, 0, words * sizeof(*ep->unobserved));
    }
    size_t initial = quota < EPOLL_INITIAL_OBS_CAP ? quota :
                     EPOLL_INITIAL_OBS_CAP;
    if (initial > 0) {
        epoll_grow_buf_t init_buf = {0};
        epoll_grow_buf_t old_buf = {0};
        if (epoll_grow_buf_alloc(&init_buf, initial) < 0) {
            kfree(ep->pending); kfree(ep->unobserved);
            kfree(ep);
            vfile_free(vf);
            return -ENOMEM;
        }
        epoll_install_grow_buf_locked(ep, &init_buf, &old_buf);
        epoll_grow_buf_free(&old_buf);
    }

    refcount_set(&vf->ref_count, 1);
    vf->priv = ep;
    vf->ops = &g_epoll_ops;
    spin_lock(&g_epoll_graph_lock);
    epoll_registry_add_locked(ep);
    spin_unlock(&g_epoll_graph_lock);

    int fd = fdtable_install_current_vfile(vf, flags);
    if (fd < 0) {
        spin_lock(&g_epoll_graph_lock);
        epoll_registry_remove_locked(ep);
        spin_unlock(&g_epoll_graph_lock);
        kfree(ep->items); kfree(ep->targets); kfree(ep->watches);
        kfree(ep->pending); kfree(ep->unobserved);
        kfree(ep);
        vfile_free(vf);
        return fd;
    }
    return fd;
}

int eventpoll_create(int flags)
{
    return eventpoll_create_quota(flags, EPOLL_DEFAULT_OBS_QUOTA);
}

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
int eventpoll_test_query(int epfd, uint32_t *capacity, uint32_t *quota)
{
    vfile_t *vf;
    epoll_t *ep;
    if (epoll_get_ref(epfd, &ep, &vf) < 0)
        return -EBADF;
    if (capacity) *capacity = ep->capacity;
    if (quota) *quota = ep->quota;
    epoll_put_ref(vf);
    return 0;
}
#endif

static int epoll_ctl_add(epoll_t *ep, vfile_t *ep_vf, int fd,
                         vfile_t *target_vf, uint32_t events, uint64_t data,
                         epoll_watch_t **watch_p)
{
    uint64_t target_identity = target_vf->identity;
    epoll_grow_buf_t grow = {0}, old_buf = {0};
    int rc = 0;

    for (;;) {
        spin_lock(&g_epoll_graph_lock);
        if (!fdtable_file_has_open_slot(target_vf)) {
            rc = -EBADF;
            break;
        }
        if (vfile_is_epoll(target_vf)) {
            rc = epoll_check_cycle(ep_vf->identity, target_vf, 0);
            if (rc < 0)
                break;
        }
        if ((target_vf->vnode && target_vf->vnode->type == VFS_FT_DIR) ||
            !vfs_file_is_pollable(target_vf)) {
            rc = -EPERM;
            break;
        }

        uint64_t flags = spin_lock_irqsave(&ep->lock);
        if (epoll_find(ep, fd, target_identity) >= 0) {
            spin_unlock_irqrestore(&ep->lock, flags);
            rc = -EEXIST;
            break;
        }
        size_t needed = (size_t)ep->count + 1;
        if (needed > ep->capacity) {
            if (needed > ep->quota) {
                spin_unlock_irqrestore(&ep->lock, flags);
                rc = -ENOSPC;
                break;
            }
            if (grow.cap < needed) {
                size_t want_cap = epoll_next_capacity(ep->capacity, ep->quota,
                                                      needed);
                spin_unlock_irqrestore(&ep->lock, flags);
                spin_unlock(&g_epoll_graph_lock);
                if (!want_cap) {
                    rc = -ENOSPC;
                    goto out_unlocked;
                }
                epoll_grow_buf_free(&grow);
                rc = epoll_grow_buf_alloc(&grow, want_cap);
                if (rc < 0)
                    goto out_unlocked;
                continue;
            }
            epoll_install_grow_buf_locked(ep, &grow, &old_buf);
        }
        int idx = epoll_find_free(ep);
        if (idx < 0) {
            spin_unlock_irqrestore(&ep->lock, flags);
            rc = -ENOSPC;
            break;
        }
#ifdef CONFIG_EVENTPOLL_STATE_RUST
        rc = a20_eventpoll_add_rust(ep->items, &ep->count, ep->capacity, fd,
                                    target_identity, events, data);
        if (rc < 0) {
            spin_unlock_irqrestore(&ep->lock, flags);
            break;
        }
#else
        ep->items[idx].fd = fd;
        ep->items[idx].identity = target_identity;
        ep->items[idx].ev = (struct eventpoll_event){ .events = events, .data = data };
        ep->items[idx].registered = 1;
        readiness_state_init(&ep->items[idx].state, epoll_readiness_mode(events));
        ep->count++;
#endif
        vfile_get(target_vf);
        ep->targets[idx] = target_vf;
        epoll_watch_install(ep, idx, *watch_p);
        *watch_p = NULL;
        __atomic_add_fetch(&g_epoll_watch_count, 1, __ATOMIC_RELEASE);
        epoll_change_locked(ep);
        spin_unlock_irqrestore(&ep->lock, flags);
        spin_unlock(&g_epoll_graph_lock);
        epoll_wake_changed(ep);
        goto out_unlocked;
    }

    spin_unlock(&g_epoll_graph_lock);
out_unlocked:
    epoll_grow_buf_free(&grow);
    epoll_grow_buf_free(&old_buf);
    return rc;
}

static int epoll_ctl_mod(epoll_t *ep, int fd, vfile_t *target_vf,
                         uint32_t events, uint64_t data,
                         epoll_watch_t **watch_p)
{
    uint64_t target_identity = target_vf->identity;
    spin_lock(&g_epoll_graph_lock);
    uint64_t flags = spin_lock_irqsave(&ep->lock);
    int idx = epoll_find(ep, fd, target_identity);
    int rc = idx < 0 ? -ENOENT : 0;
    if (rc == 0) {
#ifdef CONFIG_EVENTPOLL_STATE_RUST
        rc = a20_eventpoll_mod_rust(ep->items, ep->capacity, fd,
                                    target_identity, events, data);
#else
        ep->items[idx].ev = (struct eventpoll_event){ .events = events, .data = data };
        readiness_state_rearm(&ep->items[idx].state, epoll_readiness_mode(events));
#endif
    }
    if (rc == 0) {
        epoll_watch_remove(ep, idx);
        epoll_watch_install(ep, idx, *watch_p);
        *watch_p = NULL;
        epoll_change_locked(ep);
    }
    spin_unlock_irqrestore(&ep->lock, flags);
    spin_unlock(&g_epoll_graph_lock);
    if (rc == 0)
        epoll_wake_changed(ep);
    return rc;
}

static int epoll_ctl_del(epoll_t *ep, int fd, vfile_t *target_vf)
{
    uint64_t target_identity = target_vf->identity;
    vfile_t *old_target = NULL;
    spin_lock(&g_epoll_graph_lock);
    uint64_t flags = spin_lock_irqsave(&ep->lock);
    int idx = epoll_find(ep, fd, target_identity);
    int rc = idx < 0 ? -ENOENT : 0;
    if (rc == 0) {
        old_target = ep->targets[idx];
#ifdef CONFIG_EVENTPOLL_STATE_RUST
        rc = a20_eventpoll_del_index_rust(ep->items, &ep->count, ep->capacity,
                                          (size_t)idx, fd, target_identity);
        if (rc < 0)
            old_target = NULL;
#else
        ep->items[idx].registered = 0;
        ep->items[idx].fd = -1;
        ep->items[idx].identity = 0;
        ep->count--;
#endif
    }
    if (rc == 0) {
        epoll_watch_remove(ep, idx);
        ep->targets[idx] = NULL;
        __atomic_sub_fetch(&g_epoll_watch_count, 1, __ATOMIC_RELEASE);
        epoll_change_locked(ep);
    }
    spin_unlock_irqrestore(&ep->lock, flags);
    spin_unlock(&g_epoll_graph_lock);
    if (old_target)
        vfs_put_file(old_target);
    if (rc == 0)
        epoll_wake_changed(ep);
    return rc;
}

int eventpoll_ctl(int epfd, int op, int fd, uint32_t events, uint64_t data)
{
    vfile_t *ep_vf;
    epoll_t *ep;
    int err = epoll_get_ref(epfd, &ep, &ep_vf);
    if (err < 0)
        return err;
    if (epfd == fd) {
        epoll_put_ref(ep_vf);
        return -EINVAL;
    }
    vfile_t *target_vf = fdtable_get_current_file_ref(fd);
    if (!target_vf) {
        epoll_put_ref(ep_vf);
        return -EBADF;
    }
    epoll_watch_t *watch = (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD)
        ? epoll_watch_prepare(target_vf, events) : NULL;
    int rc;
    switch (op) {
    case EPOLL_CTL_ADD:
        rc = epoll_ctl_add(ep, ep_vf, fd, target_vf, events, data, &watch);
        break;
    case EPOLL_CTL_MOD:
        rc = epoll_ctl_mod(ep, fd, target_vf, events, data, &watch);
        break;
    case EPOLL_CTL_DEL:
        rc = epoll_ctl_del(ep, fd, target_vf);
        break;
    default:
        rc = -EINVAL;
        break;
    }
    kfree(watch);
    vfs_put_file(target_vf);
    epoll_put_ref(ep_vf);
    return rc;
}

static int epoll_wait_apply_sigmask(task_t *t, const void *sigmask,
                                    size_t sigsetsize,
                                    signal_state_t **saved_ss,
                                    uint64_t *saved_blocked)
{
    if (!sigmask)
        return 0;
    if (sigsetsize != ARCH_SIGSET_SIZE || !t || !t->signals)
        return -EINVAL;
    arch_sigset_t user_mask;
    if (copy_from_user(&user_mask, sigmask, sizeof(user_mask)) < 0)
        return -EFAULT;
    *saved_ss = (signal_state_t *)t->signals;
    return signal_task_set_temporary_mask(
        t, arch_user_sigset_to_kernel(&user_mask), saved_blocked);
}

static void epoll_wait_release_snapshots(epoll_wait_scratch_t *scratch,
                                         size_t count, bool drop_pruned)
{
    for (size_t j = 0; j < count; j++) {
        epoll_wait_item_t *snap = epoll_snapshot_at(
            scratch->snapshot_chunks, scratch->chunk_count, j);
        if (!snap->target)
            continue;
        vfs_put_file(snap->target);
        if (drop_pruned && snap->pruned)
            vfs_put_file(snap->target);
    }
}

static bool epoll_wait_snapshot_items(epoll_t *ep, epoll_wait_scratch_t *scratch,
                                      readiness_interest_vec_t *interest_vec,
                                      int notified, epoll_change_probe_t *probe,
                                      uint64_t *delivery_out,
                                      size_t *interest_count_out)
{
    size_t interest_count = 0;
    bool overflow = false;
    uint64_t lock_flags = spin_lock_irqsave(&ep->lock);
    *probe = (epoll_change_probe_t){
        .ep = ep,
        .sequence = ep->change_seq,
        .snapshot_chunks = scratch->snapshot_chunks,
        .snapshot_chunk_count = scratch->chunk_count,
        .count = 0,
        .check_notifications = notified == 0 && ep->notified_count && !ep->probing,
    };
    *delivery_out = ep->delivery_seq;
    size_t registered = (size_t)ep->count;
    if (probe->check_notifications)
        registered -= ep->notified_count;
    for (uint32_t i = 0; i < ep->capacity && interest_count < registered; i++) {
        if (!ep->items[i].registered ||
            (probe->check_notifications && ep->watches[i]))
            continue;
        if (interest_count >= scratch->capacity) {
            overflow = true;
            break;
        }
        size_t current = interest_count++;
        epoll_wait_item_t *snap = epoll_snapshot_at(
            scratch->snapshot_chunks, scratch->chunk_count, current);
        readiness_interest_t *intr = readiness_interest_at(interest_vec, current);
        *snap = (epoll_wait_item_t){
            .index = i,
            .fd = ep->items[i].fd,
            .identity = ep->items[i].identity,
            .ev = ep->items[i].ev,
            .state = ep->items[i].state,
            .target = ep->targets[i],
            .pruned = 0,
        };
        if (snap->target)
            vfile_get(snap->target);
        *intr = (readiness_interest_t){
            .fd = -1,
            .vfile = snap->target,
            .events = epoll_events_to_poll(ep->items[i].ev.events),
            .cookie = current,
            .flags = READINESS_F_GLOBAL_FD,
            .expected_identity = ep->items[i].identity,
            .state = &snap->state,
#ifdef CONFIG_EVENTPOLL_STATE_RUST
            .filter = epoll_filter_ready_rust,
            .filter_arg = &snap->state,
#endif
        };
    }
    spin_unlock_irqrestore(&ep->lock, lock_flags);
    *interest_count_out = interest_count;
    probe->count = interest_count;
    return overflow;
}

static bool epoll_wait_commit_round(epoll_t *ep, epoll_wait_scratch_t *scratch,
                                    readiness_interest_vec_t *interest_vec,
                                    size_t interest_count, int wait_result,
                                    const epoll_change_probe_t *probe,
                                    uint64_t delivery, bool *pruned_out)
{
    bool pruned = false;
    uint64_t lock_flags = spin_lock_irqsave(&ep->lock);
    if (ep->change_seq != probe->sequence || ep->delivery_seq != delivery) {
        spin_unlock_irqrestore(&ep->lock, lock_flags);
        epoll_wait_release_snapshots(scratch, interest_count, false);
        return false;
    }
    for (size_t j = 0; j < interest_count; j++) {
        epoll_wait_item_t *snapshot = epoll_snapshot_at(
            scratch->snapshot_chunks, scratch->chunk_count, j);
        readiness_interest_t *intr = readiness_interest_at(interest_vec, j);
        epoll_item_t *item = &ep->items[snapshot->index];
        if (!item->registered || item->fd != snapshot->fd ||
            item->identity != snapshot->identity)
            continue;
        if (wait_result >= 0 && !(intr->revents & POLLNVAL))
            epoll_commit_delivery(ep, snapshot->index, &snapshot->state);
        bool removed = false;
#ifdef CONFIG_EVENTPOLL_STATE_RUST
        removed = a20_eventpoll_commit_rust(
            ep->items, &ep->count, ep->capacity, (size_t)snapshot->index,
            snapshot->fd, snapshot->identity, NULL,
            (intr->revents & POLLNVAL) != 0);
#else
        if (intr->revents & POLLNVAL) {
            item->registered = 0;
            item->fd = -1;
            item->identity = 0;
            ep->count--;
            removed = true;
        }
#endif
        if (removed) {
            pruned = true;
            epoll_watch_remove(ep, snapshot->index);
            ep->targets[snapshot->index] = NULL;
            __atomic_sub_fetch(&g_epoll_watch_count, 1, __ATOMIC_RELEASE);
            snapshot->pruned = 1;
        }
    }
    if (pruned)
        epoll_change_locked(ep);
    spin_unlock_irqrestore(&ep->lock, lock_flags);
    epoll_wait_release_snapshots(scratch, interest_count, true);
    if (pruned)
        epoll_wake_changed(ep);
    *pruned_out = pruned;
    return true;
}

static int epoll_wait_collect_events(epoll_wait_scratch_t *scratch,
                                     readiness_interest_vec_t *interest_vec,
                                     size_t interest_count,
                                     struct eventpoll_event *out_events,
                                     int maxevents)
{
    int n = 0;
    for (size_t j = 0; j < interest_count && n < maxevents; j++) {
        readiness_interest_t *interest = readiness_interest_at(interest_vec, j);
        if (!interest->revents || (interest->revents & POLLNVAL))
            continue;
        epoll_wait_item_t *snapshot = epoll_snapshot_at(
            scratch->snapshot_chunks, scratch->chunk_count,
            (size_t)interest->cookie);
        uint32_t events = poll_events_to_epoll(interest->revents,
                                               snapshot->ev.events);
        if (!events)
            continue;
        out_events[n++] = (struct eventpoll_event){
            .events = events,
            .data = snapshot->ev.data,
        };
    }
    return n;
}

static int epoll_wait_poll_round(epoll_t *ep, epoll_wait_scratch_t *scratch,
                                 readiness_interest_vec_t *interest_vec,
                                 size_t interest_count,
                                 epoll_change_probe_t *probe, int maxevents,
                                 int timeout_ms, uint64_t deadline,
                                 int has_timeout)
{
    readiness_extra_t control[] = {
        { .source = { &ep->control_waiters, 0, 0 },
          .ready = epoll_change_pending, .arg = probe },
        { .source = { fdtable_global_close_readiness_queue(), 0, 0 } },
        { .source = { &ep->notified_waiters, 0, 0 } },
    };
    size_t control_count = probe->check_notifications ? 3 : 2;
    bool stale_target = false;
    for (size_t j = 0; j < interest_count; j++) {
        epoll_wait_item_t *snap = epoll_snapshot_at(
            scratch->snapshot_chunks, scratch->chunk_count, j);
        if (!snap->target || !fdtable_file_has_open_slot(snap->target)) {
            readiness_interest_at(interest_vec, j)->revents = POLLNVAL;
            stale_target = true;
        }
    }
    int wait_result = stale_target ? 1 : -EOPNOTSUPP;
    if (!stale_target && timeout_ms == 0)
        wait_result = readiness_try_pinned_vec(interest_vec, interest_count,
                                               control, control_count,
                                               (size_t)maxevents);
    if (wait_result == -EOPNOTSUPP)
        wait_result = readiness_wait_chunked(interest_vec, interest_count,
                                             control, control_count,
                                             (size_t)maxevents, deadline,
                                             has_timeout);
    return wait_result;
}

static size_t epoll_wait_scratch_need(epoll_t *ep, int notified, bool force_max)
{
    if (force_max)
        return ep->quota ? ep->quota : 1;
    uint64_t cap_flags = spin_lock_irqsave(&ep->lock);
    size_t need = (size_t)ep->count;
    if (notified == 0 && !ep->probing)
        need -= ep->notified_count;
    spin_unlock_irqrestore(&ep->lock, cap_flags);
    return need ? need : 1;
}

static bool epoll_wait_run_round(epoll_t *ep, epoll_wait_scratch_t *scratch,
                                 int notified, struct eventpoll_event *out_events,
                                 int maxevents, int timeout_ms,
                                 uint64_t deadline, int has_timeout,
                                 bool *force_max, int *total_ready)
{
    size_t need = epoll_wait_scratch_need(ep, notified, *force_max);
    if (epoll_scratch_grow(scratch, need) < 0) {
        *total_ready = -ENOMEM;
        return true;
    }
    readiness_interest_vec_t interest_vec = {
        .chunks = scratch->interest_chunks,
        .chunk_count = scratch->chunk_count,
        .chunk_size = scratch->chunk_count <= 1 ? scratch->capacity
                                                : READINESS_INTEREST_CHUNK_SIZE,
    };
    epoll_change_probe_t probe;
    uint64_t delivery = 0;
    size_t interest_count = 0;
    if (epoll_wait_snapshot_items(ep, scratch, &interest_vec, notified,
                                  &probe, &delivery, &interest_count)) {
        epoll_wait_release_snapshots(scratch, interest_count, false);
        *force_max = true;
        return false;
    }
    int wait_result = epoll_wait_poll_round(
        ep, scratch, &interest_vec, interest_count, &probe, maxevents,
        timeout_ms, deadline, has_timeout);
    bool pruned = false;
    if (!epoll_wait_commit_round(ep, scratch, &interest_vec, interest_count,
                                 wait_result, &probe, delivery, &pruned) ||
        wait_result == READINESS_RETRY)
        return false;
    if (wait_result <= 0) {
        *total_ready = wait_result;
        return true;
    }
    int n = epoll_wait_collect_events(scratch, &interest_vec, interest_count,
                                      out_events, maxevents);
    if (n > 0) {
        *total_ready = n;
        return true;
    }
    return false;
}

int eventpoll_wait(int epfd, struct eventpoll_event *out_events,
                   int maxevents, int timeout_ms,
                   const void *sigmask, size_t sigsetsize)
{
    vfile_t *ep_vf;
    epoll_t *ep;
    if (epoll_get_ref(epfd, &ep, &ep_vf) < 0)
        return -EBADF;
    if (!out_events || maxevents <= 0 || maxevents > EPOLL_ABS_MAX_FDS) {
        epoll_put_ref(ep_vf);
        return -EINVAL;
    }

    task_t *t = proc_current();
    signal_state_t *saved_ss = NULL;
    uint64_t saved_blocked = 0;
    int mask_ret = epoll_wait_apply_sigmask(t, sigmask, sigsetsize,
                                            &saved_ss, &saved_blocked);
    if (mask_ret < 0) {
        epoll_put_ref(ep_vf);
        return mask_ret;
    }

    int has_timeout = timeout_ms >= 0;
    uint64_t deadline = 0;
    if (has_timeout) {
        uint64_t ticks = timeout_ms > 0
                             ? (uint64_t)timeout_ms * TICKS_PER_SEC / 1000ULL : 0;
        if (timeout_ms > 0 && ticks == 0)
            ticks = 1;
        deadline = timer_get_ticks() + ticks;
    }

    readiness_interest_t small_interests[EPOLL_INLINE_INTERESTS];
    epoll_wait_item_t small_snapshots[EPOLL_INLINE_INTERESTS];
    epoll_wait_scratch_t scratch = {
        .inline_interests = EPOLL_INLINE_INTERESTS ? small_interests : NULL,
        .inline_snapshots = EPOLL_INLINE_INTERESTS ? small_snapshots : NULL,
        .chunk_count = EPOLL_INLINE_INTERESTS ? 1 : 0,
        .capacity = EPOLL_INLINE_INTERESTS,
    };
    if (EPOLL_INLINE_INTERESTS) {
        scratch.interest_chunks = &scratch.inline_interests;
        scratch.snapshot_chunks = &scratch.inline_snapshots;
    }
    bool force_max = false;
    int total_ready = 0;

    for (;;) {
        bool all_notified = false;
        int notified = epoll_probe_candidates(ep, out_events, maxevents,
                                              &all_notified);
        if (notified > 0 || (notified == 0 && timeout_ms == 0)) {
            total_ready = notified;
            break;
        }
        if (notified == 0 && all_notified) {
            total_ready = epoll_park_notified(ep, deadline, has_timeout);
            if (total_ready == READINESS_RETRY)
                continue;
            break;
        }
        if (epoll_wait_run_round(ep, &scratch, notified, out_events, maxevents,
                                 timeout_ms, deadline, has_timeout, &force_max,
                                 &total_ready))
            break;
    }

    if (sigmask && saved_ss) {
        if (total_ready == -EINTR)
            signal_task_defer_mask_restore(t, saved_blocked);
        else
            signal_task_restore_mask(t, saved_blocked);
    }

    epoll_scratch_free(&scratch);
    epoll_put_ref(ep_vf);
    return total_ready;
}
