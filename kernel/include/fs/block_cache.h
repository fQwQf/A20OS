#ifndef _BLOCK_CACHE_H
#define _BLOCK_CACHE_H

#include "core/types.h"
#include "core/lock.h"
#include "core/sync.h"
#include "drivers/block/block_dev.h"

#define BCACHE_BLOCK_SIZE   512
#define BCACHE_MAX_BLOCKS   1024
#define BCACHE_HASH_BUCKETS 1024
#define PCACHE_PAGE_SIZE    4096
/* Per-cache payload target: total RAM / 32 frames, capped at 16384 slots
 * (64 MiB of payload), with the historical 2000-slot floor. On smaller RAM
 * the floor may exceed RAM/32. Payload frames stay lazy; descriptors and
 * additional caches are outside this per-cache payload target. */
#define PCACHE_MIN_PAGES    2000
#define PCACHE_MAX_PAGES    16384
#define PCACHE_TARGET_FRAME_DIVISOR 32
#define PCACHE_HASH_BUCKETS 4096
#define PCACHE_FILL_LOCKS   64
#ifdef CONFIG_64BIT
#define BCACHE_READ_BATCH_MAX_PAGES 128
#else
#define BCACHE_READ_BATCH_MAX_PAGES 32
#endif
/* Per-hash-group spinlocks for both the 512-byte and 4 KiB pools.  A warm hit
 * only takes its bucket lock, never bc->lock, so concurrent metadata lookups
 * in different buckets do not serialize on the mount-wide lock. */
#define BCACHE_BUCKET_LOCKS 256

typedef struct bcache_entry {
    uint64_t    lba;
    int         dirty;
    uint64_t    dirty_gen;
    int         ref;
    int         valid;
    /* Second-chance reference, set on hit under the bucket lock and cleared
     * by eviction, so hits need not mutate the global LRU. */
    unsigned char accessed;
    char        data[BCACHE_BLOCK_SIZE];
    struct bcache_entry *prev, *next;
    struct bcache_entry *hnext;
} bcache_entry_t;

typedef struct pcache_entry {
    uint64_t page_no;
    int      dirty;
    uint64_t dirty_gen;
    int      ref;
    int      valid;
    unsigned char accessed;
    /* Journal hold: this page's contents are covered by a filesystem
     * transaction that has not been committed yet, so no generic sync may
     * write it to its home location.  It is also pinned against eviction,
     * because its only copy of the new metadata lives in this cache. */
    int      held;
    /* Slot-owned order-0 frame, allocated on first fill and freed at destroy. */
    char    *data;
    struct pcache_entry *prev, *next;
    struct pcache_entry *hnext;
} pcache_entry_t;

/* Dirty-page index; all fields and bitmap words are protected by bc->lock. */
typedef struct pcache_dirty_set {
    size_t count;
    pcache_entry_t *pool;
    size_t pool_count;
    uint64_t *words;
} pcache_dirty_set_t;
#if __SIZEOF_POINTER__ == 8
_Static_assert(sizeof(pcache_dirty_set_t) == 32,
               "LP64 page dirty-set layout changed");
#elif __SIZEOF_POINTER__ == 4
_Static_assert(sizeof(pcache_dirty_set_t) == 16,
               "ILP32 page dirty-set layout changed");
#endif

/* The page pool contains compact descriptors only (72 bytes LP64, 56 bytes
 * ILP32). Payload pages are separate order-0 frames allocated on first fill. */
#if __SIZEOF_POINTER__ == 8
_Static_assert(sizeof(pcache_entry_t) == 72,
               "LP64 block page-cache descriptor layout changed");
#elif __SIZEOF_POINTER__ == 4
_Static_assert(sizeof(pcache_entry_t) == 56,
               "ILP32 block page-cache descriptor layout changed");
#endif

typedef struct bcache {
    block_dev_t     *dev;
    /* The filesystem this cache belongs to (ext4_sb_info_t * for an ext4
     * mount).  Untyped on purpose: the block cache is shared by every
     * filesystem, but a pre-sync hook needs a way back to its owner. */
    void            *owner;
    bcache_entry_t  *pool;
    pcache_entry_t  *page_pool;
    char            *writeback_buffer;
    int              pool_size;
    int              page_pool_size;
    size_t           dirty_blocks;
    pcache_dirty_set_t dirty_pages;
    spinlock_t       lock;
    /* Same-page fills serialize on one shard while unrelated cache misses
     * may issue block I/O concurrently. */
    mutex_t          fill_locks[PCACHE_FILL_LOCKS];
    rw_mutex_t       writeback_lock;
    /* Called before ordinary syncs so the filesystem commits its log first.
     * Journal-owned data flushes and checkpoints bypass this hook. */
    int            (*sync_hook)(struct bcache *);
    /* When a device write fails (after the driver's own retry budget), further
     * flush attempts are suppressed until this tick deadline.  Dirty data
     * stays in cache so reads and in-memory writes keep working while the
     * device is wedged, and flush retries resume after the cooldown. */
    uint64_t         write_quarantine_until;
    bcache_entry_t   lru_head;
    bcache_entry_t   lru_tail;
    pcache_entry_t   page_lru_head;
    pcache_entry_t   page_lru_tail;
    bcache_entry_t  *hash[BCACHE_HASH_BUCKETS];
    pcache_entry_t  *page_hash[PCACHE_HASH_BUCKETS];
    spinlock_t       bucket_locks[BCACHE_BUCKET_LOCKS];
    struct bcache *registry_next;
    bool exclusive;
} bcache_t;

typedef struct bcache_stats {
    size_t caches;
    size_t block_pool_bytes;
    /* Bytes in currently allocated 4 KiB payload frames; excludes descriptors. */
    size_t page_pool_bytes;
    size_t valid_blocks;
    size_t dirty_blocks;
    size_t valid_pages;
    size_t dirty_pages;
} bcache_stats_t;

bcache_t *bcache_create(block_dev_t *dev);
int       bcache_open(block_dev_t *dev, bool exclusive, bcache_t **out);
int       bcache_claim_exclusive(bcache_t *bc);
void      bcache_destroy(bcache_t *bc);

bcache_entry_t *bcache_get(bcache_t *bc, uint64_t lba);
void      bcache_release(bcache_entry_t *e);
void      bcache_mark_dirty(bcache_entry_t *e);
int       bcache_sync_checked(bcache_t *bc);
/* Flush only the dirty 4 KiB pages listed in @page_nos (sorted ascending,
 * deduplicated) plus any dirty 512-byte metadata blocks.  Used by fsync so a
 * single file's flush does not write the whole mount's dirty block cache. */
int       bcache_sync_scoped(bcache_t *bc, const uint64_t *page_nos,
                             size_t count);
/* Flush only the journal-held pages: the checkpoint half of a committed
 * filesystem transaction.  Leaves every other dirty page alone. */
int       bcache_sync_held(bcache_t *bc);
/* Journal-owned flush of ordinary dirty pages, without entering the hook. */
int       bcache_sync_journal_data(bcache_t *bc);
void      bcache_sync(bcache_t *bc);
void      bcache_invalidate(bcache_t *bc, uint64_t lba);
/* Drop one 4 KiB page from the cache.  Used after synchronous unbuffered I/O
 * to a block the cache may hold a now-stale clean image of. */
void      bcache_invalidate_page(bcache_t *bc, uint64_t page_no);

/* Journal hold set.  A held page is skipped by every generic sync and pinned
 * against eviction; bcache_release_holds() makes it flushable again.  Holding
 * a page that is not resident is a no-op: the caller only holds pages it has
 * just written through this cache, so a miss means it was never cached. */
void      bcache_hold_page(bcache_t *bc, uint64_t page_no);
int       bcache_write_held_bytes(bcache_t *bc, uint64_t byte_off,
                                  const void *buf, size_t len);
bool      bcache_page_is_held(bcache_t *bc, uint64_t page_no);
void      bcache_release_holds(bcache_t *bc);
size_t    bcache_held_pages(const bcache_t *bc);
/* Install the pre-sync hook together with the filesystem it belongs to.
 * Pass hook = NULL to remove it; owner is then cleared with it.  The owner is
 * handed to the hook as bc->owner: a hook has no other way back to the private
 * state it must commit, so installing one without its owner cannot be spelled. */
void      bcache_set_sync_hook(bcache_t *bc, int (*hook)(bcache_t *),
                               void *owner);

int bcache_read_bytes(bcache_t *bc, uint64_t byte_off, void *buf, size_t len);
int bcache_read_bytes_batch(bcache_t *bc, uint64_t byte_off, void *buf,
                            size_t len);
int bcache_write_bytes(bcache_t *bc, uint64_t byte_off, const void *buf, size_t len);
void bcache_get_stats(bcache_stats_t *stats);

#endif
