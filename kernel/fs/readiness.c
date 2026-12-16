#include "fs/readiness.h"

#include "core/consts.h"
#include "core/poll.h"
#include "core/string.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "fs/fdtable.h"
#include "fs/file.h"
#include "mm/slab.h"
#include "proc/proc.h"

#define READINESS_FALLBACK_TICKS \
    (MS_TO_TICKS(1) ? MS_TO_TICKS(1) : 1)

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
static void (*readiness_test_hook_fn)(int phase);

void readiness_test_set_hook(void (*fn)(int phase))
{
    readiness_test_hook_fn = fn;
}

static inline void readiness_test_hook(int phase)
{
    if (readiness_test_hook_fn)
        readiness_test_hook_fn(phase);
}
#else
static inline void readiness_test_hook(int phase)
{
    (void)phase;
}
#endif

typedef struct readiness_slot {
    vfile_t *file;
    uint64_t identity;
    readiness_source_t sources[READINESS_MAX_FILE_SOURCES];
    uint64_t source_generations[READINESS_MAX_FILE_SOURCES];
    size_t source_count;
} readiness_slot_t;

typedef struct readiness_link {
    wait_queue_t *queue;
    wait_queue_entry_t entry;
} readiness_link_t;

#if KERNEL_STACK_SIZE >= 8192
#define READINESS_INLINE_SLOTS 8
#define READINESS_INLINE_LINKS 12
#else
#define READINESS_INLINE_SLOTS 0
#define READINESS_INLINE_LINKS 0
#endif

/* Chunk sizes keep every allocation <= 64 KiB (buddy order <= 4), avoiding
 * MAX_ORDER (8 MiB) contiguous allocation failures at 65K–131K items. */
#define READINESS_SLOT_CHUNK_SHIFT 8 /* 256 * 152 B = 38,912 B */
#define READINESS_SLOT_CHUNK_SIZE  (1u << READINESS_SLOT_CHUNK_SHIFT)
#define READINESS_SLOT_CHUNK_MASK  (READINESS_SLOT_CHUNK_SIZE - 1u)

#define READINESS_LINK_CHUNK_SHIFT 9 /* 512 * 80 B = 40,960 B */
#define READINESS_LINK_CHUNK_SIZE  (1u << READINESS_LINK_CHUNK_SHIFT)
#define READINESS_LINK_CHUNK_MASK  (READINESS_LINK_CHUNK_SIZE - 1u)

typedef struct readiness_slot_vec {
    readiness_slot_t *inline_ptr;
    readiness_slot_t **chunks;
    size_t chunk_count;
} readiness_slot_vec_t;

typedef struct readiness_link_vec {
    readiness_link_t *inline_ptr;
    readiness_link_t **chunks;
    size_t chunk_count;
} readiness_link_vec_t;

static inline readiness_slot_t *
readiness_slot_at(const readiness_slot_vec_t *vec, size_t idx)
{
    if (vec->inline_ptr)
        return &vec->inline_ptr[idx];
    return &vec->chunks[idx >> READINESS_SLOT_CHUNK_SHIFT]
                       [idx & READINESS_SLOT_CHUNK_MASK];
}

static inline readiness_link_t *
readiness_link_at(const readiness_link_vec_t *vec, size_t idx)
{
    if (vec->inline_ptr)
        return &vec->inline_ptr[idx];
    return &vec->chunks[idx >> READINESS_LINK_CHUNK_SHIFT]
                       [idx & READINESS_LINK_CHUNK_MASK];
}

void readiness_state_init(readiness_state_t *state, uint32_t mode)
{
    if (!state)
        return;
    state->mode = mode;
    state->active = 0;
    state->generation = 0;
    state->enabled = true;
}

void readiness_state_rearm(readiness_state_t *state, uint32_t mode)
{
    readiness_state_init(state, mode);
}

static uint64_t readiness_slot_generation(const readiness_slot_t *slot)
{
    uint64_t generation = 0;
    for (size_t i = 0; i < slot->source_count; i++) {
        uintptr_t queue = (uintptr_t)slot->sources[i].queue;
        uint64_t value = wait_queue_generation(slot->sources[i].queue);
        generation ^= value + (uint64_t)(queue >> 4) +
                      0x9e3779b97f4a7c15ULL +
                      (generation << 6) + (generation >> 2);
    }
    return generation;
}

static bool readiness_collect_sources(readiness_slot_t *slot,
                                      readiness_interest_t *item)
{
    slot->source_count = 0;
    vfile_ops_t *ops = slot->file ? slot->file->ops : NULL;
    if (!ops || !ops->poll_sources)
        return true;

    slot->source_count = ops->poll_sources(
        slot->file, item->events, slot->sources,
        READINESS_MAX_FILE_SOURCES);
    if (slot->source_count > READINESS_MAX_FILE_SOURCES)
        slot->source_count = READINESS_MAX_FILE_SOURCES;

    /* Fixed sources can still signal concurrently. Record generations for
     * the same validation around readiness scans and wait registration. */
    if (ops->poll_sources_fixed) {
        for (size_t i = 0; i < slot->source_count; i++)
            slot->source_generations[i] =
                wait_queue_generation(slot->sources[i].queue);
        return true;
    }

    readiness_source_t first[READINESS_MAX_FILE_SOURCES];
    size_t first_count = slot->source_count;
    memcpy(first, slot->sources, first_count * sizeof(*first));
    uint64_t first_generations[READINESS_MAX_FILE_SOURCES];
    for (size_t i = 0; i < first_count; i++)
        first_generations[i] = wait_queue_generation(first[i].queue);

    slot->source_count = ops->poll_sources(
        slot->file, item->events, slot->sources,
        READINESS_MAX_FILE_SOURCES);
    if (slot->source_count > READINESS_MAX_FILE_SOURCES)
        slot->source_count = READINESS_MAX_FILE_SOURCES;
    bool stable = first_count == slot->source_count;
    for (size_t i = 0; i < slot->source_count; i++) {
        slot->source_generations[i] =
            wait_queue_generation(slot->sources[i].queue);
        if (i >= first_count ||
            first[i].queue != slot->sources[i].queue ||
            first[i].key != slot->sources[i].key ||
            first[i].deadline != slot->sources[i].deadline ||
            first_generations[i] != slot->source_generations[i])
            stable = false;
    }
    return stable;
}

static bool readiness_slot_sources_changed(const readiness_slot_t *slot)
{
    for (size_t j = 0; j < slot->source_count; j++)
        if (slot->source_generations[j] !=
            wait_queue_generation(slot->sources[j].queue))
            return true;
    return false;
}

static bool readiness_sources_changed_vec(const readiness_slot_vec_t *slots,
                                          size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (readiness_slot_sources_changed(readiness_slot_at(slots, i)))
            return true;
    }
    return false;
}

short readiness_state_filter(short raw, uint64_t generation,
                             readiness_state_t *state)
{
    if (!state)
        return raw;
    if (!state->enabled)
        return 0;
    if (!raw) {
        state->active = 0;
        state->generation = generation;
        return 0;
    }

    bool deliver = !(state->mode & READINESS_MODE_EDGE) ||
                   !state->active || state->generation != generation;
    state->active = raw;
    state->generation = generation;
    if (!deliver)
        return 0;
    if (state->mode & READINESS_MODE_ONESHOT)
        state->enabled = false;
    return raw;
}

static short readiness_interest_filter(readiness_interest_t *item,
                                       short raw, uint64_t generation,
                                       bool apply_default)
{
    if (item->filter)
        return item->filter(raw, generation, item->filter_arg);
    return apply_default ? readiness_state_filter(raw, generation, item->state) :
                           raw;
}

static bool readiness_uses_generation(const readiness_interest_t *item)
{
    if (item->state)
        return (item->state->mode & READINESS_MODE_EDGE) != 0;
    return item->filter != NULL;
}

static short readiness_raw(vfile_t *file, short events)
{
    int result = vfs_poll_file(file, events);
    short raw = result < 0 ? POLLNVAL : (short)result;
    return raw & (short)(events | POLLERR | POLLHUP | POLLNVAL);
}

int readiness_sample_pinned(vfile_t *file, short events, bool edge,
                            short *ready, uint64_t *generation)
{
    readiness_interest_t item = { .events = events };
    readiness_slot_t slot = { .file = file };
    if (edge && !readiness_collect_sources(&slot, &item))
        return READINESS_RETRY;
    *ready = readiness_raw(file, events);
    *generation = edge ? readiness_slot_generation(&slot) : 0;
    if (edge && readiness_slot_sources_changed(&slot))
        return READINESS_RETRY;
    return 0;
}

static bool readiness_scan_one(readiness_interest_t *item,
                               readiness_slot_t *slot,
                               bool limit_reached)
{
    item->revents = 0;
    if (limit_reached)
        return false;
    if (item->fd < 0 && !(item->flags & READINESS_F_GLOBAL_FD))
        return false;
    bool track_generation = readiness_uses_generation(item);
    if (!slot->file ||
        (!(item->flags & READINESS_F_GLOBAL_FD) &&
         !fdtable_current_matches_file(item->fd, slot->file,
                                       slot->identity)) ||
        (item->expected_identity &&
         item->expected_identity != slot->identity)) {
        item->revents = readiness_interest_filter(
            item, POLLNVAL,
            track_generation && slot->file ? readiness_slot_generation(slot) : 0,
            false);
        return item->revents != 0;
    }

    short raw = readiness_raw(slot->file, item->events);
    item->revents = readiness_interest_filter(
        item, raw, track_generation ? readiness_slot_generation(slot) : 0, true);
    return item->revents != 0;
}

static int readiness_scan(readiness_interest_t *items,
                          readiness_slot_t *slots, size_t count,
                          size_t max_ready)
{
    int ready = 0;
    for (size_t i = 0; i < count; i++) {
        if (readiness_scan_one(&items[i], &slots[i],
                               max_ready && (size_t)ready >= max_ready))
            ready++;
    }
    return ready;
}

static int readiness_scan_vec(const readiness_interest_vec_t *items,
                              const readiness_slot_vec_t *slots, size_t count,
                              size_t max_ready)
{
    if (!count)
        return 0;
    if (items->chunk_count <= 1 && slots->inline_ptr)
        return readiness_scan(items->chunks[0], slots->inline_ptr, count,
                              max_ready);
    int ready = 0;
    for (size_t i = 0; i < count; i++) {
        if (readiness_scan_one(readiness_interest_at(items, i),
                               readiness_slot_at(slots, i),
                               max_ready && (size_t)ready >= max_ready))
            ready++;
    }
    return ready;
}

static bool readiness_extra_ready(const readiness_extra_t *extra,
                                  size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (extra[i].ready && extra[i].ready(extra[i].arg))
            return true;
    return false;
}

int readiness_try_pinned_vec(const readiness_interest_vec_t *items,
                             size_t count, const readiness_extra_t *extra,
                             size_t extra_count, size_t max_ready)
{
    if (count && (!items || !items->chunks || !items->chunk_count))
        return -EINVAL;
    /* Check the whole set before updating readiness state. Edge watches
     * need a generation sample even when the caller will never sleep. */
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = readiness_interest_at(items, i);
        if (!(item->flags & READINESS_F_GLOBAL_FD) ||
            readiness_uses_generation(item))
            return -EOPNOTSUPP;
    }

    size_t ready = 0;
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = readiness_interest_at(items, i);
        item->revents = 0;
        if (max_ready && ready >= max_ready)
            continue;
        vfile_t *file = item->vfile;
        if (!file || (item->expected_identity &&
                      item->expected_identity != file->identity)) {
            item->revents = readiness_interest_filter(item, POLLNVAL, 0, false);
        } else {
            short raw = readiness_raw(file, item->events);
            item->revents = readiness_interest_filter(item, raw, 0, true);
        }
        ready += item->revents != 0;
    }
    return readiness_extra_ready(extra, extra_count) ? READINESS_RETRY : (int)ready;
}

int readiness_try_pinned(readiness_interest_t *items, size_t count,
                         const readiness_extra_t *extra, size_t extra_count,
                         size_t max_ready)
{
    readiness_interest_t *chunk0 = items;
    readiness_interest_vec_t vec = {
        .chunks = &chunk0,
        .chunk_count = count ? 1 : 0,
        .chunk_size = count ? count : 1,
    };
    return readiness_try_pinned_vec(&vec, count, extra, extra_count, max_ready);
}

static uint64_t readiness_min_deadline(uint64_t current, uint64_t candidate)
{
    if (!candidate)
        return current;
    return !current || candidate < current ? candidate : current;
}

/* A push-only source needs a queue link and a post-link predicate check.
 * Leave the descriptor snapshots and their stack storage on the file path. */
static int readiness_wait_extra_once(const readiness_extra_t *extra,
                                     uint64_t deadline, bool has_deadline)
{
    if (readiness_extra_ready(extra, 1))
        return READINESS_RETRY;
    if (has_deadline && timer_get_ticks() >= deadline)
        return 0;

    uint64_t park_deadline = readiness_min_deadline(
        has_deadline ? deadline : 0, extra->source.deadline);
    proc_wait_token_t token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE,
                                                park_deadline);
    if (!token.task)
        return token.prepare_error == PROC_PARK_PREPARE_TIMEOUT_CAPACITY ?
               -EAGAIN : -EINTR;

    wait_queue_t *queue = extra->source.queue;
    wait_queue_entry_t entry = {0};
    bool linked = queue && wait_queue_link(queue, &entry, token, extra->source.key);
    int result = READINESS_RETRY;
    bool ready = readiness_extra_ready(extra, 1);
    bool expired = has_deadline && timer_get_ticks() >= deadline;
    if (ready || expired || (queue && !linked)) {
        (void)proc_park_cancel(token);
        if (!ready)
            result = expired ? 0 : -EAGAIN;
    } else if (proc_wake_reason_is_task_interrupt(proc_park_commit(token))) {
        result = -EINTR;
    }
    if (linked)
        wait_queue_unlink(queue, &entry);
    proc_park_finish(token);
    return result;
}

static int readiness_alloc_slots(size_t count, readiness_slot_t *small_slots,
                                 readiness_slot_vec_t *slots)
{
    memset(slots, 0, sizeof(*slots));
    if (count <= READINESS_INLINE_SLOTS) {
        slots->inline_ptr = small_slots;
        if (count)
            memset(small_slots, 0, count * sizeof(*small_slots));
        return 0;
    }
    size_t nchunks = (count + READINESS_SLOT_CHUNK_SIZE - 1) >>
                     READINESS_SLOT_CHUNK_SHIFT;
    slots->chunks = kcalloc(nchunks, sizeof(*slots->chunks));
    if (!slots->chunks)
        return -ENOMEM;
    slots->chunk_count = nchunks;
    for (size_t c = 0; c < nchunks; c++) {
        size_t n = (c + 1 < nchunks) ? READINESS_SLOT_CHUNK_SIZE :
                   (count - c * READINESS_SLOT_CHUNK_SIZE);
        slots->chunks[c] = kcalloc(n, sizeof(readiness_slot_t));
        if (!slots->chunks[c]) {
            for (size_t k = 0; k < c; k++)
                kfree(slots->chunks[k]);
            kfree(slots->chunks);
            slots->chunks = NULL;
            slots->chunk_count = 0;
            return -ENOMEM;
        }
    }
    return 0;
}

static int readiness_alloc_links(size_t cap, readiness_link_t *small_links,
                                 readiness_link_vec_t *links)
{
    memset(links, 0, sizeof(*links));
    if (cap <= READINESS_INLINE_LINKS) {
        links->inline_ptr = small_links;
        if (cap)
            memset(small_links, 0, cap * sizeof(*small_links));
        return 0;
    }
    size_t nchunks = (cap + READINESS_LINK_CHUNK_SIZE - 1) >>
                     READINESS_LINK_CHUNK_SHIFT;
    links->chunks = kcalloc(nchunks, sizeof(*links->chunks));
    if (!links->chunks)
        return -ENOMEM;
    links->chunk_count = nchunks;
    for (size_t c = 0; c < nchunks; c++) {
        size_t n = (c + 1 < nchunks) ? READINESS_LINK_CHUNK_SIZE :
                   (cap - c * READINESS_LINK_CHUNK_SIZE);
        links->chunks[c] = kcalloc(n, sizeof(readiness_link_t));
        if (!links->chunks[c]) {
            for (size_t k = 0; k < c; k++)
                kfree(links->chunks[k]);
            kfree(links->chunks);
            links->chunks = NULL;
            links->chunk_count = 0;
            return -ENOMEM;
        }
    }
    return 0;
}

static uintptr_t readiness_resolve_slots(const readiness_interest_vec_t *items,
                                         readiness_slot_vec_t *slots,
                                         size_t count, bool *plain_poll)
{
    uintptr_t local_interests = 0;
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = readiness_interest_at(items, i);
        readiness_slot_t *slot = readiness_slot_at(slots, i);
        item->revents = 0;
        if (item->state || item->filter)
            *plain_poll = false;
        if (item->fd < 0 && !(item->flags & READINESS_F_GLOBAL_FD))
            continue;
        if (item->flags & READINESS_F_GLOBAL_FD) {
            /* The adapter holds this file through the entire wait. */
            slot->file = item->vfile;
        } else {
            local_interests |= fdtable_readiness_bit(item->fd);
            slot->file = fdtable_get_current_file_ref(item->fd);
        }
        if (slot->file)
            slot->identity = slot->file->identity;
    }
    return local_interests;
}

static size_t readiness_collect_all_sources(
    const readiness_interest_vec_t *items, readiness_slot_vec_t *slots,
    size_t count, const readiness_extra_t *extra, size_t extra_count,
    uint64_t *park_deadline, bool *fallback, bool *sources_stable)
{
    size_t link_cap = extra_count;
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = readiness_interest_at(items, i);
        readiness_slot_t *slot = readiness_slot_at(slots, i);
        if (!slot->file)
            continue;
        if (!readiness_collect_sources(slot, item))
            *sources_stable = false;
        if (!slot->source_count && item->events != 0)
            *fallback = true;
        link_cap += slot->source_count;
        for (size_t j = 0; j < slot->source_count; j++)
            *park_deadline = readiness_min_deadline(
                *park_deadline, slot->sources[j].deadline);
    }
    for (size_t i = 0; i < extra_count; i++)
        *park_deadline = readiness_min_deadline(
            *park_deadline, extra[i].source.deadline);
    return link_cap;
}

static size_t readiness_link_all(readiness_link_vec_t *links,
                                 readiness_slot_vec_t *slots,
                                 size_t count, const readiness_extra_t *extra,
                                 size_t extra_count, proc_wait_token_t token,
                                 uintptr_t local_interests)
{
    size_t linked = 0;
    wait_queue_t *fdtable_waiters =
        local_interests ? fdtable_current_readiness_queue() : NULL;
    if (fdtable_waiters) {
        readiness_link_t *link = readiness_link_at(links, linked);
        link->queue = fdtable_waiters;
        if (wait_queue_link(fdtable_waiters, &link->entry,
                            token, local_interests))
            linked++;
    }
    for (size_t i = 0; i < count; i++) {
        readiness_slot_t *slot = readiness_slot_at(slots, i);
        for (size_t j = 0; j < slot->source_count; j++) {
            readiness_source_t source = slot->sources[j];
            if (!source.queue)
                continue;
            readiness_link_t *link = readiness_link_at(links, linked);
            link->queue = source.queue;
            if (wait_queue_link(source.queue, &link->entry, token, source.key))
                linked++;
        }
    }
    for (size_t i = 0; i < extra_count; i++) {
        readiness_source_t source = extra[i].source;
        if (!source.queue)
            continue;
        readiness_link_t *link = readiness_link_at(links, linked);
        link->queue = source.queue;
        if (wait_queue_link(source.queue, &link->entry, token, source.key))
            linked++;
    }
    return linked;
}

static void readiness_cleanup_wait(const readiness_interest_vec_t *items,
                                   readiness_slot_vec_t *slots, size_t count,
                                   readiness_link_vec_t *links)
{
    for (size_t i = 0; i < count; i++) {
        readiness_slot_t *slot = readiness_slot_at(slots, i);
        if (slot->file &&
            !(readiness_interest_at(items, i)->flags & READINESS_F_GLOBAL_FD))
            vfs_put_file(slot->file);
    }
    if (links->chunks) {
        for (size_t c = 0; c < links->chunk_count; c++)
            kfree(links->chunks[c]);
        kfree(links->chunks);
    }
    if (slots->chunks) {
        for (size_t c = 0; c < slots->chunk_count; c++)
            kfree(slots->chunks[c]);
        kfree(slots->chunks);
    }
}

static __attribute__((noinline)) int
readiness_wait_files_once(const readiness_interest_vec_t *items, size_t count,
                          const readiness_extra_t *extra, size_t extra_count,
                          size_t max_ready, uint64_t deadline, bool has_deadline)
{
    readiness_slot_t small_slots[READINESS_INLINE_SLOTS];
    readiness_slot_vec_t slots;
    if (readiness_alloc_slots(count, small_slots, &slots) < 0)
        return -ENOMEM;

    /* Most callers return from the first query. Allocate subscriptions only
     * when the call can actually park, and size them to its collected queues. */
    readiness_link_t small_links[READINESS_INLINE_LINKS];
    readiness_link_vec_t links = { .inline_ptr = small_links };
    bool fallback = false;
    bool sources_stable = true;
    bool plain_poll = count <= READINESS_INLINE_SLOTS && !extra_count;
    uint64_t park_deadline = has_deadline ? deadline : 0;
    uintptr_t local_interests =
        readiness_resolve_slots(items, &slots, count, &plain_poll);

    int ready;
    if (plain_poll) {
        /* A level-triggered query can report current events without touching
         * the wait queues. Collect sources and rescan before any sleep. */
        ready = readiness_scan_vec(items, &slots, count, max_ready);
        if (ready || (has_deadline && timer_get_ticks() >= deadline))
            goto out;
    }

    size_t link_cap = readiness_collect_all_sources(
        items, &slots, count, extra, extra_count,
        &park_deadline, &fallback, &sources_stable);

    ready = readiness_scan_vec(items, &slots, count, max_ready);
    readiness_test_hook(READINESS_TEST_AFTER_SAMPLE);
    bool external_ready = readiness_extra_ready(extra, extra_count);
    bool sources_changed = !sources_stable ||
                           readiness_sources_changed_vec(&slots, count);
    if (external_ready || ready > 0 || sources_changed) {
        ready = external_ready || (ready == 0 && sources_changed) ?
                READINESS_RETRY : ready;
        goto out;
    }
    uint64_t now = timer_get_ticks();
    if (has_deadline && now >= deadline) {
        ready = 0;
        goto out;
    }
    if (fallback)
        park_deadline = readiness_min_deadline(
            park_deadline, now + READINESS_FALLBACK_TICKS);

    link_cap += local_interests != 0;
    if (readiness_alloc_links(link_cap, small_links, &links) < 0) {
        ready = -ENOMEM;
        goto out;
    }

    proc_wait_token_t token =
        proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, park_deadline);
    if (!token.task) {
        ready = token.prepare_error == PROC_PARK_PREPARE_TIMEOUT_CAPACITY ?
                -EAGAIN : -EINTR;
        goto out;
    }

    size_t linked = readiness_link_all(&links, &slots, count, extra,
                                       extra_count, token, local_interests);
    readiness_test_hook(READINESS_TEST_AFTER_ATTACH);
    ready = readiness_scan_vec(items, &slots, count, max_ready);
    external_ready = readiness_extra_ready(extra, extra_count);
    sources_changed = readiness_sources_changed_vec(&slots, count);
    bool requery = false;
    if (ready > 0 || external_ready || sources_changed ||
        (has_deadline && timer_get_ticks() >= deadline)) {
        (void)proc_park_cancel(token);
        if (external_ready || (ready == 0 && sources_changed))
            ready = READINESS_RETRY;
    } else {
        readiness_test_hook(READINESS_TEST_BEFORE_PARK);
        proc_wake_reason_t reason = proc_park_commit(token);
        if (proc_wake_reason_is_task_interrupt(reason))
            ready = -EINTR;
        else {
            ready = READINESS_RETRY;
            requery = reason == PROC_WAKE_EVENT && !local_interests;
        }
    }

    for (size_t i = 0; i < linked; i++) {
        readiness_link_t *link = readiness_link_at(&links, i);
        wait_queue_unlink(link->queue, &link->entry);
    }
    proc_park_finish(token);

    /* Retained watches can reuse their pinned files on a readiness wake.
     * Recollect sources for edge generations and let the adapter rebuild
     * when its watch set changed or no file is ready. Local descriptors are
     * looked up again so a concurrent close or dup is reflected on retry. */
    if (requery && !readiness_extra_ready(extra, extra_count)) {
        bool stable = true;
        for (size_t i = 0; i < count; i++) {
            readiness_interest_t *item = readiness_interest_at(items, i);
            if (readiness_uses_generation(item) &&
                !readiness_collect_sources(readiness_slot_at(&slots, i), item))
                stable = false;
        }
        if (stable) {
            int result = readiness_scan_vec(items, &slots, count, max_ready);
            if (result > 0 && !readiness_extra_ready(extra, extra_count))
                ready = result;
        }
    }
out:
    readiness_cleanup_wait(items, &slots, count, &links);
    return ready;
}

int readiness_wait_chunked(const readiness_interest_vec_t *items, size_t count,
                           const readiness_extra_t *extra, size_t extra_count,
                           size_t max_ready, uint64_t deadline,
                           bool has_deadline)
{
    if ((!items && count) || (!extra && extra_count))
        return -EINVAL;
    if (count) {
        if (!items->chunks || !items->chunk_count)
            return -EINVAL;
        size_t need_chunks = items->chunk_count == 1 ? 1 :
            ((count + READINESS_INTEREST_CHUNK_SIZE - 1) >>
             READINESS_INTEREST_CHUNK_SHIFT);
        if (items->chunk_count < need_chunks)
            return -EINVAL;
        for (size_t c = 0; c < need_chunks; c++)
            if (!items->chunks[c])
                return -EINVAL;
    }

    size_t local_max = (size_t)MAX_FILES * 3;
    size_t global_max = local_max > READINESS_MAX_GLOBAL_ITEMS ?
                        local_max : READINESS_MAX_GLOBAL_ITEMS;
    if (count > global_max)
        return -EINVAL;
    if (count > local_max) {
        for (size_t i = 0; i < count; i++) {
            if (!(readiness_interest_at(items, i)->flags &
                  READINESS_F_GLOBAL_FD))
                return -EINVAL;
        }
    }

    if (!count && extra_count == 1)
        return readiness_wait_extra_once(extra, deadline, has_deadline);
    return readiness_wait_files_once(items, count, extra, extra_count,
                                     max_ready, deadline, has_deadline);
}

int readiness_wait_once(readiness_interest_t *items, size_t count,
                        const readiness_extra_t *extra, size_t extra_count,
                        size_t max_ready, uint64_t deadline,
                        bool has_deadline)
{
    if (!items && count)
        return -EINVAL;
    readiness_interest_t *chunk0 = items;
    readiness_interest_vec_t vec = {
        .chunks = &chunk0,
        .chunk_count = count ? 1 : 0,
        .chunk_size = count ? count : 1,
    };
    return readiness_wait_chunked(&vec, count, extra, extra_count, max_ready,
                                  deadline, has_deadline);
}
