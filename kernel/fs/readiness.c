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

static bool readiness_sources_changed(const readiness_slot_t *slots,
                                      size_t count)
{
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < slots[i].source_count; j++)
            if (slots[i].source_generations[j] !=
                wait_queue_generation(slots[i].sources[j].queue))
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
    if (edge && readiness_sources_changed(&slot, 1))
        return READINESS_RETRY;
    return 0;
}

static int readiness_scan(readiness_interest_t *items,
                          readiness_slot_t *slots, size_t count,
                          size_t max_ready)
{
    int ready = 0;
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = &items[i];
        readiness_slot_t *slot = &slots[i];
        item->revents = 0;
        if (max_ready && (size_t)ready >= max_ready)
            continue;
        if (item->fd < 0 && !(item->flags & READINESS_F_GLOBAL_FD))
            continue;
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
            if (item->revents)
                ready++;
            continue;
        }

        short raw = readiness_raw(slot->file, item->events);
        item->revents = readiness_interest_filter(
            item, raw, track_generation ? readiness_slot_generation(slot) : 0, true);
        if (item->revents)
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

int readiness_try_pinned(readiness_interest_t *items, size_t count,
                         const readiness_extra_t *extra, size_t extra_count,
                         size_t max_ready)
{
    /* Check the whole set before updating readiness state. Edge watches
     * need a generation sample even when the caller will never sleep. */
    for (size_t i = 0; i < count; i++) {
        if (!(items[i].flags & READINESS_F_GLOBAL_FD) ||
            readiness_uses_generation(&items[i]))
            return -EOPNOTSUPP;
    }

    size_t ready = 0;
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = &items[i];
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

static __attribute__((noinline)) int
readiness_wait_files_once(readiness_interest_t *items, size_t count,
                          const readiness_extra_t *extra, size_t extra_count,
                          size_t max_ready, uint64_t deadline, bool has_deadline)
{
    readiness_slot_t small_slots[READINESS_INLINE_SLOTS];
    readiness_slot_t *slots = small_slots;
    if (count > READINESS_INLINE_SLOTS)
        slots = kcalloc(count, sizeof(*slots));
    else if (count)
        memset(slots, 0, count * sizeof(*slots));
    if (!slots)
        return -ENOMEM;

    /* Most callers return from the first query. Allocate subscriptions only
     * when the call can actually park, and size them to its collected queues. */
    readiness_link_t small_links[READINESS_INLINE_LINKS];
    readiness_link_t *links = small_links;
    size_t link_cap = extra_count;

    uintptr_t local_interests = 0;
    bool fallback = false;
    bool sources_stable = true;
    bool plain_poll = count <= READINESS_INLINE_SLOTS && !extra_count;
    uint64_t park_deadline = has_deadline ? deadline : 0;
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = &items[i];
        readiness_slot_t *slot = &slots[i];
        item->revents = 0;
        if (item->state || item->filter)
            plain_poll = false;
        if (item->fd < 0 && !(item->flags & READINESS_F_GLOBAL_FD))
            continue;
        if (item->flags & READINESS_F_GLOBAL_FD) {
            /* The adapter holds this file through the entire wait. */
            slot->file = item->vfile;
        } else {
            local_interests |= fdtable_readiness_bit(item->fd);
            slot->file = fdtable_get_current_file_ref(item->fd);
        }
        if (!slot->file)
            continue;
        slot->identity = slot->file->identity;
    }

    int ready;
    if (plain_poll) {
        /* A level-triggered query can report current events without touching
         * the wait queues. Collect sources and rescan before any sleep. */
        ready = readiness_scan(items, slots, count, max_ready);
        if (ready || (has_deadline && timer_get_ticks() >= deadline))
            goto out;
    }
    for (size_t i = 0; i < count; i++) {
        readiness_interest_t *item = &items[i];
        readiness_slot_t *slot = &slots[i];
        if (!slot->file)
            continue;
        if (!readiness_collect_sources(slot, item))
            sources_stable = false;
        if (!slot->source_count && item->events != 0)
            fallback = true;
        link_cap += slot->source_count;
        for (size_t j = 0; j < slot->source_count; j++)
            park_deadline = readiness_min_deadline(
                park_deadline, slot->sources[j].deadline);
    }
    for (size_t i = 0; i < extra_count; i++)
        park_deadline = readiness_min_deadline(
            park_deadline, extra[i].source.deadline);

    ready = readiness_scan(items, slots, count, max_ready);
    readiness_test_hook(READINESS_TEST_AFTER_SAMPLE);
    bool external_ready = readiness_extra_ready(extra, extra_count);
    bool sources_changed = !sources_stable ||
                           readiness_sources_changed(slots, count);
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
    if (link_cap > READINESS_INLINE_LINKS) {
        links = kcalloc(link_cap, sizeof(*links));
        if (!links) {
            ready = -ENOMEM;
            goto out;
        }
    } else if (link_cap) {
        memset(links, 0, link_cap * sizeof(*links));
    }

    proc_wait_token_t token =
        proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, park_deadline);
    if (!token.task) {
        ready = token.prepare_error == PROC_PARK_PREPARE_TIMEOUT_CAPACITY ?
                -EAGAIN : -EINTR;
        goto out;
    }

    size_t linked = 0;
    wait_queue_t *fdtable_waiters =
        local_interests ? fdtable_current_readiness_queue() : NULL;
    if (fdtable_waiters) {
        links[linked].queue = fdtable_waiters;
        if (wait_queue_link(fdtable_waiters, &links[linked].entry,
                            token, local_interests))
            linked++;
    }
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < slots[i].source_count; j++) {
            readiness_source_t source = slots[i].sources[j];
            if (!source.queue)
                continue;
            links[linked].queue = source.queue;
            if (wait_queue_link(source.queue, &links[linked].entry,
                                token, source.key))
                linked++;
        }
    }
    for (size_t i = 0; i < extra_count; i++) {
        readiness_source_t source = extra[i].source;
        if (!source.queue)
            continue;
        links[linked].queue = source.queue;
        if (wait_queue_link(source.queue, &links[linked].entry,
                            token, source.key))
            linked++;
    }

    readiness_test_hook(READINESS_TEST_AFTER_ATTACH);
    ready = readiness_scan(items, slots, count, max_ready);
    external_ready = readiness_extra_ready(extra, extra_count);
    sources_changed = readiness_sources_changed(slots, count);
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

    for (size_t i = 0; i < linked; i++)
        wait_queue_unlink(links[i].queue, &links[i].entry);
    proc_park_finish(token);

    /* Retained watches can reuse their pinned files on a readiness wake.
     * Recollect sources for edge generations and let the adapter rebuild
     * when its watch set changed or no file is ready. Local descriptors are
     * looked up again so a concurrent close or dup is reflected on retry. */
    if (requery && !readiness_extra_ready(extra, extra_count)) {
        bool stable = true;
        for (size_t i = 0; i < count; i++)
            if (readiness_uses_generation(&items[i]) &&
                !readiness_collect_sources(&slots[i], &items[i]))
                stable = false;
        if (stable) {
            int result = readiness_scan(items, slots, count, max_ready);
            if (result > 0 && !readiness_extra_ready(extra, extra_count))
                ready = result;
        }
    }
out:
    for (size_t i = 0; i < count; i++)
        if (slots[i].file && !(items[i].flags & READINESS_F_GLOBAL_FD))
            vfs_put_file(slots[i].file);
    if (links != small_links)
        kfree(links);
    if (slots != small_slots)
        kfree(slots);
    return ready;
}

int readiness_wait_once(readiness_interest_t *items, size_t count,
                        const readiness_extra_t *extra, size_t extra_count,
                        size_t max_ready, uint64_t deadline,
                        bool has_deadline)
{
    if ((!items && count) || (!extra && extra_count))
        return -EINVAL;
    if (count > (size_t)MAX_FILES * 3)
        return -EINVAL;

    if (!count && extra_count == 1)
        return readiness_wait_extra_once(extra, deadline, has_deadline);
    return readiness_wait_files_once(items, count, extra, extra_count,
                                    max_ready, deadline, has_deadline);
}
