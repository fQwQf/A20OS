#ifndef A20_CORE_SLOT_ARENA_H
#define A20_CORE_SLOT_ARENA_H

#include "core/types.h"

/*
 * Chunked slot arena shared by the Linux fd table high region and the Native
 * handle table.
 *
 * The arena owns only index allocation: a chunk directory, one used-bitmap
 * per chunk, a free hint and the logical capacity.  Callers own the payload
 * bytes in each chunk and decide what a slot means.  Chunks are allocated on
 * first use, so a logical capacity of a million slots costs one directory
 * pointer and one chunk rather than a million preallocated entries.
 *
 * All functions require the caller to serialize mutations with its own lock.
 * The allocation callbacks must be non-sleeping and must not re-enter the
 * same arena (both call sites already hold an IRQ-saving table lock).
 */

struct slot_arena;

typedef void *(*slot_arena_alloc_fn)(size_t bytes, void *ctx);
typedef void (*slot_arena_free_fn)(void *ptr, void *ctx);

struct slot_arena {
    void              **chunks;       /* chunk directory, payload pointers */
    uint32_t            chunk_dir_cap;
    uint32_t            chunk_slots;  /* power of two */
    uint32_t            chunk_shift;
    uint32_t            chunk_words;  /* bitmap words per chunk */
    size_t              chunk_payload;
    size_t              chunk_stride; /* payload + bitmap, 8-byte aligned */
    uint32_t            capacity;     /* logical high-water mark */
    uint32_t            used;
    uint32_t            hint;
    uint32_t            quota;        /* ordinary allocation limit */
    uint32_t            hard_cap;     /* maximum addressable slot + 1 */
    uint32_t            keep_chunks;  /* initial chunks never freed when empty */
    slot_arena_alloc_fn alloc;
    slot_arena_free_fn  free;
    void               *ctx;
};

/* Returns 0 on success.  chunk_slots must be a power of two; quota and
 * hard_cap bound the addressable slot count.  No chunk storage is allocated
 * here; the first reservation/free-slot search creates it. */
int slot_arena_init(struct slot_arena *arena, uint32_t chunk_slots,
                    size_t chunk_payload, uint32_t quota, uint32_t hard_cap,
                    slot_arena_alloc_fn alloc, slot_arena_free_fn free,
                    void *ctx);

/* Release every chunk and the directory.  The caller must have released all
 * payload-owned references first. */
void slot_arena_destroy(struct slot_arena *arena);

/* Allocate the initial chunk so the advertised initial capacity is usable
 * even when later allocation fails (the handle table's historical contract). */
int slot_arena_prime(struct slot_arena *arena);

/* Reserve the first free slot at or after start and below quota.  Returns 0
 * and writes the slot, -ENOSPC when the quota region is full, or -ENOMEM when
 * the chunk/directory allocation fails. */
int slot_arena_alloc_from(struct slot_arena *arena, uint32_t start,
                          uint32_t *out_slot);

/* Reserve a particular slot.  This may address slots above quota (but below
 * hard_cap), which Native fd inheritance uses for sparse high handle
 * numbers.  Returns -EEXIST when the slot is already used. */
int slot_arena_reserve_at(struct slot_arena *arena, uint32_t slot);

/* Find a free slot without reserving it.  Missing chunks count as free. */
int slot_arena_find_free_from(const struct slot_arena *arena, uint32_t start,
                              uint32_t *out_slot);

void slot_arena_release(struct slot_arena *arena, uint32_t slot);
bool slot_arena_is_used(const struct slot_arena *arena, uint32_t slot);

/* Payload pointer for a slot, or NULL when the slot has no chunk or is out of
 * range.  The payload has chunk_payload bytes followed by the chunk bitmap. */
void *slot_arena_slot_payload(const struct slot_arena *arena, uint32_t slot);

/* Iterate used slots.  Set *cursor to 0 before the first call; on success the
 * cursor is advanced past the returned slot. */
bool slot_arena_next_used(const struct slot_arena *arena, uint32_t *cursor,
                          uint32_t *out_slot);

uint32_t slot_arena_capacity(const struct slot_arena *arena);
uint32_t slot_arena_used(const struct slot_arena *arena);
uint32_t slot_arena_quota(const struct slot_arena *arena);
uint32_t slot_arena_hint(const struct slot_arena *arena);
/* Reset the hint to the lowest free slot below quota (or quota when full).
 * The Linux fd namespace uses this to retain lowest-free allocation after a
 * sparse high descriptor is closed. */
void slot_arena_refresh_hint(struct slot_arena *arena);
int slot_arena_set_quota(struct slot_arena *arena, uint32_t quota);
uint64_t slot_arena_memory_bytes(const struct slot_arena *arena);

#endif /* A20_CORE_SLOT_ARENA_H */
