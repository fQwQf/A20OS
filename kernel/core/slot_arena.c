#include "core/slot_arena.h"
#include "core/errno.h"
#include "core/string.h"

#define SLOT_ARENA_INITIAL_DIR 16U

static size_t arena_align8(size_t value)
{
    return (value + 7U) & ~(size_t)7U;
}

static uint32_t arena_chunk_words(uint32_t chunk_slots)
{
    return (chunk_slots + 63U) / 64U;
}

static uint64_t *arena_chunk_bitmap(const struct slot_arena *arena, void *chunk)
{
    return (uint64_t *)((uint8_t *)chunk + arena_align8(arena->chunk_payload));
}

static uint32_t arena_max_chunks(const struct slot_arena *arena)
{
    return (arena->hard_cap + arena->chunk_slots - 1U) / arena->chunk_slots;
}

static bool arena_bit_test(const uint64_t *bits, uint32_t bit)
{
    return (bits[bit / 64U] & (1ULL << (bit % 64U))) != 0;
}

static void arena_bit_set(uint64_t *bits, uint32_t bit)
{
    bits[bit / 64U] |= (1ULL << (bit % 64U));
}

static void arena_bit_clear(uint64_t *bits, uint32_t bit)
{
    bits[bit / 64U] &= ~(1ULL << (bit % 64U));
}

static bool arena_chunk_empty(const struct slot_arena *arena, void *chunk)
{
    const uint64_t *bits = arena_chunk_bitmap(arena, chunk);
    for (uint32_t i = 0; i < arena->chunk_words; i++) {
        if (bits[i] != 0)
            return false;
    }
    return true;
}

static int arena_grow_capacity(struct slot_arena *arena, uint32_t need)
{
    if (need <= arena->capacity)
        return 0;
    if (need > arena->hard_cap)
        return -ENOSPC;

    uint32_t capacity = arena->capacity ? arena->capacity : arena->chunk_slots;
    while (capacity < need) {
        uint32_t next = capacity > arena->hard_cap / 2U
                            ? arena->hard_cap
                            : capacity * 2U;
        if (next <= capacity)
            return -ENOSPC;
        capacity = next;
    }
    arena->capacity = capacity;
    return 0;
}

static int arena_ensure_dir(struct slot_arena *arena, uint32_t chunk_index)
{
    if (chunk_index < arena->chunk_dir_cap)
        return 0;

    uint32_t cap = arena->chunk_dir_cap ? arena->chunk_dir_cap
                                        : SLOT_ARENA_INITIAL_DIR;
    while (cap <= chunk_index)
        cap *= 2U;
    uint32_t max_chunks = arena_max_chunks(arena);
    if (cap > max_chunks)
        cap = max_chunks;
    if (cap <= chunk_index)
        return -ENOSPC;
    if (cap <= arena->chunk_dir_cap)
        return 0;

    void **dir = arena->alloc((size_t)cap * sizeof(*dir), arena->ctx);
    if (!dir)
        return -ENOMEM;
    memset(dir, 0, (size_t)cap * sizeof(*dir));
    if (arena->chunks) {
        memcpy(dir, arena->chunks,
               (size_t)arena->chunk_dir_cap * sizeof(*dir));
        arena->free(arena->chunks, arena->ctx);
    }
    arena->chunks = dir;
    arena->chunk_dir_cap = cap;
    return 0;
}

static void *arena_chunk_get(struct slot_arena *arena, uint32_t chunk_index,
                             bool create)
{
    uint32_t idx = chunk_index;
    if (idx >= arena_max_chunks(arena))
        return NULL;
    if (create) {
        int r = arena_ensure_dir(arena, idx);
        if (r < 0)
            return NULL;
    } else if (idx >= arena->chunk_dir_cap) {
        return NULL;
    }
    if (!arena->chunks[idx]) {
        if (!create)
            return NULL;
        void *chunk = arena->alloc(arena->chunk_stride, arena->ctx);
        if (!chunk)
            return NULL;
        memset(chunk, 0, arena->chunk_stride);
        arena->chunks[idx] = chunk;
    }
    return arena->chunks[idx];
}

int slot_arena_init(struct slot_arena *arena, uint32_t chunk_slots,
                    size_t chunk_payload, uint32_t quota, uint32_t hard_cap,
                    slot_arena_alloc_fn alloc, slot_arena_free_fn free,
                    void *ctx)
{
    if (!arena || !alloc || !free)
        return -EINVAL;
    if (chunk_slots == 0 || (chunk_slots & (chunk_slots - 1U)) != 0)
        return -EINVAL;
    if (chunk_payload == 0 || quota > hard_cap || hard_cap == 0)
        return -EINVAL;

    memset(arena, 0, sizeof(*arena));
    arena->chunk_slots = chunk_slots;
    arena->chunk_shift = 0;
    while ((1U << arena->chunk_shift) < chunk_slots)
        arena->chunk_shift++;
    arena->chunk_words = arena_chunk_words(chunk_slots);
    arena->chunk_payload = arena_align8(chunk_payload);
    arena->chunk_stride = arena->chunk_payload +
                          (size_t)arena->chunk_words * sizeof(uint64_t);
    arena->capacity = chunk_slots < hard_cap ? chunk_slots : hard_cap;
    arena->quota = quota;
    arena->hard_cap = hard_cap;
    arena->keep_chunks = (arena->capacity + chunk_slots - 1U) / chunk_slots;
    arena->alloc = alloc;
    arena->free = free;
    arena->ctx = ctx;
    return 0;
}

int slot_arena_prime(struct slot_arena *arena)
{
    if (!arena)
        return -EINVAL;
    return arena_chunk_get(arena, 0, true) ? 0 : -ENOMEM;
}

void slot_arena_destroy(struct slot_arena *arena)
{
    if (!arena)
        return;
    if (arena->chunks) {
        for (uint32_t i = 0; i < arena->chunk_dir_cap; i++) {
            if (arena->chunks[i])
                arena->free(arena->chunks[i], arena->ctx);
        }
        arena->free(arena->chunks, arena->ctx);
    }
    memset(arena, 0, sizeof(*arena));
}

int slot_arena_find_free_from(const struct slot_arena *arena, uint32_t start,
                              uint32_t *out_slot)
{
    if (!arena || !out_slot)
        return -EINVAL;
    uint32_t limit = arena->quota < arena->hard_cap ? arena->quota
                                                    : arena->hard_cap;
    if (start >= limit)
        return -ENOSPC;

    uint32_t chunk_index = start >> arena->chunk_shift;
    uint32_t offset = start & (arena->chunk_slots - 1U);
    while (chunk_index < (limit + arena->chunk_slots - 1U) /
                             arena->chunk_slots) {
        uint32_t chunk_base = chunk_index << arena->chunk_shift;
        if (chunk_index >= arena->chunk_dir_cap || !arena->chunks ||
            !arena->chunks[chunk_index]) {
            *out_slot = chunk_base < start ? start : chunk_base;
            if (*out_slot < limit)
                return 0;
            return -ENOSPC;
        }
        const uint64_t *bits =
            arena_chunk_bitmap(arena, arena->chunks[chunk_index]);
        uint32_t chunk_end = chunk_base + arena->chunk_slots;
        uint32_t end = chunk_end < limit ? chunk_end : limit;
        uint32_t rel_end = end - chunk_base;
        for (uint32_t word = offset / 64U; word * 64U < rel_end; word++) {
            uint64_t free_bits = ~bits[word];
            uint32_t bit_start = 0;
            if (word * 64U < offset)
                bit_start = offset - word * 64U;
            free_bits &= ~((1ULL << bit_start) - 1ULL);
            uint32_t word_abs = chunk_base + word * 64U;
            if (word_abs + 64U > end) {
                uint32_t keep = end - word_abs;
                free_bits &= (1ULL << keep) - 1ULL;
            }
            if (free_bits) {
                uint32_t bit = 0;
                while (((free_bits >> bit) & 1ULL) == 0)
                    bit++;
                uint32_t slot = word_abs + bit;
                if (slot < limit) {
                    *out_slot = slot;
                    return 0;
                }
            }
        }
        chunk_index++;
        offset = 0;
    }
    return -ENOSPC;
}

int slot_arena_alloc_from(struct slot_arena *arena, uint32_t start,
                          uint32_t *out_slot)
{
    if (!arena || !out_slot)
        return -EINVAL;
    uint32_t limit = arena->quota < arena->hard_cap ? arena->quota
                                                    : arena->hard_cap;
    if (start >= limit)
        return -ENOSPC;

    for (uint32_t slot = start; slot < limit;) {
        uint32_t chunk_index = slot >> arena->chunk_shift;
        uint32_t chunk_base = chunk_index << arena->chunk_shift;
        uint32_t offset = slot - chunk_base;
        uint32_t chunk_end = chunk_base + arena->chunk_slots;
        uint32_t end = chunk_end < limit ? chunk_end : limit;

        int r = arena_grow_capacity(arena, end);
        if (r < 0)
            return r;
        void *chunk = arena_chunk_get(arena, chunk_index, true);
        if (!chunk)
            return -ENOMEM;
        uint64_t *bits = arena_chunk_bitmap(arena, chunk);
        for (uint32_t word = offset / 64U; word * 64U + chunk_base < end;
             word++) {
            uint64_t free_bits = ~bits[word];
            uint32_t bit_start = 0;
            if (word * 64U < offset)
                bit_start = offset - word * 64U;
            free_bits &= ~((1ULL << bit_start) - 1ULL);
            uint32_t word_abs = chunk_base + word * 64U;
            if (word_abs + 64U > end) {
                uint32_t keep = end - word_abs;
                free_bits &= (1ULL << keep) - 1ULL;
            }
            if (free_bits) {
                uint32_t bit = 0;
                while (((free_bits >> bit) & 1ULL) == 0)
                    bit++;
                uint32_t found = word_abs + bit;
                if (found < limit) {
                    arena_bit_set(bits, found - chunk_base);
                    arena->used++;
                    arena->hint = found + 1U;
                    *out_slot = found;
                    return 0;
                }
            }
        }
        slot = chunk_end;
    }
    return -ENOSPC;
}

int slot_arena_reserve_at(struct slot_arena *arena, uint32_t slot)
{
    if (!arena || slot >= arena->hard_cap)
        return -EINVAL;
    int r = arena_grow_capacity(arena, slot + 1U);
    if (r < 0)
        return r;
    uint32_t chunk_index = slot >> arena->chunk_shift;
    void *chunk = arena_chunk_get(arena, chunk_index, true);
    if (!chunk)
        return -ENOMEM;
    uint64_t *bits = arena_chunk_bitmap(arena, chunk);
    uint32_t offset = slot & (arena->chunk_slots - 1U);
    if (arena_bit_test(bits, offset))
        return -EEXIST;
    arena_bit_set(bits, offset);
    arena->used++;
    /* Advancing only when the reserved slot was the hint keeps ordinary
     * lowest-free allocation O(1).  A targeted/sparse reservation below or
     * above the hint leaves the hint at the lowest known free position. */
    if (slot == arena->hint)
        arena->hint = slot + 1U;
    return 0;
}

void slot_arena_release(struct slot_arena *arena, uint32_t slot)
{
    if (!arena || slot >= arena->hard_cap)
        return;
    uint32_t chunk_index = slot >> arena->chunk_shift;
    if (chunk_index >= arena->chunk_dir_cap || !arena->chunks ||
        !arena->chunks[chunk_index])
        return;
    void *chunk = arena->chunks[chunk_index];
    uint64_t *bits = arena_chunk_bitmap(arena, chunk);
    uint32_t offset = slot & (arena->chunk_slots - 1U);
    if (!arena_bit_test(bits, offset))
        return;
    arena_bit_clear(bits, offset);
    arena->used--;
    if (slot < arena->hint)
        arena->hint = slot;
    if (arena_chunk_empty(arena, chunk) && chunk_index >= arena->keep_chunks) {
        arena->free(chunk, arena->ctx);
        arena->chunks[chunk_index] = NULL;
    }
}

bool slot_arena_is_used(const struct slot_arena *arena, uint32_t slot)
{
    if (!arena || slot >= arena->hard_cap)
        return false;
    uint32_t chunk_index = slot >> arena->chunk_shift;
    if (chunk_index >= arena->chunk_dir_cap || !arena->chunks ||
        !arena->chunks[chunk_index])
        return false;
    const uint64_t *bits =
        arena_chunk_bitmap(arena, arena->chunks[chunk_index]);
    return arena_bit_test(bits, slot & (arena->chunk_slots - 1U));
}

void *slot_arena_slot_payload(const struct slot_arena *arena, uint32_t slot)
{
    if (!arena || slot >= arena->hard_cap)
        return NULL;
    uint32_t chunk_index = slot >> arena->chunk_shift;
    if (chunk_index >= arena->chunk_dir_cap || !arena->chunks ||
        !arena->chunks[chunk_index])
        return NULL;
    return arena->chunks[chunk_index];
}

bool slot_arena_next_used(const struct slot_arena *arena, uint32_t *cursor,
                          uint32_t *out_slot)
{
    if (!arena || !cursor || !out_slot || arena->used == 0)
        return false;
    uint32_t slot = *cursor;
    uint32_t limit = arena->capacity < arena->hard_cap ? arena->capacity
                                                       : arena->hard_cap;
    while (slot < limit) {
        uint32_t chunk_index = slot >> arena->chunk_shift;
        uint32_t chunk_base = chunk_index << arena->chunk_shift;
        uint32_t offset = slot - chunk_base;
        if (chunk_index >= arena->chunk_dir_cap || !arena->chunks ||
            !arena->chunks[chunk_index]) {
            slot = chunk_base + arena->chunk_slots;
            continue;
        }
        const uint64_t *bits =
            arena_chunk_bitmap(arena, arena->chunks[chunk_index]);
        uint32_t chunk_end = chunk_base + arena->chunk_slots;
        uint32_t end = chunk_end < limit ? chunk_end : limit;
        for (uint32_t word = offset / 64U; word * 64U + chunk_base < end;
             word++) {
            uint64_t used = bits[word];
            uint32_t bit_start = 0;
            if (word * 64U < offset)
                bit_start = offset - word * 64U;
            used &= ~((1ULL << bit_start) - 1ULL);
            uint32_t word_abs = chunk_base + word * 64U;
            if (word_abs + 64U > end) {
                uint32_t keep = end - word_abs;
                used &= (1ULL << keep) - 1ULL;
            }
            if (used) {
                uint32_t bit = 0;
                while (((used >> bit) & 1ULL) == 0)
                    bit++;
                uint32_t found = word_abs + bit;
                if (found < limit) {
                    *out_slot = found;
                    *cursor = found + 1U;
                    return true;
                }
            }
        }
        slot = chunk_end;
    }
    return false;
}

uint32_t slot_arena_capacity(const struct slot_arena *arena)
{
    return arena ? arena->capacity : 0;
}

uint32_t slot_arena_used(const struct slot_arena *arena)
{
    return arena ? arena->used : 0;
}

uint32_t slot_arena_quota(const struct slot_arena *arena)
{
    return arena ? arena->quota : 0;
}

uint32_t slot_arena_hint(const struct slot_arena *arena)
{
    return arena ? arena->hint : 0;
}

void slot_arena_refresh_hint(struct slot_arena *arena)
{
    if (!arena)
        return;
    uint32_t slot = 0;
    if (slot_arena_find_free_from(arena, 0, &slot) == 0)
        arena->hint = slot;
    else
        arena->hint = arena->quota;
}

int slot_arena_set_quota(struct slot_arena *arena, uint32_t quota)
{
    if (!arena || quota > arena->hard_cap)
        return -EINVAL;
    arena->quota = quota;
    if (arena->hint >= quota)
        arena->hint = 0;
    return 0;
}

uint64_t slot_arena_memory_bytes(const struct slot_arena *arena)
{
    if (!arena)
        return 0;
    uint64_t bytes = sizeof(*arena);
    bytes += (uint64_t)arena->chunk_dir_cap * sizeof(void *);
    for (uint32_t i = 0; i < arena->chunk_dir_cap; i++) {
        if (arena->chunks && arena->chunks[i])
            bytes += arena->chunk_stride;
    }
    return bytes;
}
