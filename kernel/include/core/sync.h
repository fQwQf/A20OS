#ifndef _CORE_SYNC_H
#define _CORE_SYNC_H

#include "core/lock.h"
#include "core/types.h"
#include "proc/park.h"

struct wait_queue;

typedef struct wait_queue_entry {
    struct wait_queue_entry *next;
    struct wait_queue_entry *prev;
    struct wait_queue *queue;
    struct task_t *task;
    uint64_t wait_seq;
    uint32_t flags;
    uintptr_t key;
    void *priv;
    bool linked;
} wait_queue_entry_t;

/* A source notification sets a bit. wake_all also forwards the event to
 * the optional leaf queue. Keep both targets alive until detaching the watch.
 * A leaf queue cannot itself have source watches. */
typedef struct wait_queue_watch {
    struct wait_queue_watch *next;
    struct wait_queue *queue;
    unsigned long *pending;
    unsigned long mask;
    struct wait_queue *leaf;
} wait_queue_watch_t;

typedef struct wait_queue {
    spinlock_t lock;
    wait_queue_entry_t *head;
    uint64_t generation;
} wait_queue_t;

#define WAIT_QUEUE_INIT { SPINLOCK_INIT, NULL, 0 }

/*
 * WAIT_QUEUE_PARK_PROTOCOL:
 * - The caller creates one park token before acquiring the object lock.
 * - While holding the object lock it rechecks the persistent condition and
 *   links one or more entries with wait_queue_link().
 * - A waker detaches the stack entry and copies task + wait_seq while holding
 *   q->lock, clears the entry, releases q->lock, then calls proc_try_wake().
 * - The waiter commits after dropping the object lock, unlinks every remaining
 *   entry after wake, rechecks the condition under its object lock, and then
 *   finishes the token.
 * - If the condition became true before link/commit, the caller explicitly
 *   cancels and finishes the token.
 */

void wait_queue_init(wait_queue_t *q);
uint64_t wait_queue_generation(wait_queue_t *q);
void wait_queue_watch_attach(wait_queue_t *q, wait_queue_watch_t *watch,
                             unsigned long *pending, unsigned long mask,
                             wait_queue_t *leaf);
void wait_queue_watch_detach(wait_queue_watch_t *watch);
bool wait_queue_link(wait_queue_t *q, wait_queue_entry_t *entry,
                     proc_wait_token_t token, uintptr_t key);
void wait_queue_unlink(wait_queue_t *q, wait_queue_entry_t *entry);
unsigned wait_queue_wake_one(wait_queue_t *q, uintptr_t key,
                             proc_wake_reason_t reason);
struct task_t *wait_queue_peek_key(wait_queue_t *q, uintptr_t key);
unsigned wait_queue_wake_all(wait_queue_t *q, uintptr_t key,
                             proc_wake_reason_t reason);
unsigned wait_queue_collect_one(wait_queue_t *q, uintptr_t key,
                                proc_wake_reason_t reason,
                                proc_wake_q_t *wake_q);
unsigned wait_queue_collect_all(wait_queue_t *q, uintptr_t key,
                                proc_wake_reason_t reason,
                                proc_wake_q_t *wake_q,
                                bool *complete);

/* Collect source and notification waiters. Flush and finish with
 * wait_queue_wake_all if the batch is incomplete. */
unsigned wait_queue_collect_all_notified(wait_queue_t *q, uintptr_t key,
                                         proc_wake_reason_t reason,
                                         proc_wake_q_t *wake_q, bool *complete);

/*
 * Locked variants for waiters that already hold q->lock (e.g. a futex word
 * that must link atomically with its value re-check).  The caller is
 * responsible for the q->lock hold/release.
 */
bool wait_queue_link_locked(wait_queue_t *q, wait_queue_entry_t *entry,
                            proc_wait_token_t token, uintptr_t key);
unsigned wait_queue_purge_task_locked(wait_queue_t *q, struct task_t *task);

/*
 * Predicate-matched wait-queue operations.
 *
 * These extend the key-equality primitives above with arbitrary per-entry
 * matching so that object-specific waiters (futex words, EventQ kinds, ...)
 * build on the SAME wait-queue structure instead of reimplementing their own
 * waiter lists.  wait_queue_entry_t::priv carries the object's match data
 * and is owned by the waiter; it is never dereferenced by the generic layer.
 */

typedef bool (*wait_queue_match_fn)(const wait_queue_entry_t *entry,
                                    void *arg);
typedef void (*wait_queue_rekey_fn)(wait_queue_entry_t *entry, void *arg);

/* Dequeue up to @limit matching entries into @wake_q (then flush). */
unsigned wait_queue_collect_matching(wait_queue_t *q,
                                     wait_queue_match_fn match, void *arg,
                                     unsigned limit,
                                     proc_wake_reason_t reason,
                                     proc_wake_q_t *wake_q,
                                     bool *complete);
/* Same operation with q->lock already held; flush only after dropping all
 * object/MM/queue locks. Detached references transfer to wake_q. */
unsigned wait_queue_collect_matching_locked(wait_queue_t *q,
                                     wait_queue_match_fn match, void *arg,
                                     unsigned limit,
                                     proc_wake_reason_t reason,
                                     proc_wake_q_t *wake_q,
                                     bool *complete);
/*
 * Move up to @limit matching entries from q_from to q_to, invoking @rekey on
 * each moved entry so its key/priv can be rebound to the destination object.
 * @rekey_arg is passed only to @rekey (the match predicate consumes @arg).
 * q_from/q_to may be the same queue (counts matches only).  The two queue
 * locks are taken in address order, preserving the wait_queue lock discipline.
 */
unsigned wait_queue_requeue_matching(wait_queue_t *q_from, wait_queue_t *q_to,
                                     wait_queue_match_fn match, void *arg,
                                     unsigned limit,
                                     wait_queue_rekey_fn rekey,
                                     void *rekey_arg);
/* Remove every entry of @task from @q and release its queued reference. */
unsigned wait_queue_purge_task(wait_queue_t *q, struct task_t *task);

typedef struct mutex {
    spinlock_t lock;
    int locked;
    int depth;
    void *owner;
    wait_queue_t waiters;
} mutex_t;

#define MUTEX_INIT { SPINLOCK_INIT, 0, 0, NULL, WAIT_QUEUE_INIT }

void mutex_init(mutex_t *m);
int  mutex_trylock(mutex_t *m);
void mutex_lock(mutex_t *m);
void mutex_unlock(mutex_t *m);

/* Sleeping reader/writer mutex.  Waiting writers stop new readers so a
 * sustained read stream cannot starve writeback or eviction. */
typedef struct rw_mutex_state {
    unsigned readers;
    unsigned waiting_writers;
    int writer;
    void *owner;
} rw_mutex_state_t;

typedef struct rw_mutex {
    spinlock_t lock;
    rw_mutex_state_t state;
    wait_queue_t reader_waiters;
    wait_queue_t writer_waiters;
} rw_mutex_t;

#define RW_MUTEX_INIT \
    { SPINLOCK_INIT, { 0, 0, 0, NULL }, WAIT_QUEUE_INIT, WAIT_QUEUE_INIT }

void rw_mutex_init(rw_mutex_t *rw);
void rw_mutex_read_lock(rw_mutex_t *rw);
void rw_mutex_read_unlock(rw_mutex_t *rw);
void rw_mutex_write_lock(rw_mutex_t *rw);
void rw_mutex_write_unlock(rw_mutex_t *rw);

typedef struct completion {
    spinlock_t lock;
    unsigned done;
    wait_queue_t waiters;
} completion_t;

#define COMPLETION_INIT { SPINLOCK_INIT, 0, WAIT_QUEUE_INIT }

void completion_init(completion_t *c);
void complete(completion_t *c);
void complete_all(completion_t *c);
void wait_for_completion(completion_t *c);

#endif
