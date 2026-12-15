#ifndef _FS_READINESS_H
#define _FS_READINESS_H

struct vfile;

#include "core/sync.h"
#include "fs/vfs.h"

#define READINESS_MAX_FILE_SOURCES 4
#define READINESS_MAX_GLOBAL_ITEMS 131072
#define READINESS_RETRY            (-4096)

#define READINESS_INTEREST_CHUNK_SHIFT 9
#define READINESS_INTEREST_CHUNK_SIZE  (1u << READINESS_INTEREST_CHUNK_SHIFT)
#define READINESS_INTEREST_CHUNK_MASK  (READINESS_INTEREST_CHUNK_SIZE - 1u)

#define READINESS_F_GLOBAL_FD      (1u << 0)

#define READINESS_MODE_EDGE        (1u << 0)
#define READINESS_MODE_ONESHOT     (1u << 1)

/* Test-only barriers at the three lost-wakeup windows.  The hook runs without
 * readiness locks held and must only make a bounded state change. */
#define READINESS_TEST_AFTER_SAMPLE 0
#define READINESS_TEST_AFTER_ATTACH 1
#define READINESS_TEST_BEFORE_PARK  2
#ifdef CONFIG_DUAL_ABI_WAIT_TEST
void readiness_test_set_hook(void (*fn)(int phase));
#endif

typedef struct readiness_source {
    wait_queue_t *queue;
    uintptr_t key;
    uint64_t deadline;
} readiness_source_t;

typedef struct readiness_state {
    uint32_t mode;
    short active;
    uint64_t generation;
    bool enabled;
} readiness_state_t;

/* Optional policy hook run synchronously during readiness_scan.  The owner
 * must keep arg alive for the whole readiness_wait_once call.  Implementations
 * must be nonblocking and must not retain arg. Generation identifies the
 * source snapshot for edge states and callbacks without a state object. */
typedef short (*readiness_filter_fn)(short raw, uint64_t generation,
                                     void *arg);

typedef struct readiness_interest {
    int fd;                 /* calling task's fd (ignored with F_GLOBAL_FD) */
    struct vfile *vfile;    /* with F_GLOBAL_FD, caller pins it for the wait */
    short events;
    short revents;
    uint32_t flags;
    uintptr_t cookie;
    uint64_t expected_identity;
    readiness_state_t *state;
    readiness_filter_fn filter;
    void *filter_arg;
} readiness_interest_t;

typedef bool (*readiness_extra_ready_fn)(void *arg);

typedef struct readiness_extra {
    readiness_source_t source;
    readiness_extra_ready_fn ready;
    void *arg;
} readiness_extra_t;

void readiness_state_init(readiness_state_t *state, uint32_t mode);
void readiness_state_rearm(readiness_state_t *state, uint32_t mode);
short readiness_state_filter(short raw, uint64_t generation,
                             readiness_state_t *state);

/* Sample a pinned file, optionally using the normal edge-generation rules. */
int readiness_sample_pinned(struct vfile *file, short events, bool edge,
                            short *ready, uint64_t *generation);

typedef struct readiness_interest_vec {
    readiness_interest_t **chunks;
    size_t chunk_count;
    size_t chunk_size;
} readiness_interest_vec_t;

static inline readiness_interest_t *
readiness_interest_at(const readiness_interest_vec_t *vec, size_t idx)
{
    if (vec->chunk_count <= 1)
        return &vec->chunks[0][idx];
    return &vec->chunks[idx >> READINESS_INTEREST_CHUNK_SHIFT]
                       [idx & READINESS_INTEREST_CHUNK_MASK];
}

/* Query without collecting wait sources. -EOPNOTSUPP means the set needs
 * the full engine to resolve local descriptors or sample edge generations. */
int readiness_try_pinned(readiness_interest_t *items, size_t count,
                         const readiness_extra_t *extra, size_t extra_count,
                         size_t max_ready);
int readiness_try_pinned_vec(const readiness_interest_vec_t *items,
                             size_t count, const readiness_extra_t *extra,
                             size_t extra_count, size_t max_ready);

/*
 * Query, subscribe, re-query and park once.  READINESS_RETRY asks the adapter
 * to rebuild its interest snapshot after an event or an internal source
 * deadline.  A non-negative result is the number of ready interests.
 */
int readiness_wait_once(readiness_interest_t *items, size_t count,
                        const readiness_extra_t *extra, size_t extra_count,
                        size_t max_ready, uint64_t deadline,
                        bool has_deadline);
int readiness_wait_chunked(const readiness_interest_vec_t *items, size_t count,
                           const readiness_extra_t *extra, size_t extra_count,
                           size_t max_ready, uint64_t deadline,
                           bool has_deadline);

#endif /* _FS_READINESS_H */
