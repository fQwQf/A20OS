#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "fs/ext4_journal.h"
#include "ext4_inode_free_txn.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/block_cache.h"
#include "mm/mm.h"
#include "mm/frame.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/consts.h"
#include "core/defs.h"
#include "core/klog.h"
#include "core/perf.h"
#include "core/timekeeping.h"

static int ext4_persist_state_transition(bcache_t *bc, int transition);

enum {
    EXT4_STATE_BEGIN = 1,
    EXT4_STATE_CLEAN = 2,
    EXT4_STATE_ERROR = 3,
};

/* Every metadata write goes through here.  With a journal mounted the cache
 * write and the transaction record happen under one lock, so new metadata can
 * never reach its home location before the log can reproduce it; without one
 * it is exactly the buffered write it was before.  Data blocks keep using
 * bcache_write_bytes -- ordered mode forces them durable before the metadata
 * that names them, so they never need a log copy. */
int ext4_meta_write(ext4_sb_info_t *sb, uint64_t byte_off, const void *buf,
                    size_t len)
{
    if (!sb) return -EINVAL;
    if (ext4_is_inconsistent(sb)) return -117;
    return ext4_record_status(sb,
        ext4_journal_meta_write(sb, byte_off, buf, len));
}

static int ext4_fixed_meta_write(ext4_sb_info_t *sb, uint64_t byte_off,
                                  const void *buf, size_t len)
{
    return ext4_record_status(sb,
        ext4_journal_fixed_write(sb, byte_off, buf, len));
}

int ext4_record_status(ext4_sb_info_t *sb, int status)
{
    if (status == -117) {
        ext4_mark_inconsistent(sb);
        /* This is deliberately a raw superblock update: ext4_meta_write is
         * already fail-closed for an inconsistent in-memory mount. */
        if (!sb->journal && sb->mount_state_started) {
            /* A transient state write/barrier failure must not strand the
             * quarantine in cache. Retry once, keeping EUCLEAN either way. */
            if (ext4_persist_state_transition(sb->bc, EXT4_STATE_ERROR) < 0)
                (void)ext4_persist_state_transition(sb->bc, EXT4_STATE_ERROR);
        }
    }
    return status;
}

/* The primary superblock always occupies the second 1 KiB of the device, no
 * matter how large the filesystem's blocks are. */
#define EXT4_SB_FREE_BLOCKS_OFF   0x0c
#define EXT4_SB_FREE_INODES_OFF   0x10
#define EXT4_SB_FREE_BLOCKS_HI_OFF 0x158
#define EXT4_SB_CHECKSUM_OFF      0x3fc

static void ext4_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#ifndef CONFIG_EXT4_RUST_EXTENT_TXN
static uint16_t ext4_state_transition(uint16_t state, int transition)
{
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    extern uint16_t a20_ext4_mount_state_begin(uint16_t);
    extern uint16_t a20_ext4_mount_state_clean(uint16_t);
    extern uint16_t a20_ext4_mount_state_error(uint16_t);
    if (transition == EXT4_STATE_BEGIN)
        return a20_ext4_mount_state_begin(state);
    if (transition == EXT4_STATE_CLEAN)
        return a20_ext4_mount_state_clean(state);
    return a20_ext4_mount_state_error(state);
#else
    if (transition == EXT4_STATE_BEGIN)
        return state & (uint16_t)~EXT4_VALID_FS;
    if (transition == EXT4_STATE_CLEAN) {
        if (state & EXT4_ERROR_FS) return state & (uint16_t)~EXT4_VALID_FS;
        return state | EXT4_VALID_FS;
    }
    return (state & (uint16_t)~EXT4_VALID_FS) | EXT4_ERROR_FS;
#endif
}
#endif

/*
 * Options that would change how the journal behaves.  This driver commits
 * metadata in ordered mode with csum_v3 and has no data journal, no
 * async-commit and no fast-commit path, so accepting these would advertise a
 * mode the filesystem does not implement.  Everything else is passed through
 * as before: unknown options are ignored, which is what the callers in this
 * tree rely on.
 */
int ext4_validate_mount_options(const char *opts)
{
    static const char *const rejected[] = {
        "data=journal", "data=writeback", "journal_async_commit",
        "journal_checksum", "barrier=0", "nobarrier", "fast_commit",
        "journal_dev", "journal_path",
    };
    if (!opts)
        return 0;
    for (const char *p = opts; *p; ) {
        while (*p == ',')
            p++;
        const char *end = p;
        while (*end && *end != ',')
            end++;
        size_t len = (size_t)(end - p);
        for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
            size_t option_len = strlen(rejected[i]);
            if ((option_len == len ||
                 (len > option_len && p[option_len] == '=')) &&
                strncmp(p, rejected[i], option_len) == 0) {
                /* The kernel printf has no "%.*s": copy the name out. */
                char name[32];
                size_t n = len < sizeof(name) - 1 ? len : sizeof(name) - 1;
                memcpy(name, p, n);
                name[n] = '\0';
                printf("[EXT4] refusing mount: unsupported option %s\n", name);
                return -EOPNOTSUPP;
            }
        }
        p = end;
    }
    return 0;
}

/* Only an internal inode-backed journal can provide our replay guarantee.
 * A HAS_JOURNAL image with an external device or no source must not silently
 * take the no-journal path, even when the caller requested a writable mount. */
static int ext4_validate_journal_source(const ext4_superblock_t *sb)
{
    if (!(sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL))
        return 0;
    return sb->s_journal_inum && !sb->s_journal_dev ? 0 : -EOPNOTSUPP;
}


static int ext4_state_admit(uint16_t state)
{
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    extern int a20_ext4_mount_state_admit(uint16_t);
    return a20_ext4_mount_state_admit(state) != 0;
#else
    return !(state & EXT4_ERROR_FS) && (state & EXT4_VALID_FS);
#endif
}

/* Dirty because the last session did not finish, as opposed to dirty because
 * this driver caught metadata it could not trust.  Only the former is what a
 * mount-time orphan recovery can resolve. */
static int ext4_state_recoverable(uint16_t state)
{
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    extern int a20_ext4_mount_state_recoverable(uint16_t);
    return a20_ext4_mount_state_recoverable(state) != 0;
#else
    return !(state & EXT4_ERROR_FS) && !(state & EXT4_VALID_FS);
#endif
}

static int ext4_state_io_read(void *context, uint16_t *state)
{
    bcache_t *bc = context;
    uint8_t raw[EXT4_SB_SIZE];
    if (!bc || !state || bcache_read_bytes(bc, EXT4_SB_OFFSET, raw,
                                            sizeof(raw)) < 0)
        return -EIO;
    ext4_superblock_t *sb = (ext4_superblock_t *)raw;
    if (sb->s_magic != EXT4_DISK_MAGIC) return -EIO;
    *state = sb->s_state;
    return 0;
}

static int ext4_state_io_write(void *context, uint16_t state)
{
    bcache_t *bc = context;
    uint8_t raw[EXT4_SB_SIZE];
    if (!bc || bcache_read_bytes(bc, EXT4_SB_OFFSET, raw, sizeof(raw)) < 0)
        return -EIO;
    ext4_superblock_t *sb = (ext4_superblock_t *)raw;
    if (sb->s_magic != EXT4_DISK_MAGIC) return -EIO;
    sb->s_state = state;
    if (sb->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
        ext4_put_le32(raw + EXT4_SB_CHECKSUM_OFF, 0);
        ext4_put_le32(raw + EXT4_SB_CHECKSUM_OFF,
                      ext4_crc32c(0xffffffffU, raw, EXT4_SB_CHECKSUM_OFF));
    }
#ifdef CONFIG_EXT4_MOUNT_STATE_FAIL_BEGIN_WRITE
    if (!(state & EXT4_VALID_FS) && !(state & EXT4_ERROR_FS)) return -EIO;
#endif
    return bcache_write_bytes(bc, EXT4_SB_OFFSET, raw, sizeof(raw));
}

static int ext4_state_io_flush(void *context)
{
    bcache_t *bc = (bcache_t *)context;
    /* A NULL device flush callback explicitly carries no stable-media
     * durability guarantee. A persisted no-journal dirty marker is unsafe
     * without the existing physical-device barrier. */
    if (!bc || !bc->dev || !bc->dev->flush) return -95;
    return bcache_sync_checked(bc);
}

/* The Rust policy owns read -> transition -> write -> checked-flush ordering
 * when selected. The C fallback retains equivalent ordering for C-only builds.
 * Both use only standard ext4 s_state and the existing block-cache IO. */
static int ext4_persist_state_transition(bcache_t *bc, int transition)
{
    if (!bc) return -EINVAL;
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    typedef int (*state_read_fn)(void *, uint16_t *);
    typedef int (*state_write_fn)(void *, uint16_t);
    typedef int (*state_flush_fn)(void *);
    typedef struct { void *context; state_read_fn read_state;
                     state_write_fn write_state; state_flush_fn flush; } state_ops_t;
    extern int a20_ext4_mount_state_transition(const state_ops_t *, int);
    state_ops_t ops = { bc, ext4_state_io_read, ext4_state_io_write,
                        ext4_state_io_flush };
    return a20_ext4_mount_state_transition(&ops, transition);
#else
    uint16_t state;
    int ret = ext4_state_io_read(bc, &state);
    if (ret < 0) return ret;
    uint16_t next = ext4_state_transition(state, transition);
    if (transition == EXT4_STATE_CLEAN && (state & EXT4_ERROR_FS))
        return -117;
    /* Matching cache bytes do not prove a prior barrier succeeded. This
     * includes ERROR: quarantine must survive losing the in-memory mount. */
    if (next == state)
        return ext4_state_io_flush(bc);
    ret = ext4_state_io_write(bc, next);
    if (ret < 0) return ret;
    return ext4_state_io_flush(bc);
#endif
}

static uint32_t ext4_bg_free_blocks(const ext4_group_desc_t *gd);
static uint32_t ext4_bg_free_inodes(const ext4_group_desc_t *gd);

/* ---- 64-bit inode size accessors ----
 * i_size_high sits in the static 128-byte inode area (offset 108) and is
 * already covered by ext4_read_inode()/ext4_write_inode(), so big (>4 GiB)
 * files work without enlarging the inode I/O size. */

/* ---- inode & extent cache helpers ---- */



uint64_t ext4_block_map_cached(ext4_fctx_t *fc, ext4_inode_t *inode,
                                       uint32_t lblk) {
    if (fc->ext_valid && lblk >= fc->ext_start &&
        lblk < fc->ext_start + fc->ext_len)
        return fc->ext_phys + (lblk - fc->ext_start);

    uint64_t phys = ext4_block_map(fc->sb, inode, lblk);

    if (phys && fc->ext_valid &&
        lblk == fc->ext_start + fc->ext_len &&
        phys == fc->ext_phys + fc->ext_len) {
        fc->ext_len++;
    } else if (phys) {
        fc->ext_start = lblk;
        fc->ext_len   = 1;
        fc->ext_phys  = phys;
        fc->ext_valid = 1;
    } else {
        fc->ext_valid = 0;
    }
    return phys;
}

/* ================================================================
 * Vnode lifecycle
 *
 * Ext4 keeps exactly one live vnode per inode through a strong-reference
 * cache (below).  The cache owns one reference per entry; unlink/rmdir
 * and rename-over remove the victim from the cache and mark it unlinked,
 * deferring block/inode reclamation to ext4_release_vn() so that files
 * can be unlinked while still open (standard POSIX/Linux semantics).
 * ================================================================ */

/* ================================================================
 * VNode cache (strong reference, one vnode per inode)
 *
 * Each cached entry owns one vnode reference, so a cached vnode never
 * reaches release().  unlink/rmdir/rename-remove pull the victim out of
 * the cache and mark it unlinked; the cluster/inode data is then freed
 * by ext4_release_vn() once the last reference (e.g. an open fd) drops.
 * Callers must hold sb->metadata_lock; remove transfers the cache-owned
 * reference to the caller, who must vnode_put it after dropping the lock.
 * ================================================================ */

#define EXT4_VCACHE_MAX 65536
#define EXT4_VCACHE_HASH_BITS 16
#define EXT4_VCACHE_HASH_SIZE (1U << EXT4_VCACHE_HASH_BITS)
#define EXT4_VCACHE_HASH_MASK (EXT4_VCACHE_HASH_SIZE - 1)
typedef struct {
    ext4_sb_info_t *sb;
    uint32_t ino;
    vnode_t *vn;
    int hash_next;
    int hash_prev;
    int free_next;
} ext4_vcache_ent_t;

static ext4_vcache_ent_t g_ext4_vcache[EXT4_VCACHE_MAX];
static int g_ext4_vcache_hash[EXT4_VCACHE_HASH_SIZE];
static int g_ext4_vcache_free_list;
static int g_ext4_vcache_initialized;
static int g_ext4_vcache_evict_cursor;
static spinlock_t g_ext4_vcache_lock = SPINLOCK_INIT;

static uint32_t ext4_vcache_hash_key(ext4_sb_info_t *sb, uint32_t ino)
{
    uint64_t p = (uint64_t)(uintptr_t)sb >> 4;
    uint32_t h = (uint32_t)p ^ (uint32_t)(p >> 32) ^ ino;
    h ^= h >> 16;
    h *= 0x7feb352dU;
    h ^= h >> 15;
    return h & EXT4_VCACHE_HASH_MASK;
}

static void ext4_vcache_init_locked(void)
{
    if (g_ext4_vcache_initialized)
        return;
    for (int i = 0; i < EXT4_VCACHE_MAX; i++) {
        g_ext4_vcache[i].hash_next = -1;
        g_ext4_vcache[i].hash_prev = -1;
        g_ext4_vcache[i].free_next = i + 1;
    }
    g_ext4_vcache[EXT4_VCACHE_MAX - 1].free_next = -1;
    for (int i = 0; i < (int)EXT4_VCACHE_HASH_SIZE; i++)
        g_ext4_vcache_hash[i] = -1;
    g_ext4_vcache_free_list = 0;
    g_ext4_vcache_initialized = 1;
}

static void ext4_vcache_link_hash_locked(int slot, uint32_t hash)
{
    ext4_vcache_ent_t *e = &g_ext4_vcache[slot];
    e->hash_next = g_ext4_vcache_hash[hash];
    e->hash_prev = -1;
    if (e->hash_next >= 0)
        g_ext4_vcache[e->hash_next].hash_prev = slot;
    g_ext4_vcache_hash[hash] = slot;
}

static void ext4_vcache_unlink_hash_locked(int slot)
{
    ext4_vcache_ent_t *e = &g_ext4_vcache[slot];
    if (e->hash_prev >= 0)
        g_ext4_vcache[e->hash_prev].hash_next = e->hash_next;
    else
        g_ext4_vcache_hash[ext4_vcache_hash_key(e->sb, e->ino)] =
            e->hash_next;
    if (e->hash_next >= 0)
        g_ext4_vcache[e->hash_next].hash_prev = e->hash_prev;
    e->hash_next = -1;
    e->hash_prev = -1;
}

static void ext4_vcache_free_slot_locked(int slot)
{
    ext4_vcache_ent_t *e = &g_ext4_vcache[slot];
    ext4_vcache_unlink_hash_locked(slot);
    e->sb = NULL;
    e->ino = 0;
    e->vn = NULL;
    e->free_next = g_ext4_vcache_free_list;
    g_ext4_vcache_free_list = slot;
}

vnode_t *ext4_vnode_cache_lookup(ext4_sb_info_t *sb, uint32_t ino) {
    uint64_t flags = spin_lock_irqsave(&g_ext4_vcache_lock);
    ext4_vcache_init_locked();
    uint32_t hash = ext4_vcache_hash_key(sb, ino);
    for (int i = g_ext4_vcache_hash[hash]; i >= 0;
         i = g_ext4_vcache[i].hash_next) {
        if (g_ext4_vcache[i].sb == sb &&
            g_ext4_vcache[i].ino == ino) {
            vnode_t *vn = g_ext4_vcache[i].vn;
            /* Pair the cache lookup with its caller reference while the
             * entry is protected.  Cache pruning can therefore never turn
             * a successful lookup into a stale pointer. */
            vnode_get(vn);
            a20_perf_count(A20_PERF_EXT4_VCACHE_HITS);
            spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);
            return vn;
        }
    }
    a20_perf_count(A20_PERF_EXT4_VCACHE_MISSES);
    spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);
    return NULL;
}

vnode_t *ext4_vnode_cache_insert(ext4_sb_info_t *sb, uint32_t ino, vnode_t *vn) {
    for (int pass = 0; pass < 4; pass++) {
        vnode_t *held[64];
        int held_count = 0;

        uint64_t flags = spin_lock_irqsave(&g_ext4_vcache_lock);
        ext4_vcache_init_locked();
        uint32_t hash = ext4_vcache_hash_key(sb, ino);
        for (int i = g_ext4_vcache_hash[hash]; i >= 0;
             i = g_ext4_vcache[i].hash_next) {
            if (g_ext4_vcache[i].sb == sb && g_ext4_vcache[i].ino == ino) {
                vnode_t *existing = g_ext4_vcache[i].vn;
                vnode_get(existing);
                spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);
                return existing;
            }
        }
        int slot = g_ext4_vcache_free_list;
        if (slot >= 0) {
            g_ext4_vcache_free_list = g_ext4_vcache[slot].free_next;
            vnode_get(vn);
            g_ext4_vcache[slot].sb = sb;
            g_ext4_vcache[slot].ino = ino;
            g_ext4_vcache[slot].vn = vn;
            g_ext4_vcache[slot].free_next = -1;
            ext4_vcache_link_hash_locked(slot, hash);
            a20_perf_count(A20_PERF_EXT4_VCACHE_INSERTS);
            spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);
            return vn;
        }

        if (pass < 3) {
            int start = g_ext4_vcache_evict_cursor;
            if (start < 0 || start >= EXT4_VCACHE_MAX)
                start = 0;
            for (int scanned = 0;
                 scanned < EXT4_VCACHE_MAX && held_count < 64;
                 scanned++) {
                int idx = (start + scanned) % EXT4_VCACHE_MAX;
                vnode_t *ev = g_ext4_vcache[idx].vn;
                if (!ev || vnode_ref_read(ev) != 1)
                    continue;
                ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)ev->fs_data;
                if (!fp ||
                    __atomic_load_n(&fp->unlinked, __ATOMIC_ACQUIRE) != 0 ||
                    __atomic_load_n(&fp->open_count, __ATOMIC_ACQUIRE) != 0)
                    continue;
                held[held_count++] = ev;
                ext4_vcache_free_slot_locked(idx);
                g_ext4_vcache_evict_cursor = (idx + 1) % EXT4_VCACHE_MAX;
            }
            if (held_count == 0)
                g_ext4_vcache_evict_cursor =
                    (start + 64) % EXT4_VCACHE_MAX;
        }
        spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);

        if (held_count == 0)
            break;
        for (int i = 0; i < held_count; i++)
            vnode_put(held[i]);
    }
    a20_perf_count(A20_PERF_EXT4_VCACHE_FULL);
    return NULL;
}

vnode_t *ext4_vnode_cache_remove(ext4_sb_info_t *sb, uint32_t ino) {
    uint64_t flags = spin_lock_irqsave(&g_ext4_vcache_lock);
    ext4_vcache_init_locked();
    uint32_t hash = ext4_vcache_hash_key(sb, ino);
    for (int i = g_ext4_vcache_hash[hash]; i >= 0;
         i = g_ext4_vcache[i].hash_next) {
        if (g_ext4_vcache[i].sb == sb &&
            g_ext4_vcache[i].ino == ino) {
            vnode_t *vn = g_ext4_vcache[i].vn;
            ext4_vcache_free_slot_locked(i);
            spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);
            return vn;
        }
    }
    spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);
    return NULL;
}

void ext4_vnode_cache_prune_all(void)
{
    vnode_t *held[64];
    int held_count;

    /* A child vnode owns a parent reference, so reclaim cache-only leaves in
     * repeated passes.  Releasing one layer can make its parent cache-only on
     * the next pass.  Vnodes with an open file, mapping, path-walk, dcache, or
     * mount reference remain untouched. */
    do {
        held_count = 0;
        uint64_t flags = spin_lock_irqsave(&g_ext4_vcache_lock);
        ext4_vcache_init_locked();
        for (int i = 0; i < EXT4_VCACHE_MAX && held_count < 64; i++) {
            vnode_t *vn = g_ext4_vcache[i].vn;
            if (vn && vnode_ref_read(vn) == 1) {
                held[held_count++] = vn;
                ext4_vcache_free_slot_locked(i);
            }
        }
        spin_unlock_irqrestore(&g_ext4_vcache_lock, flags);

        /* release() can free memory and take the ext4 metadata mutex; never
         * invoke it while holding the short cache spinlock. */
        for (int i = 0; i < held_count; i++)
            vnode_put(held[i]);
    } while (held_count != 0);
}

/* ================================================================
 * Inode I/O
 * ================================================================ */

int ext4_read_inode(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *out) {
    if (ino < 1) return -EINVAL;
    uint32_t g = (ino - 1) / sb->inodes_per_group;
    uint32_t i = (ino - 1) % sb->inodes_per_group;
    if (g >= sb->groups_count) return -EINVAL;
    uint64_t it = (uint64_t)sb->group_descs[g].bg_inode_table_lo;
    uint64_t off = it * sb->block_size + (uint64_t)i * sb->inode_size;
    memset(out, 0, sizeof(*out));
    size_t len = sb->inode_size < sizeof(*out) ? sb->inode_size : sizeof(*out);
    int r = bcache_read_bytes(sb->bc, off, out, len);
    if (r < 0) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 16)
            printf("[EXT4] inode read failed ino=%u group=%u table=%llu offset=%llu rc=%d\n",
                   ino, g, (unsigned long long)it, (unsigned long long)off, r);
    }
    return r < 0 ? -EIO : 0;
}

static int ext4_write_inode_fields(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inp, bool update_times,
                                   bool timestamps_only) {
    if (ino < 1) return -EINVAL;
    uint32_t g = (ino - 1) / sb->inodes_per_group;
    uint32_t i = (ino - 1) % sb->inodes_per_group;
    if (g >= sb->groups_count) return -EINVAL;
    uint64_t it = (uint64_t)sb->group_descs[g].bg_inode_table_lo;
    uint64_t off = it * sb->block_size + (uint64_t)i * sb->inode_size;
    size_t inode_size = sb->inode_size;

    /* Preserve the inode tail, including inline xattrs and extended fields
     * outside this update. Recompute the checksum over the full disk inode. */
    uint8_t *raw = kmalloc(inode_size);
    if (!raw) return -ENOMEM;
    if (inode_size > EXT4_INODE_SIZE_STATIC &&
        bcache_read_bytes(sb->bc, off, raw, inode_size) < 0) {
        kfree(raw);
        return -EIO;
    }
    memcpy(raw, inp, EXT4_INODE_SIZE_STATIC);
    /* The extra inode space has to be declared.  libext2fs derives how much of
     * an inode the checksum covers from i_extra_isize: an inode that leaves it
     * at zero is read back as a 128-byte inode, so e2fsck and debugfs recompute
     * the checksum over a different range and reject every inode the kernel has
     * ever written.  mke2fs stamps the whole extra area on every inode it
     * creates, and a freshly allocated slot is all zeroes, so the driver has to
     * stamp it as well. */
    if (inode_size > EXT4_INODE_SIZE_STATIC) {
        size_t eo = offsetof(ext4_inode_t, i_extra_isize);
        uint16_t extra = raw[eo] | ((uint16_t)raw[eo + 1] << 8);
        if (!extra) {
            timestamps_only = false;
            size_t available = inode_size - EXT4_INODE_SIZE_STATIC;
            extra = available < EXT4_INODE_EXTRA_ISIZE
                        ? (uint16_t)available : EXT4_INODE_EXTRA_ISIZE;
        }
        raw[eo] = (uint8_t)extra;
        raw[eo + 1] = (uint8_t)(extra >> 8);
        inp->i_extra_isize = extra;
        size_t start = offsetof(ext4_inode_t, i_ctime_extra);
        size_t end = offsetof(ext4_inode_t, i_crtime);
        if (update_times && end <= inode_size &&
            end <= (size_t)EXT4_INODE_SIZE_STATIC + extra)
            memcpy(raw + start, (const uint8_t *)inp + start, end - start);
    }
    if (sb->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)
        ext4_inode_checksum_put(sb, ino, raw, inode_size);
    int ret = timestamps_only
        ? ext4_record_status(sb, ext4_journal_time_write(sb, off, raw, inode_size))
        : ext4_fixed_meta_write(sb, off, raw, inode_size);
    kfree(raw);
    return ret < 0 ? -EIO : 0;
}

int ext4_write_inode(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inp)
{
    return ext4_write_inode_fields(sb, ino, inp, false, false);
}

int ext4_write_inode_times(ext4_sb_info_t *sb, uint32_t ino,
                           ext4_inode_t *inp, bool timestamps_only)
{
    return ext4_write_inode_fields(sb, ino, inp, true, timestamps_only);
}

/* ================================================================
 * Bitmap / allocation
 * ================================================================ */

int ext4_writeback_gd(ext4_sb_info_t *sb, uint32_t group) {
    uint64_t off = sb->block_group_desc_table_byte + (uint64_t)group * sb->desc_size;
    if (!ext4_has_metadata_csum(sb)) {
        uint32_t n = sb->desc_size < sizeof(ext4_group_desc_t) ?
                     sb->desc_size : sizeof(ext4_group_desc_t);
        uint8_t raw[sizeof(ext4_group_desc_t)];
        memcpy(raw, &sb->group_descs[group], n);
        ext4_group_desc_checksum_put(sb, group, raw, n);
        int ret = ext4_fixed_meta_write(sb, off, raw, n);
        if (ret < 0) return ret;
        return ext4_superblock_sync_counts(sb);
    }
    /* Every path that changes a bitmap reaches this function immediately
     * afterwards, so refreshing the two bitmap checksums here -- rather than at
     * each of those call sites -- is what keeps them in step with the bitmap
     * bytes the allocator just wrote. */
    uint8_t *bm = (uint8_t *)kmalloc(sb->block_size);
    if (bm) {
        const ext4_group_desc_t *gd = &sb->group_descs[group];
        if (gd->bg_block_bitmap_lo &&
            bcache_read_bytes(sb->bc,
                              (uint64_t)gd->bg_block_bitmap_lo * sb->block_size,
                              bm, sb->block_size) >= 0)
            ext4_block_bitmap_checksum_put(sb, group, bm, sb->block_size);
        else { kfree(bm); return -EIO; }
        size_t inode_bmp_len = sb->inodes_per_group / 8;
        if (gd->bg_inode_bitmap_lo && inode_bmp_len &&
            inode_bmp_len <= sb->block_size &&
            bcache_read_bytes(sb->bc,
                              (uint64_t)gd->bg_inode_bitmap_lo * sb->block_size,
                              bm, inode_bmp_len) >= 0)
            ext4_inode_bitmap_checksum_put(sb, group, bm, inode_bmp_len);
        else { kfree(bm); return -EIO; }
        kfree(bm);
    } else return -ENOMEM;

    /* The checksum covers the bytes the filesystem will read back, so it has to
     * be taken over the on-disk descriptor and not over the in-memory struct:
     * on a 64-byte descriptor the checksum includes the padding past the last
     * field. A legacy 32-byte descriptor is the common prefix, without high
     * halves. Start from disk so reserved fields survive. */
    uint8_t raw[sizeof(ext4_group_desc_t)];
    memset(raw, 0, sizeof(raw));
    if (bcache_read_bytes(sb->bc, off, raw, sb->desc_size) < 0)
        return -EIO;
    if (sb->desc_size >= sizeof(ext4_group_desc_t)) {
        memcpy(raw, &sb->group_descs[group], sizeof(ext4_group_desc_t));
    } else {
        /* The 32-byte format uses precisely the common descriptor prefix. */
        uint8_t legacy[32];
        ext4_group_desc_pack_legacy(&sb->group_descs[group], legacy);
        memcpy(raw, legacy, sizeof(legacy));
    }
    ext4_group_desc_checksum_put(sb, group, raw, sb->desc_size);
    int ret = ext4_fixed_meta_write(sb, off, raw, sb->desc_size);
    if (ret < 0) return ret;
    return ext4_superblock_sync_counts(sb);
}

/* The superblock carries the filesystem-wide totals e2fsck cross-checks
 * against what it recounts in pass 5.  Every allocator update moves a group's
 * descriptor but not the superblock, so without this the two drift apart and
 * e2fsck reports "Free blocks count wrong (N, counted=M)" on an otherwise
 * healthy image.  Recomputing from the descriptors rather than adjusting keeps
 * the totals correct after a crash, where the journal may have replayed some
 * of the transactions that moved them. */
int ext4_superblock_sync_counts(ext4_sb_info_t *sb)
{
    uint8_t raw[EXT4_SB_SIZE];
    if (bcache_read_bytes(sb->bc, EXT4_SB_OFFSET, raw, EXT4_SB_SIZE) < 0)
        return -EIO;

    uint64_t free_blocks = 0, free_inodes = 0;
    for (uint32_t g = 0; g < sb->groups_count; g++) {
        free_blocks += ext4_bg_free_blocks(&sb->group_descs[g]);
        free_inodes += ext4_bg_free_inodes(&sb->group_descs[g]);
    }
    uint32_t fb_lo = (uint32_t)(free_blocks & 0xffffffffU);
    uint32_t fb_hi = (uint32_t)(free_blocks >> 32);
    uint32_t fi_lo = (uint32_t)(free_inodes & 0xffffffffU);
    int wide = (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
    if (raw[EXT4_SB_FREE_BLOCKS_OFF + 0] != (uint8_t)fb_lo ||
        raw[EXT4_SB_FREE_BLOCKS_OFF + 1] != (uint8_t)(fb_lo >> 8) ||
        raw[EXT4_SB_FREE_BLOCKS_OFF + 2] != (uint8_t)(fb_lo >> 16) ||
        raw[EXT4_SB_FREE_BLOCKS_OFF + 3] != (uint8_t)(fb_lo >> 24) ||
        raw[EXT4_SB_FREE_INODES_OFF + 0] != (uint8_t)fi_lo ||
        raw[EXT4_SB_FREE_INODES_OFF + 1] != (uint8_t)(fi_lo >> 8) ||
        raw[EXT4_SB_FREE_INODES_OFF + 2] != (uint8_t)(fi_lo >> 16) ||
        raw[EXT4_SB_FREE_INODES_OFF + 3] != (uint8_t)(fi_lo >> 24) ||
        (wide && (raw[EXT4_SB_FREE_BLOCKS_HI_OFF + 0] != (uint8_t)fb_hi ||
        raw[EXT4_SB_FREE_BLOCKS_HI_OFF + 1] != (uint8_t)(fb_hi >> 8) ||
        raw[EXT4_SB_FREE_BLOCKS_HI_OFF + 2] != (uint8_t)(fb_hi >> 16) ||
        raw[EXT4_SB_FREE_BLOCKS_HI_OFF + 3] != (uint8_t)(fb_hi >> 24)))) {
        ext4_put_le32(raw + EXT4_SB_FREE_BLOCKS_OFF, fb_lo);
        ext4_put_le32(raw + EXT4_SB_FREE_INODES_OFF, fi_lo);
        if (wide) ext4_put_le32(raw + EXT4_SB_FREE_BLOCKS_HI_OFF, fb_hi);
    } else {
        /* Nothing moved: skip the write so a read-only filesystem and an idle
         * allocator cost one block read and no I/O. */
        return 0;
    }

    /* s_checksum covers the first 1020 bytes of the superblock with its own
     * field read as zero; it is seeded with ~0, not with the metadata seed. */
    if (ext4_has_metadata_csum(sb)) {
        ext4_put_le32(raw + EXT4_SB_CHECKSUM_OFF, 0);
        ext4_put_le32(raw + EXT4_SB_CHECKSUM_OFF,
                      ext4_crc32c(0xffffffffU, raw,
                                  EXT4_SB_CHECKSUM_OFF));
    }
    return ext4_fixed_meta_write(sb, EXT4_SB_OFFSET, raw, EXT4_SB_SIZE);
}

int ext4_superblock_set_last_orphan(ext4_sb_info_t *sb, uint32_t ino)
{
    if (!sb || ino > sb->inodes_count)
        return -EINVAL;
    uint8_t raw[EXT4_SB_SIZE];
    if (bcache_read_bytes(sb->bc, EXT4_SB_OFFSET, raw, sizeof(raw)) < 0)
        return -EIO;
    size_t field = offsetof(ext4_superblock_t, s_last_orphan);
    ext4_put_le32(raw + field, ino);
    if (ext4_has_metadata_csum(sb)) {
        ext4_put_le32(raw + EXT4_SB_CHECKSUM_OFF, 0);
        ext4_put_le32(raw + EXT4_SB_CHECKSUM_OFF,
                      ext4_crc32c(0xffffffffU, raw, EXT4_SB_CHECKSUM_OFF));
    }
    return ext4_fixed_meta_write(sb, EXT4_SB_OFFSET, raw, sizeof(raw));
}

/* A directory is counted against the group its inode lives in, not the group
 * its parent lives in, because that is the inode the count protects.  e2fsck
 * recounts them in pass 5 and reports "Directories count wrong for group #0". */
int ext4_account_directory(ext4_sb_info_t *sb, uint32_t ino, int delta)
{
    if (!sb || !ino || ino > sb->inodes_count || (delta != 1 && delta != -1))
        return -EINVAL;
    uint32_t g = (ino - 1) / sb->inodes_per_group;
    if (g >= sb->groups_count) return -EINVAL;
    mutex_lock(&sb->alloc_lock);
    int ret = 0;
    ext4_group_desc_t *gd = &sb->group_descs[g];
    uint32_t used = gd->bg_used_dirs_count_lo;
    if (ext4_is_inconsistent(sb) || (delta < 0 && !used) ||
        (delta > 0 && used == 0xffffU)) {
        ret = -117;
    } else {
        gd->bg_used_dirs_count_lo = (uint16_t)(used + delta);
        ret = ext4_writeback_gd(sb, g);
        if (ret < 0) {
            gd->bg_used_dirs_count_lo = (uint16_t)used;
            if (sb->journal) {
                if (ext4_journal_poison(sb) < 0) ret = -117;
            } else {
                int restore = ext4_writeback_gd(sb, g);
                if (restore < 0) restore = ext4_writeback_gd(sb, g);
                if (restore < 0) ret = -117;
            }
        }
    }
    mutex_unlock(&sb->alloc_lock);
    return ext4_record_status(sb, ret);
}


static int ext4_read_group_descs(ext4_sb_info_t *sb)
{
    memset(sb->group_descs, 0,
           (size_t)sb->groups_count * sizeof(ext4_group_desc_t));
    uint32_t n = sb->desc_size < sizeof(ext4_group_desc_t) ?
                 sb->desc_size : sizeof(ext4_group_desc_t);
    for (uint32_t g = 0; g < sb->groups_count; g++) {
        uint64_t off = sb->block_group_desc_table_byte +
                       (uint64_t)g * sb->desc_size;
        if (bcache_read_bytes(sb->bc, off, &sb->group_descs[g], n) < 0)
            return -EIO;
    }
    return 0;
}

/* A group's free counters are 16 bits wide on disk and cannot exceed
 * blocks_per_group / inodes_per_group respectively -- both of which fit in
 * 16 bits for every layout mke2fs produces, because the on-disk counters
 * themselves are u16.  The high halves in the descriptor are therefore dead
 * on any valid filesystem and are carried through untouched. */
static uint32_t ext4_bg_free_blocks(const ext4_group_desc_t *gd)
{
    return gd->bg_free_blocks_count_lo;
}

static uint32_t ext4_bg_free_inodes(const ext4_group_desc_t *gd)
{
    return gd->bg_free_inodes_count_lo;
}

static void ext4_bg_set_free_blocks(ext4_group_desc_t *gd, uint32_t count)
{
    gd->bg_free_blocks_count_lo = (uint16_t)count;
}

static void ext4_bg_set_free_inodes(ext4_group_desc_t *gd, uint32_t count)
{
    gd->bg_free_inodes_count_lo = (uint16_t)count;
}

int ext4_bitmap_alloc(ext4_sb_info_t *sb, uint64_t bm_blk, uint32_t max,
                      uint32_t start) {
    if (!sb || !max || bm_blk >= sb->blocks_count)
        return -1;
    uint32_t bitmap_bits = sb->block_size * 8;
    if (max > bitmap_bits)
        return -1;
    start %= max;

    uint32_t scanned = 0;
    uint32_t bit = start;
    uint64_t byte_loads = 0;
    while (scanned < max) {
        uint32_t remaining = max - scanned;
        uint64_t byte_off = bm_blk * sb->block_size + bit / 8;
        uint8_t byte = 0;
        if (bcache_read_bytes(sb->bc, byte_off, &byte, sizeof(byte)) < 0)
            return -1;
        byte_loads++;

        /* Preserve the exact cyclic first-fit order, but skip an aligned
         * byte in one operation when all eight candidates are allocated. */
        if ((bit & 7U) == 0 && remaining >= 8 && bit <= max - 8 &&
            byte == 0xff) {
            bit += 8;
            scanned += 8;
            if (bit == max)
                bit = 0;
            continue;
        }

        if (!(byte & (1U << (bit % 8)))) {
            byte |= (uint8_t)(1U << (bit % 8));
            if (ext4_fixed_meta_write(sb, byte_off,
                                   &byte, sizeof(byte)) < 0) {
                /* A failed synchronous cache write leaves its dirty page
                 * available for retry. Restore the old allocation bit before
                 * returning so callers can safely retry the allocation. */
                byte &= (uint8_t)~(1U << (bit % 8));
                if (ext4_fixed_meta_write(sb, byte_off, &byte, sizeof(byte)) < 0) {
                    printf("[EXT4] bitmap allocation rollback failed block=%lu bit=%u\n",
                           (unsigned long)bm_blk, bit);
                    a20_perf_add(A20_PERF_EXT4_BITMAP_PROBES, scanned + 1);
                    a20_perf_add(A20_PERF_EXT4_BITMAP_BYTE_LOADS, byte_loads);
                    return -117;
                }
                a20_perf_add(A20_PERF_EXT4_BITMAP_PROBES, scanned + 1);
                a20_perf_add(A20_PERF_EXT4_BITMAP_BYTE_LOADS, byte_loads);
                return -1;
            }
            a20_perf_add(A20_PERF_EXT4_BITMAP_PROBES, scanned + 1);
            a20_perf_add(A20_PERF_EXT4_BITMAP_BYTE_LOADS, byte_loads);
            return (int)bit;
        }

        bit++;
        scanned++;
        if (bit == max)
            bit = 0;
    }
    a20_perf_add(A20_PERF_EXT4_BITMAP_PROBES, max);
    a20_perf_add(A20_PERF_EXT4_BITMAP_BYTE_LOADS, byte_loads);
    return -1;
}

int ext4_bitmap_free(ext4_sb_info_t *sb, uint64_t bm_blk, uint32_t bit) {
    if (!sb || bm_blk >= sb->blocks_count ||
        bit >= sb->block_size * 8)
        return -EINVAL;
    uint64_t byte_off = bm_blk * sb->block_size + bit / 8;
    uint8_t byte = 0;
    if (bcache_read_bytes(sb->bc, byte_off, &byte, sizeof(byte)) < 0)
        return -EIO;
    if (!(byte & (1U << (bit % 8))))
        return -EINVAL;
    byte &= (uint8_t)~(1U << (bit % 8));
    int r = ext4_fixed_meta_write(sb, byte_off, &byte, sizeof(byte));
    if (r < 0) {
        /* The page-cache retains failed dirty writes. Put the allocation bit
         * back before returning, otherwise orphan retry sees an already-free
         * block and can neither complete nor safely free it again. */
        byte |= (uint8_t)(1U << (bit % 8));
        int restore = ext4_fixed_meta_write(sb, byte_off, &byte, sizeof(byte));
        /* Rewriting this allocation byte is idempotent while alloc_lock is
         * held. A no-journal device may reject one compensation write too;
         * retry it once before declaring the allocation state uncertain.
         * Journal errors use their existing poison/replay path. */
        if (restore < 0 && !sb->journal)
            restore = ext4_fixed_meta_write(sb, byte_off, &byte, sizeof(byte));
        if (restore < 0) {
            printf("[EXT4] bitmap free rollback failed block=%lu bit=%u\n",
                   (unsigned long)bm_blk, bit);
            return -117;
        }
        return -EIO;
    }
    return 0;
}

/* Restore a block's allocation bit after a later group-descriptor write
 * failed. This is used only by the checked no-journal free path to keep a
 * failed orphan cleanup retryable; journaled filesystems use transaction
 * poisoning/replay for crash atomicity. */
static int ext4_bitmap_mark_allocated(ext4_sb_info_t *sb, uint64_t bm_blk,
                                      uint32_t bit)
{
    if (!sb || bm_blk >= sb->blocks_count || bit >= sb->block_size * 8)
        return -EINVAL;
    uint64_t byte_off = bm_blk * sb->block_size + bit / 8;
    uint8_t byte = 0;
    if (bcache_read_bytes(sb->bc, byte_off, &byte, sizeof(byte)) < 0)
        return -EIO;
    byte |= (uint8_t)(1U << (bit % 8));
    return ext4_fixed_meta_write(sb, byte_off, &byte, sizeof(byte));
}

static uint32_t ext4_group_block_count(ext4_sb_info_t *sb, uint32_t group)
{
    uint64_t first = (uint64_t)sb->first_data_block +
                     (uint64_t)group * sb->blocks_per_group;
    if (first >= sb->blocks_count)
        return 0;
    uint64_t remaining = sb->blocks_count - first;
    return remaining < sb->blocks_per_group ? (uint32_t)remaining :
                                              sb->blocks_per_group;
}

static uint32_t ext4_group_inode_count(ext4_sb_info_t *sb, uint32_t group)
{
    uint64_t first = (uint64_t)group * sb->inodes_per_group;
    if (first >= sb->inodes_count)
        return 0;
    uint64_t remaining = sb->inodes_count - first;
    return remaining < sb->inodes_per_group ? (uint32_t)remaining :
                                              sb->inodes_per_group;
}

static void ext4_bitmap_reserve_range(uint8_t *bitmap, uint64_t first,
                                     uint32_t count, uint64_t start,
                                     uint64_t length)
{
    uint64_t lo = start > first ? start : first;
    uint64_t hi = start + length;
    if (hi > first + count) hi = first + count;
    for (uint64_t block = lo; block < hi; block++) {
        uint32_t bit = (uint32_t)(block - first);
        bitmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
    }
}

static int ext4_group_has_backup(uint32_t group, uint32_t ro_features)
{
    if (group <= 1 || !(ro_features & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER))
        return 1;
    const uint32_t bases[] = {3, 5, 7};
    for (size_t i = 0; i < 3; i++) {
        uint32_t value = group;
        while (value % bases[i] == 0) value /= bases[i];
        if (value == 1) return 1;
    }
    return 0;
}

/* With UNINIT set the on-disk bitmap is not authoritative. Materialize all
 * reserved metadata bits (including metadata relocated by FLEX_BG), validate
 * its free count, and clear UNINIT before admitting the first allocation. */
static int ext4_initialize_group_bitmap(ext4_sb_info_t *sb, uint32_t group,
                                         int inodes)
{
    ext4_group_desc_t *gd = &sb->group_descs[group];
    uint16_t flag = inodes ? EXT4_BG_INODE_UNINIT : EXT4_BG_BLOCK_UNINIT;
    if (!(gd->bg_flags & flag)) return 0;
    uint32_t valid = inodes ? ext4_group_inode_count(sb, group) :
                              ext4_group_block_count(sb, group);
    uint8_t *bitmap = kmalloc(sb->block_size);
    if (!bitmap) return -ENOMEM;
    memset(bitmap, 0, sb->block_size);
    if (inodes) {
        if (group == 0) {
            for (uint32_t bit = 0; bit + 1 < sb->first_ino && bit < valid; bit++)
                bitmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
        }
    } else {
        ext4_superblock_t disk;
        if (bcache_read_bytes(sb->bc, 1024, &disk, sizeof(disk)) < 0 ||
            (disk.s_feature_compat & 0x0200U)) { /* sparse_super2 */
            kfree(bitmap); return -EIO;
        }
        uint64_t first = (uint64_t)sb->first_data_block +
                         (uint64_t)group * sb->blocks_per_group;
        if (ext4_group_has_backup(group, sb->s_feature_ro_compat)) {
            uint64_t descriptors = ((uint64_t)sb->groups_count * sb->desc_size +
                                    sb->block_size - 1) / sb->block_size;
            uint64_t reserved = (disk.s_feature_compat & EXT4_FEATURE_COMPAT_RESIZE_INODE) ?
                                    disk.s_reserved_gdt_blocks : 0;
            ext4_bitmap_reserve_range(bitmap, first, valid, first,
                                      1 + descriptors + reserved);
        }
        uint64_t table_blocks = ((uint64_t)sb->inodes_per_group * sb->inode_size +
                                  sb->block_size - 1) / sb->block_size;
        for (uint32_t g = 0; g < sb->groups_count; g++) {
            ext4_group_desc_t *other = &sb->group_descs[g];
            ext4_bitmap_reserve_range(bitmap, first, valid, other->bg_block_bitmap_lo, 1);
            ext4_bitmap_reserve_range(bitmap, first, valid, other->bg_inode_bitmap_lo, 1);
            ext4_bitmap_reserve_range(bitmap, first, valid, other->bg_inode_table_lo, table_blocks);
        }
    }
    uint32_t available = 0;
    for (uint32_t bit = 0; bit < valid; bit++)
        if (!(bitmap[bit / 8] & (1U << (bit % 8)))) available++;
    uint32_t expected = inodes ? ext4_bg_free_inodes(gd) : ext4_bg_free_blocks(gd);
    if (available != expected) {
        kfree(bitmap); ext4_mark_inconsistent(sb); return -117;
    }
    for (uint32_t bit = valid; bit < sb->block_size * 8; bit++)
        bitmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
    uint64_t block = inodes ? gd->bg_inode_bitmap_lo : gd->bg_block_bitmap_lo;
    int ret = ext4_fixed_meta_write(sb, block * sb->block_size, bitmap, sb->block_size);
    kfree(bitmap);
    if (ret < 0) return ret;
    gd->bg_flags &= (uint16_t)~flag;
    ext4_writeback_gd(sb, group);
    return ext4_is_inconsistent(sb) ? -117 : 0;
}

static int ext4_validate_group_counts(ext4_sb_info_t *sb)
{
    for (uint32_t g = 0; g < sb->groups_count; g++) {
        uint32_t blocks = ext4_group_block_count(sb, g);
        uint32_t inodes = ext4_group_inode_count(sb, g);
        uint64_t block_bitmap =
            (uint64_t)sb->group_descs[g].bg_block_bitmap_lo;
        uint64_t inode_bitmap =
            (uint64_t)sb->group_descs[g].bg_inode_bitmap_lo;
        uint64_t inode_table =
            (uint64_t)sb->group_descs[g].bg_inode_table_lo;
        uint64_t inode_table_bytes = (uint64_t)inodes * sb->inode_size;
        uint64_t inode_table_blocks =
            (inode_table_bytes + sb->block_size - 1) / sb->block_size;
        if (!blocks || !inodes ||
            block_bitmap < sb->first_data_block ||
            inode_bitmap < sb->first_data_block ||
            block_bitmap >= sb->blocks_count ||
            inode_bitmap >= sb->blocks_count ||
            inode_table < sb->first_data_block ||
            inode_table >= sb->blocks_count ||
            !inode_table_blocks ||
            inode_table_blocks > sb->blocks_count - inode_table ||
            ext4_bg_free_blocks(&sb->group_descs[g]) > blocks ||
            ext4_bg_free_inodes(&sb->group_descs[g]) > inodes)
            return -EINVAL;
    }
    return 0;
}

/*
 * Reserve a physically contiguous run with one bitmap read/write and one
 * group-descriptor update.  The ordinary single-block allocator is retained
 * for metadata and partial-block writes because those allocations must be
 * zero initialized.  Full-page writeback already owns complete replacement
 * data, so zeroing every block before overwriting it only doubles cache work.
 */
size_t ext4_alloc_blocks_uninitialized(ext4_sb_info_t *sb, size_t wanted,
                                       uint64_t *first_phys)
{
    if (!sb || !first_phys || wanted == 0)
        return 0;
    if (ext4_is_inconsistent(sb)) return 0;
    if (wanted > 256)
        wanted = 256;

    uint8_t *bitmap = (uint8_t *)kmalloc(sb->block_size);
    if (!bitmap)
        return 0;

    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        kfree(bitmap);
        return 0;
    }
    uint64_t group_probes = 0;
    for (uint32_t n = 0; n < sb->groups_count; n++) {
        group_probes++;
        uint32_t g = sb->block_group_rotor + n;
        if (g >= sb->groups_count)
            g -= sb->groups_count;
        uint32_t free_blocks = ext4_bg_free_blocks(&sb->group_descs[g]);
        if (free_blocks == 0)
            continue;
        uint32_t valid = ext4_group_block_count(sb, g);
        if (!valid)
            continue;
        if (ext4_initialize_group_bitmap(sb, g, 0) < 0) {
            mutex_unlock(&sb->alloc_lock);
            kfree(bitmap);
            return 0;
        }
        uint64_t bm = (uint64_t)sb->group_descs[g].bg_block_bitmap_lo;
        if (bcache_read_bytes(sb->bc, bm * sb->block_size, bitmap,
                              sb->block_size) < 0)
            continue;

        uint32_t hint = sb->block_alloc_hints[g] % valid;
        uint32_t scanned = 0;
        uint32_t first = 0;
        size_t run = 0;
        for (uint32_t step = 0; step < valid; step++) {
            uint32_t bit = hint + step;
            if (bit >= valid)
                bit -= valid;
            scanned++;
            if (bitmap[bit / 8] & (1U << (bit % 8)))
                continue;

            first = bit;
            size_t limit = wanted;
            if (limit > free_blocks)
                limit = free_blocks;
            if (limit > valid - first)
                limit = valid - first;
            while (run < limit) {
                uint32_t candidate = first + (uint32_t)run;
                if (bitmap[candidate / 8] &
                    (1U << (candidate % 8)))
                    break;
                run++;
            }
            if (run != 0)
                break;
        }
        a20_perf_add(A20_PERF_EXT4_BITMAP_PROBES, scanned + run);
        a20_perf_add(A20_PERF_EXT4_BITMAP_BYTE_LOADS, sb->block_size);
        if (run == 0)
            continue;

        for (size_t i = 0; i < run; i++) {
            uint32_t bit = first + (uint32_t)i;
            bitmap[bit / 8] |= (uint8_t)(1U << (bit % 8));
        }
        if (ext4_fixed_meta_write(sb, bm * sb->block_size, bitmap,
                               sb->block_size) < 0) {
            mutex_unlock(&sb->alloc_lock);
            kfree(bitmap);
            return 0;
        }

        sb->block_alloc_hints[g] = (first + (uint32_t)run) % valid;
        sb->block_group_rotor = g;
        ext4_bg_set_free_blocks(&sb->group_descs[g],
                                free_blocks - (uint32_t)run);
        ext4_writeback_gd(sb, g);
        *first_phys = (uint64_t)sb->first_data_block +
                      (uint64_t)g * sb->blocks_per_group + first;
        a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
        mutex_unlock(&sb->alloc_lock);
        kfree(bitmap);
        return run;
    }
    a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
    mutex_unlock(&sb->alloc_lock);
    kfree(bitmap);
    return 0;
}

/* Locked core of ext4_alloc_block: the caller must hold alloc_lock and must
 * have rejected an inconsistent mount. The deferred data-block zero write
 * cannot run while the lock is held, so this core never zeroes the block;
 * ext4_alloc_block performs the zeroing write after dropping the lock.
 * Callers that fully overwrite the block themselves (the partial-truncate
 * staged leaf, written before it can be published) safely skip it.
 * Returns the allocated physical block, or 0 on failure. */
static uint64_t ext4_alloc_block_locked(ext4_sb_info_t *sb) {
    uint64_t group_probes = 0;
    for (uint32_t n = 0; n < sb->groups_count; n++) {
        group_probes++;
        uint32_t g = sb->block_group_rotor + n;
        if (g >= sb->groups_count)
            g -= sb->groups_count;
        uint32_t free_blocks = ext4_bg_free_blocks(&sb->group_descs[g]);
        if (free_blocks == 0) continue;
        uint32_t valid = ext4_group_block_count(sb, g);
        if (!valid)
            continue;
        if (ext4_initialize_group_bitmap(sb, g, 0) < 0)
            return 0;
        uint64_t bm = (uint64_t)sb->group_descs[g].bg_block_bitmap_lo;
        int bit = ext4_bitmap_alloc(sb, bm, valid,
                                    sb->block_alloc_hints[g]);
        if (bit == -117) {
            /* The bitmap write and its compensation both failed. Do not
             * continue probing another group and mutate more allocator state. */
            ext4_mark_inconsistent(sb);
            a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
            return 0;
        }
        if (bit < 0) continue;
        sb->block_alloc_hints[g] = ((uint32_t)bit + 1) % valid;
        sb->block_group_rotor = g;
        ext4_bg_set_free_blocks(&sb->group_descs[g], free_blocks - 1);
        ext4_writeback_gd(sb, g);
        if (ext4_is_inconsistent(sb)) {
            a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
            return 0;
        }
        uint64_t phys = (uint64_t)sb->first_data_block +
                        (uint64_t)g * sb->blocks_per_group + bit;
        a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
        return phys;
    }
    a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
    return 0;
}

uint64_t ext4_alloc_block(ext4_sb_info_t *sb) {
    if (!sb || ext4_is_inconsistent(sb)) return 0;
    /* Allocate the zeroing buffer before taking the allocator mutex. */
    char *zero_buf = (char *)kmalloc(sb->block_size);
    if (zero_buf)
        memset(zero_buf, 0, sb->block_size);

    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        if (zero_buf) kfree(zero_buf);
        return 0;
    }
    uint64_t phys = ext4_alloc_block_locked(sb);
    mutex_unlock(&sb->alloc_lock);
    if (phys && zero_buf)
        ext4_meta_write(sb, phys * sb->block_size, zero_buf, sb->block_size);
    if (zero_buf) kfree(zero_buf);
    return phys;
}

static int ext4_free_block_locked(ext4_sb_info_t *sb, uint64_t phys) {
    if (phys < sb->first_data_block || phys >= sb->blocks_count) {
        return -EINVAL;
    }
    uint32_t rel = (uint32_t)(phys - sb->first_data_block);
    uint32_t g = rel / sb->blocks_per_group;
    uint32_t bit = rel % sb->blocks_per_group;
    if (g >= sb->groups_count)
        return -EINVAL;
    uint32_t valid = ext4_group_block_count(sb, g);
    if (bit >= valid)
        return -EINVAL;
    uint64_t bm = (uint64_t)sb->group_descs[g].bg_block_bitmap_lo;
    uint32_t free_blocks = ext4_bg_free_blocks(&sb->group_descs[g]);
    if (free_blocks >= valid)
        return -EINVAL;
    int bitmap_ret = ext4_bitmap_free(sb, bm, bit);
    if (bitmap_ret < 0)
        return bitmap_ret == -117 ? -117 : -EIO;
    if (sb->block_alloc_hints)
        sb->block_alloc_hints[g] = bit;
    ext4_bg_set_free_blocks(&sb->group_descs[g], free_blocks + 1);
    int ret = ext4_writeback_gd(sb, g);
    if (ret < 0) {
        /* ext4_bitmap_free may already have dirtied the bitmap page, and
         * writeback_gd may have reached the descriptor before failing while
         * updating the superblock totals. Put both pieces of cached metadata
         * back into the allocated state so a later orphan retry does not see
         * a double free. A failure to compensate remains an I/O error and the
         * on-disk orphan entry is deliberately retained. */
        ext4_bg_set_free_blocks(&sb->group_descs[g], free_blocks);
        int bit_ret = ext4_bitmap_mark_allocated(sb, bm, bit);
        int desc_ret = ext4_writeback_gd(sb, g);
        if (bit_ret < 0 || desc_ret < 0) {
            printf("[EXT4] failed block-free compensation phys=%lu bit=%d desc=%d\n",
                   (unsigned long)phys, bit_ret, desc_ret);
            return -117;
        }
    }
    return ret;
}

int ext4_free_block(ext4_sb_info_t *sb, uint64_t phys) {
    if (!sb)
        return -EINVAL;
    if (ext4_is_inconsistent(sb)) return -117;
    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        return -117;
    }
    int ret = ext4_free_block_locked(sb, phys);
    if (ret == -117) ext4_mark_inconsistent(sb);
    mutex_unlock(&sb->alloc_lock);
    return ext4_record_status(sb, ret);
}

/* Re-allocate an exact block freed earlier in a checked truncate. The caller
 * holds alloc_lock across the whole truncate, so no allocator can expose the
 * block while the inode still references it or while rollback is in flight. */
static int ext4_reserve_block_locked(ext4_sb_info_t *sb, uint64_t phys)
{
    if (ext4_is_inconsistent(sb)) return -117;
    if (phys < sb->first_data_block || phys >= sb->blocks_count)
        return -EINVAL;
    uint32_t rel = (uint32_t)(phys - sb->first_data_block);
    uint32_t group = rel / sb->blocks_per_group;
    uint32_t bit = rel % sb->blocks_per_group;
    if (group >= sb->groups_count || bit >= ext4_group_block_count(sb, group))
        return -EINVAL;
    uint32_t free_blocks = ext4_bg_free_blocks(&sb->group_descs[group]);
    if (free_blocks == 0)
        return -EIO;
    uint64_t bitmap = sb->group_descs[group].bg_block_bitmap_lo;
    int ret = ext4_bitmap_mark_allocated(sb, bitmap, bit);
    if (ret < 0)
        return ret;
    ext4_bg_set_free_blocks(&sb->group_descs[group], free_blocks - 1);
    ret = ext4_writeback_gd(sb, group);
    if (ret < 0) {
        ext4_bg_set_free_blocks(&sb->group_descs[group], free_blocks);
        int restore_bit = ext4_bitmap_free(sb, bitmap, bit);
        int restore_desc = ext4_writeback_gd(sb, group);
        if (restore_bit < 0 || restore_desc < 0) {
            printf("[EXT4] failed block-reserve compensation phys=%lu bit=%d desc=%d\n",
                   (unsigned long)phys, restore_bit, restore_desc);
            return -117;
        }
    }
    return ret;
}

uint32_t ext4_alloc_inode(ext4_sb_info_t *sb) {
    if (!sb || ext4_is_inconsistent(sb)) return 0;
    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        return 0;
    }
    uint64_t group_probes = 0;
    for (uint32_t n = 0; n < sb->groups_count; n++) {
        group_probes++;
        uint32_t g = sb->inode_group_rotor + n;
        if (g >= sb->groups_count)
            g -= sb->groups_count;
        uint32_t free_inodes = ext4_bg_free_inodes(&sb->group_descs[g]);
        if (free_inodes == 0) continue;
        uint32_t valid = ext4_group_inode_count(sb, g);
        if (!valid)
            continue;
        if (ext4_initialize_group_bitmap(sb, g, 1) < 0) {
            mutex_unlock(&sb->alloc_lock);
            return 0;
        }
        uint64_t bm = (uint64_t)sb->group_descs[g].bg_inode_bitmap_lo;
        int bit = ext4_bitmap_alloc(sb, bm, valid,
                                    sb->inode_alloc_hints[g]);
        if (bit == -117) {
            /* Do not continue allocating after an uncertain bitmap rollback. */
            ext4_mark_inconsistent(sb);
            a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
            mutex_unlock(&sb->alloc_lock);
            return 0;
        }
        if (bit < 0) continue;
        sb->inode_alloc_hints[g] = ((uint32_t)bit + 1) % valid;
        sb->inode_group_rotor = g;
        ext4_bg_set_free_inodes(&sb->group_descs[g], free_inodes - 1);
        /* bg_itable_unused counts the inodes above the last one e2fsck may
         * still consider in use.  Leaving it at the value mke2fs wrote makes
         * e2fsck believe freshly allocated inodes were never initialised, and
         * it then treats the directory entries that reference them as pointing
         * into the unused area. */
        uint32_t unused = valid - (uint32_t)bit - 1;
        if (sb->group_descs[g].bg_itable_unused_lo > unused) {
            sb->group_descs[g].bg_itable_unused_lo = (uint16_t)unused;
        }
        ext4_writeback_gd(sb, g);
        if (ext4_is_inconsistent(sb)) {
            mutex_unlock(&sb->alloc_lock);
            return 0;
        }
        uint32_t ino = g * sb->inodes_per_group + bit + 1;
        a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
        mutex_unlock(&sb->alloc_lock);
        return ino;
    }
    a20_perf_add(A20_PERF_EXT4_GROUP_PROBES, group_probes);
    mutex_unlock(&sb->alloc_lock);
    return 0;
}

typedef struct {
    ext4_sb_info_t *sb;
    uint32_t group;
    uint32_t bit;
    uint32_t old_free_count;
    uint64_t bitmap_block;
} ext4_inode_free_rollback_context_t;

static void ext4_restore_free_inode_count(void *opaque, uint32_t count)
{
    ext4_inode_free_rollback_context_t *ctx = opaque;
    ext4_bg_set_free_inodes(&ctx->sb->group_descs[ctx->group], count);
}

static int ext4_mark_inode_allocated_for_rollback(void *opaque)
{
    ext4_inode_free_rollback_context_t *ctx = opaque;
    return ext4_bitmap_mark_allocated(ctx->sb, ctx->bitmap_block, ctx->bit);
}

static int ext4_write_inode_group_for_rollback(void *opaque)
{
    ext4_inode_free_rollback_context_t *ctx = opaque;
    return ext4_writeback_gd(ctx->sb, ctx->group);
}

static void ext4_poison_inode_free_journal(void *opaque)
{
    ext4_inode_free_rollback_context_t *ctx = opaque;
    (void)ext4_journal_poison(ctx->sb);
}

int ext4_free_inode(ext4_sb_info_t *sb, uint32_t ino) {
    if (ext4_is_inconsistent(sb)) return -117;
    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        return -117;
    }
    if (!ino || ino > sb->inodes_count) {
        mutex_unlock(&sb->alloc_lock);
        return -EINVAL;
    }
    uint32_t g = (ino - 1) / sb->inodes_per_group;
    uint32_t bit = (ino - 1) % sb->inodes_per_group;
    if (g >= sb->groups_count) {
        mutex_unlock(&sb->alloc_lock);
        return -EINVAL;
    }
    uint32_t valid = ext4_group_inode_count(sb, g);
    if (bit >= valid) {
        mutex_unlock(&sb->alloc_lock);
        return -EINVAL;
    }
    uint64_t bm = (uint64_t)sb->group_descs[g].bg_inode_bitmap_lo;
    uint32_t free_inodes = ext4_bg_free_inodes(&sb->group_descs[g]);
    if (free_inodes >= valid) {
        mutex_unlock(&sb->alloc_lock);
        return -EINVAL;
    }
    int bitmap_ret = ext4_bitmap_free(sb, bm, bit);
    if (bitmap_ret < 0) {
        if (bitmap_ret == -117) ext4_mark_inconsistent(sb);
        mutex_unlock(&sb->alloc_lock);
        return bitmap_ret == -117 ? -117 : -EIO;
    }
    /* Do not publish the updated count/rotor until the descriptor is durable.
     * If the descriptor or superblock write fails on a no-journal filesystem,
     * restore the inode allocation bit while alloc_lock still excludes reuse.
     * Journaled filesystems poison the pending transaction and rely on replay. */
    ext4_bg_set_free_inodes(&sb->group_descs[g], free_inodes + 1);
    /* Freeing an inode does not make the following live inode table entries
     * uninitialized. Keep the initialized high-water mark conservatively;
     * increasing unused would require inspecting the entire trailing bitmap. */
    int ret = ext4_writeback_gd(sb, g);
    if (ret < 0) {
        ext4_inode_free_rollback_context_t ctx = {
            .sb = sb, .group = g, .bit = bit,
            .old_free_count = free_inodes, .bitmap_block = bm,
        };
        ext4_inode_free_rollback_ops_t rollback = {
            .context = &ctx,
            .restore_free_inode_count = ext4_restore_free_inode_count,
            .mark_inode_allocated = ext4_mark_inode_allocated_for_rollback,
            .write_group_descriptor = ext4_write_inode_group_for_rollback,
            .poison_journal = ext4_poison_inode_free_journal,
        };
        ret = ext4_inode_free_rollback(&rollback, free_inodes, ret,
                                       sb->journal != NULL);
        if (ret == -117) {
            ext4_mark_inconsistent(sb);
            printf("[EXT4] inode-free compensation failed ino=%u; allocation state uncertain\n",
                   ino);
        }
    } else if (sb->inode_alloc_hints) {
        sb->inode_alloc_hints[g] = bit;
    }
    mutex_unlock(&sb->alloc_lock);
    return ext4_record_status(sb, ret);
}

/* ================================================================
 * Extent tree
 * ================================================================ */

static uint64_t ext4_extent_leaf_search(const ext4_extent_t *ex, int cnt,
                                       uint32_t lblk, uint32_t *blocks) {
    for (int i = 0; i < cnt; i++) {
        uint32_t start = ex[i].ee_block;
        uint16_t len = ex[i].ee_len;
        if (len > 0x8000) len -= 0x8000;
        if (lblk >= start && lblk - start < len) {
            uint32_t offset = lblk - start;
            uint64_t p = (uint64_t)ex[i].ee_start_lo |
                         ((uint64_t)ex[i].ee_start_hi << 32);
            if (blocks)
                *blocks = len - offset;
            return p + offset;
        }
    }
    return 0;
}

/* A block-resident tree can hold far more than the inline root does; mke2fs
 * sizes it as "everything that fits once the 4-byte checksum in the last four
 * bytes is reserved", and e2fsck calls a tree that declares fewer entries than
 * that "could be narrower", so the driver has to agree with it. */
#define EXT_ROOT_MAX EXT4_EXT_ROOT_MAX
#define EXT_PER_BLK(bs) ((((bs) - sizeof(ext4_extent_header_t) - 4) / \
                         sizeof(ext4_extent_t)) > 0xffff ? 0xffffu : \
                        (((bs) - sizeof(ext4_extent_header_t) - 4) / \
                         sizeof(ext4_extent_t)))

/* i_blocks counts 512-byte sectors, so one filesystem block is worth
 * block_size / 512 of them. */
#define EXT4_SECTORS_PER_BLOCK(bs) ((bs) / 512)

/* Write an extent tree block with the checksum its last four bytes carry.
 * The caller has already filled in the header and the entries. */
static int ext4_extent_block_write(ext4_sb_info_t *sb, uint32_t ino,
                                   const ext4_inode_t *inode, uint64_t phys,
                                   void *block)
{
    if (ext4_has_metadata_csum(sb))
        ext4_extent_block_checksum_put(sb, ino, inode->i_generation,
                                       (uint8_t *)block, sb->block_size);
    return ext4_meta_write(sb, phys * sb->block_size, block,
                           sb->block_size) < 0 ? -EIO : 0;
}

static uint32_t ext4_indirect_mapped_blocks(ext4_sb_info_t *sb,
                                            ext4_inode_t *inode)
{
    uint32_t b[15];
    memcpy(b, inode->i_block.i_data.i_block, sizeof(b));
    uint32_t apb = sb->addr_per_block;
    uint32_t total = 0;

    for (int i = 0; i < 12; i++)
        if (b[i]) total++;

    if (b[12]) {
        total++;
        uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
        if (ind) {
            if (bcache_read_bytes(sb->bc, (uint64_t)b[12] * sb->block_size,
                                  ind, sb->block_size) == 0)
                for (uint32_t i = 0; i < apb; i++)
                    if (ind[i]) total++;
            kfree(ind);
        }
    }
    if (b[13]) {
        total++;
        uint32_t *di = (uint32_t *)kmalloc(sb->block_size);
        if (di) {
            if (bcache_read_bytes(sb->bc, (uint64_t)b[13] * sb->block_size,
                                  di, sb->block_size) == 0) {
                for (uint32_t i = 0; i < apb; i++) {
                    if (!di[i]) continue;
                    total++;
                    uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
                    if (!ind) continue;
                    if (bcache_read_bytes(sb->bc,
                                          (uint64_t)di[i] * sb->block_size,
                                          ind, sb->block_size) == 0)
                        for (uint32_t j = 0; j < apb; j++)
                            if (ind[j]) total++;
                    kfree(ind);
                }
            }
            kfree(di);
        }
    }
    return total;
}

/* i_blocks has to agree with the mapping the inode actually holds: e2fsck
 * compares the two and reports "i_blocks is N, should be M" when they differ,
 * and an inode that disagrees about its own block usage is one whose extent
 * tree cannot be reasoned about after a crash.  Rather than bump a counter at
 * each allocation and free site -- where the merge, replace and
 * collect-and-rebuild paths each have their own idea of what was consumed, and
 * any missed free leaves the counter permanently high -- recount the tree that
 * is about to be written out.  The mapping is small enough that this costs a
 * handful of cached block reads. */
void ext4_inode_sync_i_blocks(ext4_sb_info_t *sb, ext4_inode_t *inode)
{
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr;
    memcpy(&hdr, raw, sizeof(hdr));

    uint32_t blocks;
    if (hdr.eh_magic != EXT4_EXT_MAGIC) {
        blocks = ext4_indirect_mapped_blocks(sb, inode);
    } else if (hdr.eh_depth == 0) {
        int n = hdr.eh_entries;
        if (n > EXT_ROOT_MAX) n = EXT_ROOT_MAX;
        ext4_extent_t ext[EXT_ROOT_MAX];
        memcpy(ext, raw + sizeof(hdr), n * sizeof(ext4_extent_t));
        blocks = 0;
        for (int i = 0; i < n; i++) {
            uint16_t len = ext[i].ee_len;
            if (len > 0x8000) len -= 0x8000;
            blocks += len;
        }
    } else {
        int ni = hdr.eh_entries;
        if (ni > EXT_ROOT_MAX) ni = EXT_ROOT_MAX;
        ext4_extent_idx_t idx[EXT_ROOT_MAX];
        memcpy(idx, raw + sizeof(hdr), ni * sizeof(ext4_extent_idx_t));
        blocks = 0;
        for (int i = 0; i < ni; i++) {
            uint64_t lb = (uint64_t)idx[i].ei_leaf_lo |
                          ((uint64_t)idx[i].ei_leaf_hi << 32);
            char *b = (char *)kmalloc(sb->block_size);
            if (!b) continue;
            if (bcache_read_bytes(sb->bc, lb * sb->block_size, b,
                                  sb->block_size) == 0) {
                ext4_extent_header_t lh;
                memcpy(&lh, b, sizeof(lh));
                if (lh.eh_magic == EXT4_EXT_MAGIC) {
                    int n = lh.eh_entries;
                    int epb = (int)EXT_PER_BLK(sb->block_size);
                    if (n > epb) n = epb;
                    ext4_extent_t *ep = (ext4_extent_t *)(b + sizeof(lh));
                    for (int j = 0; j < n; j++) {
                        uint16_t len = ep[j].ee_len;
                        if (len > 0x8000) len -= 0x8000;
                        blocks += len;
                    }
                }
            }
            kfree(b);
        }
        /* Every leaf the root points at is itself a block the inode owns. */
        blocks += (uint32_t)ni;
    }

    uint64_t sectors = (uint64_t)blocks * EXT4_SECTORS_PER_BLOCK(sb->block_size);
    inode->i_blocks_lo = (uint32_t)(sectors & 0xffffffffU);
}

static uint64_t ext4_extent_map(ext4_sb_info_t *sb, ext4_inode_t *inode,
                                uint32_t lblk, uint32_t *blocks) {
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_entries == 0) return 0;

    if (hdr.eh_depth == 0) {
        int n = hdr.eh_entries; if (n > 4) n = 4;
        ext4_extent_t ext[4];
        memcpy(ext, raw + sizeof(hdr), n * sizeof(ext4_extent_t));
        return ext4_extent_leaf_search(ext, n, lblk, blocks);
    }

    ext4_extent_idx_t idx0[4];
    int ni = hdr.eh_entries; if (ni > 4) ni = 4;
    memcpy(idx0, raw + sizeof(hdr), ni * sizeof(ext4_extent_idx_t));
    uint64_t next = 0;
    for (int i = 0; i < ni; i++)
        if (lblk >= idx0[i].ei_block)
            next = (uint64_t)idx0[i].ei_leaf_lo | ((uint64_t)idx0[i].ei_leaf_hi << 32);
    if (!next) return 0;

    for (int d = 1; d <= (int)hdr.eh_depth; d++) {
        char *b = (char *)kmalloc(sb->block_size);
        if (!b) return 0;
        if (bcache_read_bytes(sb->bc, next * sb->block_size, b, sb->block_size) < 0)
            { kfree(b); return 0; }
        ext4_extent_header_t eh; memcpy(&eh, b, sizeof(eh));
        if (eh.eh_magic != EXT4_EXT_MAGIC) { kfree(b); return 0; }
        if (eh.eh_depth == 0) {
            ext4_extent_t *ep = (ext4_extent_t *)(b + sizeof(eh));
            uint64_t r = ext4_extent_leaf_search(ep, eh.eh_entries, lblk, blocks);
            kfree(b); return r;
        }
        ext4_extent_idx_t *ip = (ext4_extent_idx_t *)(b + sizeof(eh));
        next = 0;
        for (int i = 0; i < eh.eh_entries; i++)
            if (lblk >= ip[i].ei_block)
                next = (uint64_t)ip[i].ei_leaf_lo | ((uint64_t)ip[i].ei_leaf_hi << 32);
        kfree(b); if (!next) return 0;
    }
    return 0;
}

/* Insert one initialized block into a sorted leaf. The scratch array has one
 * overflow slot so callers can split a full leaf without dropping mappings. */
static int ext4_extent_insert(ext4_extent_t *ext, unsigned *count,
                               unsigned capacity, uint32_t lblk, uint64_t pb)
{
    unsigned n = *count, at = 0;
    uint64_t end = 0;
    if (n >= capacity || pb > 0xffffffffffffULL) return -ENOSPC;
    for (unsigned i = 0; i < n; i++) {
        uint32_t len = ext[i].ee_len;
        if (len > 0x8000) len -= 0x8000;
        if (!len || (i && ext[i].ee_block < end)) return -EIO;
        end = (uint64_t)ext[i].ee_block + len;
        if (lblk >= ext[i].ee_block && (uint64_t)lblk < end) return -EEXIST;
        if (ext[i].ee_block < lblk) at = i + 1;
    }
    for (unsigned i = n; i > at; i--) ext[i] = ext[i - 1];
    ext[at] = (ext4_extent_t){ .ee_block = lblk, .ee_len = 1,
        .ee_start_hi = (uint16_t)(pb >> 32), .ee_start_lo = (uint32_t)pb };
    n++;
    /* Merge only initialized contiguous runs. 0x8000 is a valid initialized
     * length; values above it encode unwritten extents. */
    for (unsigned i = 1; i < n; ) {
        ext4_extent_t *left = &ext[i - 1], *right = &ext[i];
        uint64_t phys = (uint64_t)left->ee_start_lo |
                        ((uint64_t)left->ee_start_hi << 32);
        uint64_t next = (uint64_t)right->ee_start_lo |
                        ((uint64_t)right->ee_start_hi << 32);
        if (left->ee_len <= 0x8000 && right->ee_len <= 0x8000 &&
            (uint32_t)left->ee_len + right->ee_len <= 0x8000 &&
            (uint64_t)left->ee_block + left->ee_len == right->ee_block &&
            phys + left->ee_len == next) {
            left->ee_len += right->ee_len;
            for (unsigned j = i; j + 1 < n; j++) ext[j] = ext[j + 1];
            n--;
        } else {
            i++;
        }
    }
    *count = n;
    return 0;
}

/* One block insertion touches at most one extent leaf or two indirect
 * blocks, and allocates at most two mapping blocks. Directory publication
 * keeps these preimages until the enlarged inode itself has been written.
 * The caller holds metadata_lock; allocator operations take alloc_lock. */
typedef struct {
    unsigned saved_count, allocated_count;
    struct { uint64_t block; void *before; } saved[2];
    uint64_t allocated[2];
} ext4_grow_txn_t;

static uint64_t ext4_grow_alloc(ext4_sb_info_t *sb, ext4_grow_txn_t *txn)
{
    if (txn && txn->allocated_count == 2) return 0;
    uint64_t block = ext4_alloc_block(sb);
    if (txn && block) txn->allocated[txn->allocated_count++] = block;
    return block;
}

static int ext4_grow_save(ext4_sb_info_t *sb, ext4_grow_txn_t *txn,
                           uint64_t block)
{
    if (!txn) return 0;
    for (unsigned i = 0; i < txn->allocated_count; i++)
        if (txn->allocated[i] == block) return 0;
    for (unsigned i = 0; i < txn->saved_count; i++)
        if (txn->saved[i].block == block) return 0;
    if (txn->saved_count == 2) return -EOPNOTSUPP;
    void *before = kmalloc(sb->block_size);
    if (!before) return -ENOMEM;
    int ret = bcache_read_bytes(sb->bc, block * sb->block_size,
                                 before, sb->block_size);
    if (ret < 0) { kfree(before); return ret; }
    txn->saved[txn->saved_count].block = block;
    txn->saved[txn->saved_count++].before = before;
    return 0;
}

static int ext4_grow_extent_write(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inode, uint64_t block,
                                   void *bytes, ext4_grow_txn_t *txn)
{
    int ret = ext4_grow_save(sb, txn, block);
    return ret < 0 ? ret : ext4_extent_block_write(sb, ino, inode, block, bytes);
}

static int ext4_grow_indirect_write(ext4_sb_info_t *sb, uint64_t block,
                                     void *bytes, ext4_grow_txn_t *txn)
{
    int ret = ext4_grow_save(sb, txn, block);
    return ret < 0 ? ret : ext4_meta_write(sb, block * sb->block_size,
                                          bytes, sb->block_size);
}

static int ext4_extent_grow_inner(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inode,
                                   uint32_t lblk, uint64_t pb,
                                   ext4_grow_txn_t *txn)
{
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    unsigned epb = EXT_PER_BLK(sb->block_size);
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_entries > EXT_ROOT_MAX ||
        hdr.eh_max != EXT_ROOT_MAX) return -EIO;
    if (hdr.eh_depth > 1) return -EOPNOTSUPP;

    if (hdr.eh_depth == 0) {
        ext4_extent_t ext[EXT_ROOT_MAX + 1];
        unsigned n = hdr.eh_entries;
        memcpy(ext, raw + sizeof(hdr), n * sizeof(*ext));
        int r = ext4_extent_insert(ext, &n, EXT_ROOT_MAX + 1, lblk, pb);
        if (r < 0) return r;
        if (n <= EXT_ROOT_MAX) {
            hdr.eh_entries = n;
            memset(raw, 0, sizeof(inode->i_block));
            memcpy(raw, &hdr, sizeof(hdr));
            memcpy(raw + sizeof(hdr), ext, n * sizeof(*ext));
            return 0;
        }
        char *leaf = kcalloc(1, sb->block_size);
        if (!leaf) return -ENOMEM;
        uint64_t block = ext4_grow_alloc(sb, txn);
        if (!block) { kfree(leaf); return -ENOSPC; }
        ext4_extent_header_t lh = { .eh_magic = EXT4_EXT_MAGIC,
            .eh_entries = n, .eh_max = epb, .eh_depth = 0 };
        memcpy(leaf, &lh, sizeof(lh));
        memcpy(leaf + sizeof(lh), ext, n * sizeof(*ext));
        r = ext4_grow_extent_write(sb, ino, inode, block, leaf, txn);
        kfree(leaf);
        if (r < 0) {
            if (!txn) ext4_free_block(sb, block);
            return r;
        }
        ext4_extent_idx_t idx = { .ei_block = ext[0].ee_block,
            .ei_leaf_lo = (uint32_t)block, .ei_leaf_hi = (uint16_t)(block >> 32) };
        hdr.eh_depth = 1;
        hdr.eh_entries = 1;
        memset(raw, 0, sizeof(inode->i_block));
        memcpy(raw, &hdr, sizeof(hdr));
        memcpy(raw + sizeof(hdr), &idx, sizeof(idx));
        return 0;
    }

    unsigned ni = hdr.eh_entries, slot = 0;
    if (!ni) return -EIO;
    ext4_extent_idx_t idx[EXT_ROOT_MAX];
    memcpy(idx, raw + sizeof(hdr), ni * sizeof(*idx));
    for (unsigned i = 1; i < ni; i++) {
        if (idx[i].ei_block <= idx[i - 1].ei_block) return -EIO;
        if (idx[i].ei_block <= lblk) slot = i;
    }
    uint64_t block = (uint64_t)idx[slot].ei_leaf_lo |
                     ((uint64_t)idx[slot].ei_leaf_hi << 32);
    if (block < sb->first_data_block || block >= sb->blocks_count) return -EIO;
    char *leaf = kmalloc(sb->block_size + sizeof(ext4_extent_t));
    if (!leaf) return -ENOMEM;
    int r = bcache_read_bytes(sb->bc, block * sb->block_size, leaf, sb->block_size);
    if (r < 0) { kfree(leaf); return r; }
    ext4_extent_header_t lh;
    memcpy(&lh, leaf, sizeof(lh));
    if (lh.eh_magic != EXT4_EXT_MAGIC || lh.eh_depth != 0 ||
        lh.eh_max != epb || !lh.eh_entries || lh.eh_entries > epb) {
        kfree(leaf); return -EIO;
    }
    ext4_extent_t *ext = (ext4_extent_t *)(leaf + sizeof(lh));
    unsigned n = lh.eh_entries;
    r = ext4_extent_insert(ext, &n, epb + 1, lblk, pb);
    if (r < 0) { kfree(leaf); return r; }
    idx[slot].ei_block = ext[0].ee_block;
    if (n <= epb) {
        lh.eh_entries = n;
        memcpy(leaf, &lh, sizeof(lh));
        r = ext4_grow_extent_write(sb, ino, inode, block, leaf, txn);
    } else if (ni == EXT_ROOT_MAX) {
        r = -ENOSPC;
    } else {
        char *right = kcalloc(1, sb->block_size);
        if (!right) { kfree(leaf); return -ENOMEM; }
        uint64_t new_block = ext4_grow_alloc(sb, txn);
        if (!new_block) { kfree(right); kfree(leaf); return -ENOSPC; }
        unsigned left_count = n / 2;
        ext4_extent_header_t rh = lh;
        rh.eh_entries = n - left_count;
        memcpy(right, &rh, sizeof(rh));
        memcpy(right + sizeof(rh), ext + left_count, rh.eh_entries * sizeof(*ext));
        r = ext4_grow_extent_write(sb, ino, inode, new_block, right, txn);
        if (r == 0) {
            lh.eh_entries = left_count;
            memcpy(leaf, &lh, sizeof(lh));
            r = ext4_grow_extent_write(sb, ino, inode, block, leaf, txn);
        }
        if (r == 0) {
            for (unsigned i = ni; i > slot + 1; i--) idx[i] = idx[i - 1];
            idx[slot + 1] = (ext4_extent_idx_t){
                .ei_block = ext[left_count].ee_block,
                .ei_leaf_lo = (uint32_t)new_block,
                .ei_leaf_hi = (uint16_t)(new_block >> 32) };
            hdr.eh_entries = ++ni;
        } else if (!txn) {
            ext4_free_block(sb, new_block);
        }
        kfree(right);
    }
    if (r == 0) {
        memcpy(raw, &hdr, sizeof(hdr));
        memcpy(raw + sizeof(hdr), idx, ni * sizeof(*idx));
    }
    kfree(leaf);
    return r;
}

int ext4_extent_grow(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode,
                     uint32_t lblk, uint64_t pb)
{
    int r = ext4_extent_grow_inner(sb, ino, inode, lblk, pb, NULL);
    if (r == 0)
        ext4_inode_sync_i_blocks(sb, inode);
    return r;
}

void ext4_extent_truncate(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode) {
    (void)ino;
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr; memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_entries == 0) return;

    if (hdr.eh_depth == 0) {
        int n = hdr.eh_entries; if (n > 4) n = 4;
        ext4_extent_t ext[4];
        memcpy(ext, raw + sizeof(hdr), n * sizeof(ext4_extent_t));
        for (int i = 0; i < n; i++) {
            uint16_t len = ext[i].ee_len; if (len > 0x8000) len -= 0x8000;
            uint64_t s = (uint64_t)ext[i].ee_start_lo | ((uint64_t)ext[i].ee_start_hi << 32);
            for (uint16_t j = 0; j < len; j++) ext4_free_block(sb, s + j);
        }
    } else {
        ext4_extent_idx_t idx[4];
        int ni = hdr.eh_entries; if (ni > 4) ni = 4;
        memcpy(idx, raw + sizeof(hdr), ni * sizeof(ext4_extent_idx_t));
        for (int i = 0; i < ni; i++) {
            uint64_t lb = (uint64_t)idx[i].ei_leaf_lo | ((uint64_t)idx[i].ei_leaf_hi << 32);
            char *b = (char *)kmalloc(sb->block_size);
            if (!b) continue;
            if (bcache_read_bytes(sb->bc, lb * sb->block_size, b, sb->block_size) < 0)
                { kfree(b); continue; }
            ext4_extent_header_t lh; memcpy(&lh, b, sizeof(lh));
            if (lh.eh_magic == EXT4_EXT_MAGIC) {
                ext4_extent_t *ep = (ext4_extent_t *)(b + sizeof(lh));
                for (int j = 0; j < lh.eh_entries; j++) {
                    uint16_t len = ep[j].ee_len; if (len > 0x8000) len -= 0x8000;
                    uint64_t s = (uint64_t)ep[j].ee_start_lo | ((uint64_t)ep[j].ee_start_hi << 32);
                    for (uint16_t k = 0; k < len; k++) ext4_free_block(sb, s + k);
                }
            }
            kfree(b); ext4_free_block(sb, lb);
        }
    }
    ext4_extent_header_t rst; rst.eh_magic = EXT4_EXT_MAGIC;
    rst.eh_entries = 0; rst.eh_max = EXT_ROOT_MAX; rst.eh_depth = 0;
    rst.eh_generation = 0;
    memcpy(raw, &rst, sizeof(rst));
    /* Every block the tree referenced has just been returned to the
     * allocator, so the inode no longer owns any. */
    ext4_inode_sync_i_blocks(sb, inode);
}

/* ---- Partial extent truncate (collect → rebuild) ----
 * ext4_vn_truncate() used to free blocks only for size==0, leaking every
 * block beyond a non-zero EOF.  To reclaim them safely we flatten the whole
 * extent tree (depth 0/1, the shapes this driver itself creates), drop every
 * extent at/after the new logical EOF block, free those physical blocks, and
 * rebuild a fresh tree from the survivors.  Trees deeper than depth 1 are
 * left untouched (blocks preserved, not corrupted) — partial truncate then
 * merely resizes, matching the previous behaviour. */

int ext4_extent_collect(ext4_sb_info_t *sb, const ext4_inode_t *inode,
                               ext4_flatext_t *out, int max) {
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr; memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_entries == 0) return 0;
    int cnt = 0;

    if (hdr.eh_depth == 0) {
        int n = hdr.eh_entries; if (n > 4) n = 4;
        ext4_extent_t ext[4];
        memcpy(ext, raw + sizeof(hdr), n * sizeof(ext4_extent_t));
        for (int i = 0; i < n && cnt < max; i++) {
            uint16_t len = ext[i].ee_len; if (len > 0x8000) len -= 0x8000;
            out[cnt].start = ext[i].ee_block;
            out[cnt].len   = len;
            out[cnt].phys  = (uint64_t)ext[i].ee_start_lo |
                             ((uint64_t)ext[i].ee_start_hi << 32);
            cnt++;
        }
        return cnt;
    }

    ext4_extent_idx_t idx[4];
    int ni = hdr.eh_entries; if (ni > 4) ni = 4;
    memcpy(idx, raw + sizeof(hdr), ni * sizeof(ext4_extent_idx_t));
    for (int i = 0; i < ni; i++) {
        uint64_t lb = (uint64_t)idx[i].ei_leaf_lo | ((uint64_t)idx[i].ei_leaf_hi << 32);
        char *b = (char *)kmalloc(sb->block_size);
        if (!b) break;
        if (bcache_read_bytes(sb->bc, lb * sb->block_size, b, sb->block_size) < 0)
            { kfree(b); break; }
        ext4_extent_header_t lh; memcpy(&lh, b, sizeof(lh));
        if (lh.eh_magic == EXT4_EXT_MAGIC) {
            ext4_extent_t *ep = (ext4_extent_t *)(b + sizeof(lh));
            for (int j = 0; j < lh.eh_entries && cnt < max; j++) {
                uint16_t len = ep[j].ee_len; if (len > 0x8000) len -= 0x8000;
                out[cnt].start = ep[j].ee_block;
                out[cnt].len   = len;
                out[cnt].phys  = (uint64_t)ep[j].ee_start_lo |
                                 ((uint64_t)ep[j].ee_start_hi << 32);
                cnt++;
            }
        }
        kfree(b);
    }
    return cnt;
}

/* Drop old depth-0/1 extent tree blocks (leaf + index blocks). */
void ext4_extent_free_tree(ext4_sb_info_t *sb, const ext4_inode_t *inode) {
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr; memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_entries == 0) return;

    if (hdr.eh_depth == 0) return;

    ext4_extent_idx_t idx[4];
    int ni = hdr.eh_entries; if (ni > 4) ni = 4;
    memcpy(idx, raw + sizeof(hdr), ni * sizeof(ext4_extent_idx_t));
    for (int i = 0; i < ni; i++) {
        uint64_t lb = (uint64_t)idx[i].ei_leaf_lo | ((uint64_t)idx[i].ei_leaf_hi << 32);
        ext4_free_block(sb, lb);
    }
}

int ext4_extent_truncate_at(ext4_sb_info_t *sb, uint32_t ino,
                              ext4_inode_t *inode, uint32_t lblk) {
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr; memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_entries == 0) return 0;

    /* Depth > 1: not a shape we can safely rebuild; leave untouched. */
    if (hdr.eh_depth > 1) return 0;

    ext4_flatext_t *all = (ext4_flatext_t *)kmalloc(sizeof(ext4_flatext_t) * EXT4_MAX_FLATEXT);
    if (!all) return -ENOMEM;

    int n = ext4_extent_collect(sb, inode, all, EXT4_MAX_FLATEXT);
    if (n <= 0) { kfree(all); return 0; }

    /* First pass: compute the surviving extents (shrunk at lblk) without
     * freeing anything yet, so an allocation failure below cannot leave the
     * old tree referencing freed blocks.  Freed data blocks are remembered
     * in the survivors' space (drop marker) and reclaimed only after the new
     * tree has been fully staged. */
    int keep = 0;
    for (int i = 0; i < n; i++) {
        uint32_t s = all[i].start, len = all[i].len;
        if (s >= lblk)
            continue;                    /* whole extent goes away */
        if (s + len > lblk) {
            all[i].len = lblk - s;       /* keep the head below lblk */
            all[keep++] = all[i];
        } else {
            all[keep++] = all[i];        /* fully below lblk */
        }
    }

    /* ---- stage the new tree ---- */
    uint32_t epb = EXT_PER_BLK(sb->block_size);
    uint64_t leaves[4] = {0, 0, 0, 0};
    ext4_extent_idx_t idx[4];
    int nleaves = 0;
    char *lbuf = NULL;

    if (keep > 0 && keep > 4) {
        /* depth-1 rebuild needs leaf blocks; allocate+write them now. */
        if (keep > 4 * (int)epb) { kfree(all); return -ENOSPC; }
        nleaves = (keep + (int)epb - 1) / (int)epb;
        lbuf = (char *)kmalloc(sb->block_size);
        if (!lbuf) { kfree(all); return -ENOMEM; }
        int li = 0, in_leaf = 0;
        for (int i = 0; i < keep; i++) {
            if (in_leaf == 0) {
                uint64_t nl = ext4_alloc_block(sb);
                if (!nl) goto stage_fail;
                leaves[li] = nl;
                memset(lbuf, 0, sb->block_size);
                ext4_extent_header_t lh; lh.eh_magic = EXT4_EXT_MAGIC;
                lh.eh_entries = 0; lh.eh_max = (uint16_t)epb; lh.eh_depth = 0;
                lh.eh_generation = 0;
                memcpy(lbuf, &lh, sizeof(lh));
                idx[li].ei_block   = all[i].start;
                idx[li].ei_leaf_lo = (uint32_t)(nl & 0xffffffffu);
                idx[li].ei_leaf_hi = (uint16_t)(nl >> 32);
                idx[li].ei_unused  = 0;
            }
            ext4_extent_t *ep = (ext4_extent_t *)(lbuf + sizeof(ext4_extent_header_t));
            ep[in_leaf].ee_block    = all[i].start;
            ep[in_leaf].ee_len      = (uint16_t)all[i].len;
            ep[in_leaf].ee_start_hi = (uint16_t)(all[i].phys >> 32);
            ep[in_leaf].ee_start_lo = (uint32_t)(all[i].phys & 0xffffffffu);
            in_leaf++;
            ((ext4_extent_header_t *)lbuf)->eh_entries = (uint16_t)in_leaf;
            if (in_leaf == (int)epb || i == keep - 1) {
                if (ext4_extent_block_write(sb, ino, inode, leaves[li],
                                            lbuf) < 0)
                    goto stage_fail;
                li++;
                in_leaf = 0;
            }
        }
        kfree(lbuf); lbuf = NULL;
        if (li != nleaves) goto stage_fail;
    }

    /* ---- commit: free the reclaimed blocks, then swap in the new tree ---- */
    for (int i = 0; i < n; i++) {
        uint32_t s = all[i].start, len = all[i].len;
        uint64_t p = all[i].phys;
        if (s >= lblk) {
            for (uint32_t j = 0; j < len; j++) ext4_free_block(sb, p + j);
        } else if (s + len > lblk) {
            uint32_t tail = s + len - lblk;
            for (uint32_t j = 0; j < tail; j++) ext4_free_block(sb, p + len - tail + j);
        }
    }

    ext4_extent_free_tree(sb, inode);

    if (keep == 0) {
        ext4_extent_header_t rst; rst.eh_magic = EXT4_EXT_MAGIC;
        rst.eh_entries = 0; rst.eh_max = EXT_ROOT_MAX; rst.eh_depth = 0;
        rst.eh_generation = 0;
        memcpy(raw, &rst, sizeof(rst));
        ext4_inode_sync_i_blocks(sb, inode);
        kfree(all);
        return 0;
    }

    if (keep <= EXT_ROOT_MAX) {
        ext4_extent_header_t nh; nh.eh_magic = EXT4_EXT_MAGIC;
        nh.eh_entries = (uint16_t)keep; nh.eh_max = EXT_ROOT_MAX;
        nh.eh_depth = 0; nh.eh_generation = 0;
        memcpy(raw, &nh, sizeof(nh));
        ext4_extent_t ext[EXT_ROOT_MAX];
        for (int i = 0; i < keep; i++) {
            ext[i].ee_block    = all[i].start;
            ext[i].ee_len      = (uint16_t)all[i].len;
            ext[i].ee_start_hi = (uint16_t)(all[i].phys >> 32);
            ext[i].ee_start_lo = (uint32_t)(all[i].phys & 0xffffffffu);
        }
        memcpy(raw + sizeof(nh), ext, keep * sizeof(ext4_extent_t));
        ext4_inode_sync_i_blocks(sb, inode);
        kfree(all);
        return 0;
    }

    /* keep > EXT_ROOT_MAX: install the depth-1 tree staged above. */
    {
        ext4_extent_header_t nh; nh.eh_magic = EXT4_EXT_MAGIC;
        nh.eh_entries = (uint16_t)nleaves; nh.eh_max = EXT_ROOT_MAX;
        nh.eh_depth = 1; nh.eh_generation = 0;
        memcpy(raw, &nh, sizeof(nh));
        memcpy(raw + sizeof(nh), idx, nleaves * sizeof(ext4_extent_idx_t));
    }
    ext4_inode_sync_i_blocks(sb, inode);
    kfree(all);
    return 0;

stage_fail:
    /* New tree not yet installed and nothing was freed: undo the freshly
     * allocated leaf blocks and leave the old tree intact. */
    if (lbuf) kfree(lbuf);
    for (int i = 0; i < 4; i++)
        if (leaves[i]) ext4_free_block(sb, leaves[i]);
    kfree(all);
    return -EIO;
}

/* ================================================================
 * Indirect block mapping
 * ================================================================ */

uint64_t ext4_indirect_map(ext4_sb_info_t *sb, ext4_inode_t *inode, uint32_t lblk) {
    uint32_t b[15]; memcpy(b, inode->i_block.i_data.i_block, sizeof(b));
    uint32_t apb = sb->addr_per_block;
    if (lblk < 12) return (uint64_t)b[lblk];
    lblk -= 12;
    if (lblk < apb) {
        if (!b[12]) return 0;
        uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
        if (!ind) return 0;
        bcache_read_bytes(sb->bc, (uint64_t)b[12] * sb->block_size, ind, sb->block_size);
        uint32_t r = ind[lblk]; kfree(ind); return (uint64_t)r;
    }
    lblk -= apb;
    if (lblk < apb * apb && b[13]) {
        uint32_t *di = (uint32_t *)kmalloc(sb->block_size);
        if (!di) return 0;
        bcache_read_bytes(sb->bc, (uint64_t)b[13] * sb->block_size, di, sb->block_size);
        uint32_t ii = lblk / apb, ib = di[ii]; kfree(di);
        if (!ib) return 0;
        uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
        if (!ind) return 0;
        bcache_read_bytes(sb->bc, (uint64_t)ib * sb->block_size, ind, sb->block_size);
        uint32_t r = ind[lblk % apb]; kfree(ind); return (uint64_t)r;
    }
    return 0;
}

static int ext4_indirect_grow_inner(ext4_sb_info_t *sb, ext4_inode_t *inode,
                                    uint32_t lblk, uint64_t phys,
                                    ext4_grow_txn_t *txn)
{
    uint32_t b[15]; memcpy(b, inode->i_block.i_data.i_block, sizeof(b));
    uint32_t apb = sb->addr_per_block;
    if (phys > 0xffffffffULL) return -EOPNOTSUPP;
    if (lblk < 12) {
        if (b[lblk]) return -EEXIST;
        b[lblk] = (uint32_t)phys;
    } else if ((lblk - 12) < apb) {
        int fresh = !b[12];
        if (fresh) {
            uint64_t nb = ext4_grow_alloc(sb, txn);
            if (!nb) return -ENOSPC;
            b[12] = (uint32_t)nb;
        }
        uint32_t *ind = kmalloc(sb->block_size);
        if (!ind) return -ENOMEM;
        int ret = 0;
        if (fresh) memset(ind, 0, sb->block_size);
        else ret = bcache_read_bytes(sb->bc, (uint64_t)b[12] * sb->block_size,
                                      ind, sb->block_size);
        if (ret >= 0 && ind[lblk - 12]) ret = -EEXIST;
        if (ret >= 0) {
            ind[lblk - 12] = (uint32_t)phys;
            ret = ext4_grow_indirect_write(sb, b[12], ind, txn);
        }
        kfree(ind);
        if (ret < 0) return ret;
    } else if ((lblk - 12 - apb) < apb * apb) {
        uint32_t li = lblk - 12 - apb;
        int fresh = !b[13];
        if (fresh) {
            uint64_t nb = ext4_grow_alloc(sb, txn);
            if (!nb) return -ENOSPC;
            b[13] = (uint32_t)nb;
        }
        uint32_t *di = kmalloc(sb->block_size);
        if (!di) return -ENOMEM;
        int ret = 0;
        if (fresh) memset(di, 0, sb->block_size);
        else ret = bcache_read_bytes(sb->bc, (uint64_t)b[13] * sb->block_size,
                                      di, sb->block_size);
        if (ret < 0) { kfree(di); return ret; }
        uint32_t ii = li / apb;
        int fresh_leaf = !di[ii];
        if (fresh_leaf) {
            uint64_t nb = ext4_grow_alloc(sb, txn);
            if (!nb) { kfree(di); return -ENOSPC; }
            di[ii] = (uint32_t)nb;
            ret = ext4_grow_indirect_write(sb, b[13], di, txn);
            if (ret < 0) { kfree(di); return ret; }
        }
        uint32_t ib = di[ii];
        kfree(di);
        uint32_t *ind = kmalloc(sb->block_size);
        if (!ind) return -ENOMEM;
        if (fresh_leaf) memset(ind, 0, sb->block_size);
        else ret = bcache_read_bytes(sb->bc, (uint64_t)ib * sb->block_size,
                                      ind, sb->block_size);
        if (ret >= 0 && ind[li % apb]) ret = -EEXIST;
        if (ret >= 0) {
            ind[li % apb] = (uint32_t)phys;
            ret = ext4_grow_indirect_write(sb, ib, ind, txn);
        }
        kfree(ind);
        if (ret < 0) return ret;
    } else return -ENOSPC;
    memcpy(inode->i_block.i_data.i_block, b, sizeof(b));
    return 0;
}

int ext4_indirect_grow(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode,
                       uint32_t lblk, uint64_t phys)
{
    (void)ino;
    int r = ext4_indirect_grow_inner(sb, inode, lblk, phys, NULL);
    if (r == 0)
        ext4_inode_sync_i_blocks(sb, inode);
    return r;
}

void ext4_indirect_truncate(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode) {
    (void)ino;
    uint32_t b[15]; memcpy(b, inode->i_block.i_data.i_block, sizeof(b));
    uint32_t apb = sb->addr_per_block;
    for (int i = 0; i < 12; i++) if (b[i]) ext4_free_block(sb, b[i]);
    if (b[12]) {
        uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
        if (ind) { bcache_read_bytes(sb->bc, (uint64_t)b[12]*sb->block_size,ind,sb->block_size);
                    for (uint32_t i=0;i<apb;i++) if(ind[i]) ext4_free_block(sb,ind[i]);
                    kfree(ind); }
        ext4_free_block(sb, b[12]);
    }
    if (b[13]) {
        uint32_t *di = (uint32_t *)kmalloc(sb->block_size);
        if (di) { bcache_read_bytes(sb->bc, (uint64_t)b[13]*sb->block_size,di,sb->block_size);
                   for (uint32_t i=0;i<apb;i++) if(di[i]) {
                       uint32_t *ind=(uint32_t *)kmalloc(sb->block_size);
                       if(ind){bcache_read_bytes(sb->bc, (uint64_t)di[i]*sb->block_size,ind,sb->block_size);
                               for(uint32_t j=0;j<apb;j++) if(ind[j]) ext4_free_block(sb,ind[j]);
                               kfree(ind);}
                       ext4_free_block(sb,di[i]);
                   } kfree(di); }
        ext4_free_block(sb, b[13]);
    }
    memset(inode->i_block.i_data.i_block, 0, 60);
    ext4_inode_sync_i_blocks(sb, inode);
}

/* ---- Partial indirect truncate (free blocks at/after lblk) ----
 * Mirrors ext4_indirect_truncate but only reclaims the range starting at
 * logical block lblk, keeping everything below it intact.  Handles the
 * 12 direct + single + double indirect levels the writer can create. */
void ext4_indirect_truncate_at(ext4_sb_info_t *sb, uint32_t ino,
                                 ext4_inode_t *inode, uint32_t lblk) {
    (void)ino;
    uint32_t b[15]; memcpy(b, inode->i_block.i_data.i_block, sizeof(b));
    uint32_t apb = sb->addr_per_block;
    uint32_t single_start = 12;
    uint32_t double_start = 12 + apb;

    if (lblk <= single_start) {
        /* Free direct blocks from lblk on, then the whole indirect trees. */
        for (uint32_t i = lblk; i < 12; i++) if (b[i]) ext4_free_block(sb, b[i]);
        if (b[12]) {
            uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
            if (ind) {
                bcache_read_bytes(sb->bc, (uint64_t)b[12] * sb->block_size, ind, sb->block_size);
                for (uint32_t i = 0; i < apb; i++) if (ind[i]) ext4_free_block(sb, ind[i]);
                kfree(ind);
            }
            ext4_free_block(sb, b[12]);
        }
        if (b[13]) {
            uint32_t *di = (uint32_t *)kmalloc(sb->block_size);
            if (di) {
                bcache_read_bytes(sb->bc, (uint64_t)b[13] * sb->block_size, di, sb->block_size);
                for (uint32_t i = 0; i < apb; i++) if (di[i]) {
                    uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
                    if (ind) {
                        bcache_read_bytes(sb->bc, (uint64_t)di[i] * sb->block_size, ind, sb->block_size);
                        for (uint32_t j = 0; j < apb; j++) if (ind[j]) ext4_free_block(sb, ind[j]);
                        kfree(ind);
                    }
                    ext4_free_block(sb, di[i]);
                }
                kfree(di);
            }
            ext4_free_block(sb, b[13]);
        }
        for (uint32_t i = lblk; i < 15; i++) b[i] = 0;
        memcpy(inode->i_block.i_data.i_block, b, sizeof(b));
        ext4_inode_sync_i_blocks(sb, inode);
        return;
    }

    if (lblk < double_start) {
        /* Keep the single indirect block, zero+free its tail entries, and
         * drop the double indirect tree entirely. */
        uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
        if (ind) {
            bcache_read_bytes(sb->bc, (uint64_t)b[12] * sb->block_size, ind, sb->block_size);
            for (uint32_t i = lblk - single_start; i < apb; i++)
                if (ind[i]) { ext4_free_block(sb, ind[i]); ind[i] = 0; }
            ext4_meta_write(sb, (uint64_t)b[12] * sb->block_size, ind, sb->block_size);
            kfree(ind);
        }
        if (b[13]) {
            uint32_t *di = (uint32_t *)kmalloc(sb->block_size);
            if (di) {
                bcache_read_bytes(sb->bc, (uint64_t)b[13] * sb->block_size, di, sb->block_size);
                for (uint32_t i = 0; i < apb; i++) if (di[i]) {
                    uint32_t *ind2 = (uint32_t *)kmalloc(sb->block_size);
                    if (ind2) {
                        bcache_read_bytes(sb->bc, (uint64_t)di[i] * sb->block_size, ind2, sb->block_size);
                        for (uint32_t j = 0; j < apb; j++) if (ind2[j]) ext4_free_block(sb, ind2[j]);
                        kfree(ind2);
                    }
                    ext4_free_block(sb, di[i]);
                }
                kfree(di);
            }
            ext4_free_block(sb, b[13]);
            b[13] = 0;
        }
        b[14] = 0;
        memcpy(inode->i_block.i_data.i_block, b, sizeof(b));
        ext4_inode_sync_i_blocks(sb, inode);
        return;
    }

    /* lblk >= double_start: keep direct + single, trim the double indirect
     * tree from the offset (lblk - double_start). */
    uint32_t rem = lblk - double_start;
    if (!b[13]) return;
    uint32_t *di = (uint32_t *)kmalloc(sb->block_size);
    if (!di) return;
    if (bcache_read_bytes(sb->bc, (uint64_t)b[13] * sb->block_size, di, sb->block_size) < 0)
        { kfree(di); return; }
    uint32_t first_ii = rem / apb;
    for (uint32_t i = first_ii; i < apb; i++) {
        if (!di[i]) continue;
        uint32_t *ind = (uint32_t *)kmalloc(sb->block_size);
        if (!ind) continue;
        if (bcache_read_bytes(sb->bc, (uint64_t)di[i] * sb->block_size, ind, sb->block_size) < 0)
            { kfree(ind); continue; }
        uint32_t j0 = (i == first_ii) ? (rem % apb) : 0;
        for (uint32_t j = j0; j < apb; j++)
            if (ind[j]) { ext4_free_block(sb, ind[j]); ind[j] = 0; }
        if (j0 == 0) {
            ext4_meta_write(sb, (uint64_t)di[i] * sb->block_size, ind, sb->block_size);
            kfree(ind);
            ext4_free_block(sb, di[i]);
            di[i] = 0;
        } else {
            ext4_meta_write(sb, (uint64_t)di[i] * sb->block_size, ind, sb->block_size);
            kfree(ind);
        }
    }
    ext4_meta_write(sb, (uint64_t)b[13] * sb->block_size, di, sb->block_size);
    kfree(di);
    b[14] = 0;
    memcpy(inode->i_block.i_data.i_block, b, sizeof(b));
    ext4_inode_sync_i_blocks(sb, inode);
}

/* ---- generic dispatch ---- */

uint64_t ext4_block_map(ext4_sb_info_t *sb, ext4_inode_t *inode, uint32_t lblk) {
    if (inode->i_flags & EXT4_EXTENTS_FL) return ext4_extent_map(sb, inode, lblk, NULL);
    return ext4_indirect_map(sb, inode, lblk);
}
uint64_t ext4_block_read_run(ext4_fctx_t *fc, ext4_inode_t *inode,
                            uint32_t lblk, uint32_t limit, uint32_t *blocks)
{
    *blocks = 1;
    if (inode->i_flags & EXT4_EXTENTS_FL) {
        uint64_t phys = ext4_extent_map(fc->sb, inode, lblk, blocks);
        if (!phys)
            return 0;
        /* A bounded request can cross an extent boundary without crossing a
         * physical discontinuity. Only look up the next block at boundaries. */
        while (*blocks < limit && *blocks <= UINT32_MAX - lblk) {
            uint32_t next_blocks;
            uint64_t next = ext4_extent_map(fc->sb, inode, lblk + *blocks,
                                            &next_blocks);
            if (next != phys + *blocks)
                break;
            *blocks += next_blocks;
        }
        *blocks = MIN(*blocks, limit);
        return phys;
    }

    uint64_t phys = ext4_block_map_cached(fc, inode, lblk);
    if (!phys)
        return 0;
    /* Legacy indirect blocks do not describe extent lengths. Keep coalescing
     * adjacent physical blocks as the readahead path did before. */
    while (*blocks < limit && *blocks <= UINT32_MAX - lblk) {
        uint64_t next = ext4_block_map_cached(fc, inode, lblk + *blocks);
        if (next != phys + *blocks)
            break;
        (*blocks)++;
    }
    return phys;
}

int ext4_block_grow(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode,
                      uint32_t lblk, uint64_t phys) {
    if (inode->i_flags & EXT4_EXTENTS_FL)
        return ext4_extent_grow(sb, ino, inode, lblk, phys);
    return ext4_indirect_grow(sb, ino, inode, lblk, phys);
}

/* Publish a directory's new mapping and size together. On an ordinary
 * nojournal failure restore precisely the blocks touched by this insertion,
 * preserving preallocated mappings beyond EOF. Only after every preimage is
 * restored may the new mapping blocks (and caller's data block) be freed.
 * EUCLEAN means ownership is uncertain and the caller must retain its block. */
int ext4_block_grow_commit(ext4_sb_info_t *sb, uint32_t ino,
                            ext4_inode_t *inode, uint32_t lblk,
                            uint64_t phys, uint64_t new_size)
{
    if (ext4_is_inconsistent(sb)) return -117;
    ext4_grow_txn_t txn = {0};
    ext4_inode_t before = *inode;
    int inode_attempted = 0;
    int ret = (inode->i_flags & EXT4_EXTENTS_FL) ?
        ext4_extent_grow_inner(sb, ino, inode, lblk, phys, &txn) :
        ext4_indirect_grow_inner(sb, inode, lblk, phys, &txn);
    if (ret >= 0) {
        ext4_inode_sync_i_blocks(sb, inode);
        ext4_inode_set_size(inode, new_size);
        inode_attempted = 1;
        ret = ext4_write_inode(sb, ino, inode);
    }
    if (ret < 0) {
        if (ext4_is_inconsistent(sb) || ret == -117 ||
            (sb->journal && (inode_attempted || txn.saved_count ||
                             txn.allocated_count))) {
            if (sb->journal) (void)ext4_journal_poison(sb);
            ret = ext4_record_status(sb, -117);
        } else {
            int failed = 0;
            for (unsigned i = txn.saved_count; i > 0; i--) {
                uint64_t offset = txn.saved[i - 1].block * sb->block_size;
                void *bytes = txn.saved[i - 1].before;
                int restore = ext4_meta_write(sb, offset, bytes, sb->block_size);
                if (restore < 0)
                    restore = ext4_meta_write(sb, offset, bytes, sb->block_size);
                if (restore < 0) failed = 1;
            }
            if (!failed && inode_attempted) {
                int restore = ext4_write_inode(sb, ino, &before);
                if (restore < 0) restore = ext4_write_inode(sb, ino, &before);
                if (restore < 0) failed = 1;
            }
            if (!failed) {
                *inode = before;
                for (unsigned i = txn.allocated_count; i > 0; i--) {
                    int release = ext4_free_block(sb, txn.allocated[i - 1]);
                    if (release < 0)
                        release = ext4_free_block(sb, txn.allocated[i - 1]);
                    if (release < 0) { failed = 1; break; }
                }
            }
            if (failed) ret = ext4_record_status(sb, -117);
        }
    }
    for (unsigned i = 0; i < txn.saved_count; i++) kfree(txn.saved[i].before);
    return ret;
}

void ext4_block_truncate(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode) {
    if (inode->i_flags & EXT4_EXTENTS_FL) ext4_extent_truncate(sb, ino, inode);
    else ext4_indirect_truncate(sb, ino, inode);
}

/* Free every block at/after logical block lblk (partial truncate).  Keeps
 * the blocks below lblk, reclaiming the rest; used by truncate() on non-zero
 * new sizes so blocks beyond EOF are not leaked. */
void ext4_block_truncate_at(ext4_sb_info_t *sb, uint32_t ino,
                             ext4_inode_t *inode, uint32_t lblk) {
    if (inode->i_flags & EXT4_EXTENTS_FL)
        ext4_extent_truncate_at(sb, ino, inode, lblk);
    else
        ext4_indirect_truncate_at(sb, ino, inode, lblk);
}

/* Checked orphan-recovery truncate for the depth-0 extent trees emitted by
 * this driver. Unsupported trees fail closed; the caller must keep the inode
 * on the orphan list so a more capable implementation can retry it. */
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
int ext4_extent_partial_truncate_checked(ext4_sb_info_t *sb,
                                         uint32_t ino,
                                         ext4_inode_t *inode,
                                         uint32_t lblk,
                                         uint64_t new_size);
typedef struct {
    ext4_sb_info_t *sb;
    uint32_t ino;
    ext4_inode_t *inode;
} ext4_extent_txn_context_t;

static int ext4_extent_txn_free(void *opaque, uint64_t block)
{
    ext4_extent_txn_context_t *ctx = opaque;
    return ext4_free_block_locked(ctx->sb, block);
}

static int ext4_extent_txn_reserve(void *opaque, uint64_t block)
{
    ext4_extent_txn_context_t *ctx = opaque;
    return ext4_reserve_block_locked(ctx->sb, block);
}

static int ext4_extent_txn_write_inode(void *opaque, uint8_t *i_block)
{
    ext4_extent_txn_context_t *ctx = opaque;
    ext4_inode_t candidate = *ctx->inode;
    memcpy((uint8_t *)&candidate + offsetof(ext4_inode_t, i_block), i_block,
           sizeof(candidate.i_block));
    ext4_inode_sync_i_blocks(ctx->sb, &candidate);
    int ret = ext4_write_inode(ctx->sb, ctx->ino, &candidate);
    if (ret >= 0) *ctx->inode = candidate;
    return ret;
}

static int ext4_extent_txn_poison(void *opaque)
{
    ext4_extent_txn_context_t *ctx = opaque;
    return ext4_journal_poison(ctx->sb);
}

extern int a20_ext4_extent_root_trim_txn(uint32_t ino, uint8_t *i_block,
                                         uint32_t first_kept_lblk,
                                         const ext4_extent_txn_ops_t *ops);
#endif

static int ext4_extent_root_trim_checked(ext4_sb_info_t *sb, uint32_t ino,
                                         ext4_inode_t *inode, uint32_t lblk)
{
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    if (!sb || !inode) return -EINVAL;
    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        return -117;
    }
    ext4_extent_txn_context_t context = { sb, ino, inode };
    ext4_extent_txn_ops_t ops = {
        .context = &context,
        .free_block = ext4_extent_txn_free,
        .reserve_block = ext4_extent_txn_reserve,
        .write_inode = ext4_extent_txn_write_inode,
        .poison_journal = ext4_extent_txn_poison,
        .journaled = sb->journal != NULL,
        .first_data_block = sb->first_data_block,
        .blocks_count = sb->blocks_count,
    };
    int ret = a20_ext4_extent_root_trim_txn(
        ino, (uint8_t *)inode + offsetof(ext4_inode_t, i_block), lblk, &ops);
    if (ret == -117) ext4_mark_inconsistent(sb);
    mutex_unlock(&sb->alloc_lock);
    return ret;
#else
    ext4_inode_t original = *inode;
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_depth != 0 ||
        hdr.eh_entries > EXT4_EXT_ROOT_MAX || hdr.eh_max != EXT4_EXT_ROOT_MAX)
        return -EOPNOTSUPP;
    uint16_t original_count = hdr.eh_entries;
    ext4_extent_t ext[EXT4_EXT_ROOT_MAX];
    memset(ext, 0, sizeof(ext));
    memcpy(ext, raw + sizeof(hdr), hdr.eh_entries * sizeof(ext[0]));

    uint64_t prev_end = 0;
    uint32_t lengths[EXT4_EXT_ROOT_MAX] = {0};
    uint64_t phys[EXT4_EXT_ROOT_MAX] = {0};
    for (uint16_t i = 0; i < hdr.eh_entries; i++) {
        uint32_t len = ext[i].ee_len;
        if (len > 0x8000U) len -= 0x8000U;
        uint64_t p = (uint64_t)ext[i].ee_start_lo |
                     ((uint64_t)ext[i].ee_start_hi << 32);
        uint64_t logical_end = (uint64_t)ext[i].ee_block + len;
        if (!len || logical_end > 0x100000000ULL ||
            (i && ext[i].ee_block < prev_end) ||
            p < sb->first_data_block || p >= sb->blocks_count ||
            len > sb->blocks_count - p)
            return -EIO;
        prev_end = logical_end;
        lengths[i] = len;
        phys[i] = p;
        /* A duplicate physical block would make a second free corrupt the
         * bitmap after the first one succeeds. Reject overlaps pre-mutation. */
        for (uint16_t j = 0; j < i; j++) {
            uint64_t a_end = phys[j] + lengths[j];
            uint64_t b_end = p + len;
            if (p < a_end && phys[j] < b_end)
                return -EIO;
        }
    }

    ext4_extent_t kept[EXT4_EXT_ROOT_MAX];
    uint16_t kept_count = 0;
    uint32_t freed_per_extent[EXT4_EXT_ROOT_MAX] = {0};
    uint32_t keep_from[EXT4_EXT_ROOT_MAX] = {0};
    int ret = 0;
    /* Keep removed blocks unavailable to concurrent allocations until either
     * the whole truncate succeeds or every successful free can be undone. */
    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        return -117;
    }
    for (uint16_t i = 0; i < hdr.eh_entries; i++) {
        uint32_t keep = 0;
        if (ext[i].ee_block < lblk) {
            uint64_t end = (uint64_t)ext[i].ee_block + lengths[i];
            keep = (uint32_t)((end < lblk ? end : lblk) - ext[i].ee_block);
        }
        keep_from[i] = keep;
        for (uint32_t j = keep; j < lengths[i]; j++) {
            ret = ext4_free_block_locked(sb, phys[i] + j);
            if (ret < 0) {
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_ONCE
                uint32_t completed_blocks = 0;
                for (uint16_t done = 0; done <= i; done++)
                    completed_blocks += freed_per_extent[done];
                printf("[EXT4] orphan truncate write failure ino=%u completed_blocks=%u err=%d\n",
                       ino, completed_blocks, ret);
#endif
                /* The current block helper compensates its own partial
                 * failure. Roll back earlier successful frees in reverse
                 * order, before dropping alloc_lock and exposing them to a
                 * different inode. */
                for (uint16_t undo = i + 1; undo > 0; undo--) {
                    uint16_t index = undo - 1;
                    while (freed_per_extent[index]) {
                        uint32_t block_index = keep_from[index] +
                                               --freed_per_extent[index];
                        int undo_ret = ext4_reserve_block_locked(
                            sb, phys[index] + block_index);
                        if (undo_ret < 0) {
                            printf("[EXT4] orphan truncate rollback failed ino=%u block=%lu err=%d\n",
                                   ino, (unsigned long)(phys[index] + block_index),
                                   undo_ret);
                            if (!sb->journal)
                                ret = -117;
                            else if (ext4_journal_poison(sb) < 0)
                                ret = -117;
                        }
                    }
                }
                if (ret == -117) ext4_mark_inconsistent(sb);
                mutex_unlock(&sb->alloc_lock);
                return ret;
            }
            freed_per_extent[i]++;
        }
        if (keep) {
            ext[i].ee_len = (uint16_t)(keep +
                (ext[i].ee_len > 0x8000U ? 0x8000U : 0));
            kept[kept_count++] = ext[i];
        }
    }
    hdr.eh_entries = kept_count;
    memcpy(raw, &hdr, sizeof(hdr));
    memset(raw + sizeof(hdr), 0, 60 - sizeof(hdr));
    if (kept_count)
        memcpy(raw + sizeof(hdr), kept, kept_count * sizeof(kept[0]));
    ext4_inode_sync_i_blocks(sb, inode);
    ext4_inode_t trimmed = *inode;
    ret = ext4_write_inode(sb, ino, inode);
    if (ret < 0) {
        *inode = original;
        if (sb->journal) {
            int poison_ret = ext4_journal_poison(sb);
            mutex_unlock(&sb->alloc_lock);
            return poison_ret < 0 ? -117 : ret;
        }
        /* The inode write-through failed after the bitmap frees. Restore the
         * blocks before releasing alloc_lock, then restore the old extent
         * image. A retry must never observe an inode still referencing a
         * block that another allocator can reuse. */
        int rollback_failed = 0;
        for (uint16_t undo = original_count; undo > 0; undo--) {
            uint16_t index = undo - 1;
            while (freed_per_extent[index]) {
                uint32_t block_index = keep_from[index] +
                                       --freed_per_extent[index];
                int undo_ret = ext4_reserve_block_locked(
                    sb, phys[index] + block_index);
                if (undo_ret < 0) {
                    printf("[EXT4] orphan inode-write rollback failed ino=%u block=%lu err=%d\n",
                           ino, (unsigned long)(phys[index] + block_index),
                           undo_ret);
                    rollback_failed = 1;
                }
            }
        }
        /* If any block could not be reserved again, keep the shortened inode
         * image so it cannot reference that now-free block. Otherwise restore
         * the original extent tree, now backed by reserved blocks. */
        *inode = rollback_failed ? trimmed : original;
        int inode_ret = ext4_write_inode(sb, ino, inode);
        if (inode_ret < 0) {
            printf("[EXT4] orphan inode image restore failed ino=%u err=%d\n",
                   ino, inode_ret);
            ret = -117;
        }
        if (rollback_failed) ret = -117;
        if (ret == -117) ext4_mark_inconsistent(sb);
        mutex_unlock(&sb->alloc_lock);
        return ret;
    }
    mutex_unlock(&sb->alloc_lock);
    return 0;
#endif
}

int ext4_block_truncate_checked(ext4_sb_info_t *sb, uint32_t ino,
                                ext4_inode_t *inode)
{
    if (!sb || !inode)
        return -EOPNOTSUPP;
    if (ext4_is_inconsistent(sb)) return -117;
    /* FIFO and socket data live in memory. Their empty on-disk inodes have
     * no extent tree to walk during final unlink or orphan recovery. */
    uint16_t type = inode->i_mode & S_IFMT;
    if ((type == S_IFIFO || type == S_IFSOCK) &&
        !(inode->i_flags & EXT4_EXTENTS_FL) &&
        ext4_inode_size(inode) == 0 && inode->i_blocks_lo == 0)
        return 0;
    /* Fast symlinks store their target in i_block, not an extent header.
     * Firefox's profile lock is one such inode. There are no data blocks to
     * reclaim; interpreting its target as a tree stranded it on the orphan
     * chain and made the next mount fail with EOPNOTSUPP. */
    if (type == S_IFLNK &&
        !(inode->i_flags & EXT4_EXTENTS_FL) &&
        ext4_inode_size(inode) <= sizeof(inode->i_block) &&
        inode->i_blocks_lo == 0)
        return 0;
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    if (inode->i_flags & EXT4_EXTENTS_FL)
        return ext4_extent_partial_truncate_checked(
            sb, ino, inode, 0, ext4_inode_size(inode));
#endif
    return ext4_record_status(sb,
        ext4_extent_root_trim_checked(sb, ino, inode, 0));
}

int ext4_block_truncate_at_checked(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inode, uint32_t lblk)
{
    if (!sb || !inode)
        return -EOPNOTSUPP;
    if (ext4_is_inconsistent(sb)) return -117;
#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
    if (inode->i_flags & EXT4_EXTENTS_FL)
        return ext4_extent_partial_truncate_checked(
            sb, ino, inode, lblk, ext4_inode_size(inode));
#endif
    return ext4_record_status(sb,
        ext4_extent_root_trim_checked(sb, ino, inode, lblk));
}

#ifdef CONFIG_EXT4_RUST_EXTENT_TXN
/* ---- Rust-owned partial truncate (VFS truncate() path) ----
 *
 * The legacy C partial truncate in ext4_extent_truncate_at derived its
 * reclaim ranges from a working copy whose lengths had already been shrunk
 * for the surviving tree, so the tail of the extent spanning the new EOF
 * stayed marked allocated with no owner (a silent bitmap space leak), and
 * it freed data blocks before the replacement tree image was published.
 * a20_ext4_extent_partial_truncate_txn owns the corrected decision and
 * side-effect ordering; C keeps only the locked bitmap/descriptor
 * primitives, the read-only tree flattening, and this dispatch. */

typedef struct {
    ext4_sb_info_t *sb;
    uint32_t ino;
    ext4_inode_t *inode;
} ext4_partial_txn_context_t;

/* repr(C) mirror of the flat extent input in ext4_extent_txn.rs; layout
 * matches ext4_flatext_t. */
typedef struct {
    uint32_t start;
    uint32_t len;
    uint64_t phys;
} ext4_flat_extent_abi_t;

typedef struct {
    void *context;
    uint64_t (*alloc_block)(void *);
    int (*free_block)(void *, uint64_t);
    int (*reserve_block)(void *, uint64_t);
    int (*write_inode)(void *, uint8_t *, uint64_t);
    int (*write_tree_block)(void *, uint64_t, const uint8_t *);
    int (*poison_journal)(void *);
    int32_t journaled;
    uint64_t first_data_block;
    uint64_t blocks_count;
    uint32_t block_size;
    uint64_t old_size;
    uint64_t new_size;
    uint8_t *tree_scratch;
    uint32_t *keeps_scratch;
    uint32_t *freed_scratch;
} ext4_extent_partial_ops_t;

extern int a20_ext4_extent_partial_truncate_txn(
    uint32_t ino, uint8_t *i_block,
    const ext4_flat_extent_abi_t *flat, size_t flat_count,
    const uint64_t *old_leaves, size_t old_leaf_count,
    uint32_t first_kept_lblk, const ext4_extent_partial_ops_t *ops);

static uint64_t ext4_partial_txn_alloc(void *opaque)
{
    ext4_partial_txn_context_t *ctx = opaque;
    if (ext4_is_inconsistent(ctx->sb)) return 0;
    return ext4_alloc_block_locked(ctx->sb);
}

static int ext4_partial_txn_free(void *opaque, uint64_t block)
{
    ext4_partial_txn_context_t *ctx = opaque;
#ifdef CONFIG_EXT4_TEST_TRUNC_FREE_FAIL_ONCE
    static int fail_once = 1;
    if (__atomic_exchange_n(&fail_once, 0, __ATOMIC_ACQ_REL))
        return -EIO;
#endif
    return ext4_free_block_locked(ctx->sb, block);
}

static int ext4_partial_txn_reserve(void *opaque, uint64_t block)
{
    ext4_partial_txn_context_t *ctx = opaque;
    return ext4_reserve_block_locked(ctx->sb, block);
}

static int ext4_partial_txn_write_inode(void *opaque, uint8_t *i_block,
                                        uint64_t size)
{
    ext4_partial_txn_context_t *ctx = opaque;
    ext4_inode_t candidate = *ctx->inode;
    memcpy((uint8_t *)&candidate + offsetof(ext4_inode_t, i_block), i_block,
           sizeof(candidate.i_block));
    ext4_inode_set_size(&candidate, size);
    ext4_inode_sync_i_blocks(ctx->sb, &candidate);
    int ret = ext4_write_inode(ctx->sb, ctx->ino, &candidate);
    if (ret >= 0) *ctx->inode = candidate;
    return ret;
}

static int ext4_partial_txn_write_tree(void *opaque, uint64_t phys,
                                       const uint8_t *buf)
{
    ext4_partial_txn_context_t *ctx = opaque;
    return ext4_extent_block_write(ctx->sb, ctx->ino, ctx->inode, phys,
                                   (void *)buf);
}

static int ext4_partial_txn_poison(void *opaque)
{
    ext4_partial_txn_context_t *ctx = opaque;
    return ext4_journal_poison(ctx->sb);
}

/* Read-only flattening of a depth-0/1 extent tree, failing closed when a
 * tree block is unreadable or the map exceeds the bounded array, and
 * reporting the old root's leaf blocks for post-publish reclaim. */
static int ext4_extent_collect_checked(ext4_sb_info_t *sb,
                                       const ext4_inode_t *inode,
                                       ext4_flatext_t *out, int *count,
                                       uint64_t *leaves, int *leaf_count)
{
    uint8_t *raw = (uint8_t *)inode + offsetof(ext4_inode_t, i_block);
    ext4_extent_header_t hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    *count = 0;
    *leaf_count = 0;
    if (hdr.eh_magic != EXT4_EXT_MAGIC)
        return -EIO;
    if (hdr.eh_entries == 0)
        return 0;
    if (hdr.eh_depth > 1)
        return -EOPNOTSUPP;

    if (hdr.eh_depth == 0) {
        int n = hdr.eh_entries;
        if (n > EXT4_EXT_ROOT_MAX) return -EIO;
        ext4_extent_t *ep = (ext4_extent_t *)(raw + sizeof(hdr));
        ext4_flatext_t flat[EXT4_EXT_ROOT_MAX];
        for (int i = 0; i < n; i++) {
            uint16_t len = ep[i].ee_len;
            if (len > 0x8000) len -= 0x8000;
            flat[i].start = ep[i].ee_block;
            flat[i].len = len;
            flat[i].phys = (uint64_t)ep[i].ee_start_lo |
                           ((uint64_t)ep[i].ee_start_hi << 32);
        }
        memcpy(out, flat, n * sizeof(flat[0]));
        *count = n;
        return 0;
    }

    int ni = hdr.eh_entries;
    if (ni > EXT4_EXT_ROOT_MAX) return -EIO;
    ext4_extent_idx_t idx[EXT4_EXT_ROOT_MAX];
    memcpy(idx, raw + sizeof(hdr), ni * sizeof(ext4_extent_idx_t));
    int cnt = 0;
    uint32_t previous_key = 0;
    for (int i = 0; i < ni; i++) {
        uint64_t lb = (uint64_t)idx[i].ei_leaf_lo |
                      ((uint64_t)idx[i].ei_leaf_hi << 32);
        if ((i != 0 && idx[i].ei_block <= previous_key) ||
            lb < sb->first_data_block || lb >= sb->blocks_count ||
            lb > UINT64_MAX / sb->block_size)
            return -EIO;
        previous_key = idx[i].ei_block;
        char *b = (char *)kmalloc(sb->block_size);
        if (!b) return -ENOMEM;
        if (bcache_read_bytes(sb->bc, lb * sb->block_size, b,
                              sb->block_size) < 0) {
            kfree(b);
            return -EIO;
        }
        ext4_extent_header_t lh;
        memcpy(&lh, b, sizeof(lh));
        if (lh.eh_magic != EXT4_EXT_MAGIC || lh.eh_depth != 0 ||
            lh.eh_entries == 0 || lh.eh_entries > lh.eh_max ||
            lh.eh_max != EXT_PER_BLK(sb->block_size)) {
            kfree(b);
            return -EIO;
        }
        if (cnt + lh.eh_entries > EXT4_MAX_FLATEXT) {
            kfree(b);
            return -EOPNOTSUPP;
        }
        ext4_extent_t *ep = (ext4_extent_t *)(b + sizeof(lh));
        if (ep[0].ee_block != idx[i].ei_block) {
            kfree(b);
            return -EIO;
        }
        for (int j = 0; j < lh.eh_entries; j++) {
            uint16_t len = ep[j].ee_len;
            if (len > 0x8000) len -= 0x8000;
            out[cnt].start = ep[j].ee_block;
            out[cnt].len = len;
            out[cnt].phys = (uint64_t)ep[j].ee_start_lo |
                            ((uint64_t)ep[j].ee_start_hi << 32);
            cnt++;
        }
        kfree(b);
        leaves[*leaf_count] = lb;
        (*leaf_count)++;
    }
    *count = cnt;
    return 0;
}

/* Checked partial truncate for the extent-tree path of truncate(). Holds
 * alloc_lock across the whole transaction; reclaims nothing when the tree
 * shape is outside the bounded depth-0/1 plan (blocks stay owned, matching
 * the previous preserve-don't-corrupt behaviour). */
int ext4_extent_partial_truncate_checked(ext4_sb_info_t *sb,
                                         uint32_t ino,
                                         ext4_inode_t *inode,
                                         uint32_t lblk,
                                         uint64_t new_size)
{
    if (!sb || !inode) return -EINVAL;

    ext4_flatext_t *all = (ext4_flatext_t *)kmalloc(
        sizeof(ext4_flatext_t) * EXT4_MAX_FLATEXT);
    uint64_t *leaves = (uint64_t *)kmalloc(sizeof(uint64_t) * EXT4_EXT_ROOT_MAX);
    uint8_t *scratch = (uint8_t *)kmalloc(sb->block_size);
    uint32_t *txn_scratch = (uint32_t *)kmalloc(
        sizeof(uint32_t) * EXT4_MAX_FLATEXT * 2);
    if (!all || !leaves || !scratch || !txn_scratch) {
        if (all) kfree(all);
        if (leaves) kfree(leaves);
        if (scratch) kfree(scratch);
        if (txn_scratch) kfree(txn_scratch);
        return -ENOMEM;
    }

    mutex_lock(&sb->alloc_lock);
    if (ext4_is_inconsistent(sb)) {
        mutex_unlock(&sb->alloc_lock);
        kfree(all); kfree(leaves); kfree(scratch); kfree(txn_scratch);
        return -117;
    }
    int count = 0, leaf_count = 0;
    int cr = ext4_extent_collect_checked(sb, inode, all, &count,
                                         leaves, &leaf_count);
    if (cr < 0) {
        mutex_unlock(&sb->alloc_lock);
        kfree(all); kfree(leaves); kfree(scratch); kfree(txn_scratch);
        return cr;
    }
    ext4_partial_txn_context_t context = { sb, ino, inode };
    ext4_extent_partial_ops_t ops = {
        .context = &context,
        .alloc_block = ext4_partial_txn_alloc,
        .free_block = ext4_partial_txn_free,
        .reserve_block = ext4_partial_txn_reserve,
        .write_inode = ext4_partial_txn_write_inode,
        .write_tree_block = ext4_partial_txn_write_tree,
        .poison_journal = ext4_partial_txn_poison,
        .journaled = sb->journal != NULL,
        .first_data_block = sb->first_data_block,
        .blocks_count = sb->blocks_count,
        .block_size = sb->block_size,
        .old_size = ext4_inode_size(inode),
        .new_size = new_size,
        .tree_scratch = scratch,
        .keeps_scratch = txn_scratch,
        .freed_scratch = txn_scratch + EXT4_MAX_FLATEXT,
    };
    int ret = a20_ext4_extent_partial_truncate_txn(
        ino, (uint8_t *)inode + offsetof(ext4_inode_t, i_block),
        (const ext4_flat_extent_abi_t *)all, (size_t)count,
        leaves, (size_t)leaf_count, lblk, &ops);
    mutex_unlock(&sb->alloc_lock);
    kfree(all); kfree(leaves); kfree(scratch); kfree(txn_scratch);
    return ext4_record_status(sb, ret);
}
#endif /* CONFIG_EXT4_RUST_EXTENT_TXN */

/* ================================================================
 * Directory helpers
 * ================================================================ */





/* ================================================================
 * Shared inode removal helper (used by unlink and rename)
 * ================================================================ */


/* ================================================================
 * VNode operations
 * ================================================================ */



























vnode_ops_t g_ext4_vnode_ops = {
    .lookup   = ext4_lookup,
    .create   = ext4_vn_create,
    .mkdir    = ext4_vn_mkdir,
    .unlink   = ext4_vn_unlink,
    .rmdir    = ext4_vn_rmdir,
    .rename   = ext4_vn_rename,
    .link     = ext4_vn_link,
    .symlink  = ext4_vn_symlink,
    .readlink = ext4_readlink,
    .stat     = ext4_stat,
    .statfs   = ext4_vn_statfs,
    .truncate = ext4_vn_truncate,
    .readpage = ext4_vn_readpage,
    .readpages = ext4_vn_readpages,
    .writepage = ext4_vn_writepage,
    .writepages = ext4_vn_writepages,
    .sync_vnode = ext4_vn_sync,
    .sync_data_vnode = ext4_vn_sync_data,
    .xattr_get = ext4_xattr_get,
    .xattr_set = ext4_xattr_set,
    .xattr_list = ext4_xattr_list,
    .xattr_remove = ext4_xattr_remove,
    .chmod    = ext4_vn_chmod,
    .chown    = ext4_vn_chown,
    .set_times = ext4_vn_set_times,
    .open     = ext4_open_vnode,
    .release  = ext4_release_vn,
    .regular_size_authoritative = true,
};

/* ================================================================
 * File operations
 * ================================================================ */











/* ================================================================
 * VNode factory
 * ================================================================ */

int ext4_make_vnode(ext4_sb_info_t *sb, uint32_t ino, const ext4_inode_t *inode,
                    int type, vnode_t *parent, vnode_t **out)
{
    /* Reuse the canonical vnode and its authoritative in-memory size. The
     * caller holds metadata_lock or is preparing a mount. */
    vnode_t *cached = ext4_vnode_cache_lookup(sb, ino);
    if (cached) {
        *out = cached;
        return 0;
    }

    ext4_inode_t disk_inode;
    if (!inode) {
        if (ext4_read_inode(sb, ino, &disk_inode) < 0)
            return -EIO;
        inode = &disk_inode;
    }

    vnode_t *vn = (vnode_t *)kmalloc(sizeof(vnode_t));
    if (!vn) return -ENOMEM;
    memset(vn, 0, sizeof(*vn));
    vn->ino       = (uint64_t)ino;
    vn->type      = type;
    if (inode->i_mode) {
        vn->mode = inode->i_mode;
        vn->uid = inode->i_uid;
        vn->gid = inode->i_gid;
    } else if (type == VFS_FT_DIR) {
        vn->mode = S_IFDIR | 0755;
    } else if (type == VFS_FT_SYMLINK) {
        vn->mode = S_IFLNK | 0777;
    } else {
        vn->mode = S_IFREG | 0755;
    }
    vn->size      = ext4_inode_size(inode);
    vnode_ref_init(vn, 1);            /* 1 for the caller */
    vn->parent    = parent;
    if (parent) vnode_get(parent);
    if (parent)
        vn->mnt = parent->mnt;        /* inherit mount for link()/dcache */
    vn->ops       = &g_ext4_vnode_ops;

    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)kmalloc(sizeof(ext4_vnode_priv_t));
    if (!fp) {
        vnode_put(vn);
        return -ENOMEM;
    }
    fp->sb        = sb;
    fp->inode_num = ino;
    fp->file_size = vn->size;
    fp->type      = type;
    fp->unlinked  = 0;
    fp->orphan_owner_next = NULL;
    fp->open_count = 0;
    vn->fs_data   = fp;

    /* Lookup holds the metadata lock in read mode: another cold lookup can
     * publish this inode between our initial miss and allocation. Use the
     * cache's canonical winner, never an uncached alias with independent
     * open_count/unlinked state. A full cache must fail rather than alias. */
    vnode_t *canonical = ext4_vnode_cache_insert(sb, ino, vn);
    if (canonical != vn)
        vnode_put(vn);
    if (!canonical)
        return -ENOMEM;
    *out = canonical;
    return 0;
}

/* ================================================================
 * Mount / Unmount
 * ================================================================ */

/* After journal open, the cache hook owns a reference to this context.
 * Mount failure must obey the same close-before-free rule as unmount. */
static void ext4_mount_discard(ext4_sb_info_t *sb)
{
    int ret = ext4_journal_close(sb);
    if (ret < 0) {
        /* Failed transactions can still own dirty pages and the sync hook.
         * Preserve the whole owner until its journal can safely retire. */
        printf("[EXT4] retaining failed mount context for journal safety (%d)\n",
               ret);
        return;
    }
    bcache_set_sync_hook(sb->bc, NULL, NULL);
    kfree(sb->block_alloc_hints);
    kfree(sb->inode_alloc_hints);
    kfree(sb->group_descs);
    kfree(sb);
}

vnode_t *ext4_mount_flags(bcache_t *bc, int flags) {
    ext4_superblock_t sb;
    if (bcache_read_bytes(bc, 1024, &sb, sizeof(sb)) < 0) {
        printf("[EXT4] Failed to read superblock\n");
        return NULL;
    }

    if (sb.s_magic != EXT4_DISK_MAGIC) {
        printf("[EXT4] Bad magic: 0x%x (expected 0x%x)\n", sb.s_magic, EXT4_DISK_MAGIC);
        return NULL;
    }

    if (ext4_validate_journal_source(&sb) < 0) {
        printf("[EXT4] external or missing internal journal is unsupported\n");
        return NULL;
    }

    /* No-journal ext4 has no replay path.  A clean image is admitted as
     * before.  An image that was merely not shut down cleanly is admitted too,
     * because the legacy orphan chain is exactly the work the interrupted
     * session left and the recovery below finishes it -- refusing instead
     * makes every crash leave the image permanently unmountable.  An image
     * this driver already flagged with ERROR_FS stays refused: no mount-time
     * recovery can repair that. */
    int no_journal =
        !(sb.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL);
    if (no_journal && !ext4_state_admit(sb.s_state)) {
        if (!ext4_state_recoverable(sb.s_state) ||
            (flags & VFS_MOUNT_RDONLY)) {
            printf("[EXT4] refusing mount: no-journal filesystem state is not clean (0x%x)\n",
                   sb.s_state);
            return NULL;
        }
        printf("[EXT4] unclean no-journal image (state=0x%x); recovering orphans\n",
               sb.s_state);
    }

    if ((flags & VFS_MOUNT_RDONLY) &&
        (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER)) {
        printf("[EXT4] Read-only mount refused: filesystem needs journal recovery\n");
        return NULL;
    }
    /* ORPHAN_FILE alone only says the compatible inode table is allocated;
     * after clean unmount ORPHAN_PRESENT is clear and old kernels may mount
     * the image. Reject only active modern orphan-file state, whose records
     * are not the legacy s_last_orphan/i_dtime chain. */
    if (sb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT) {
        printf("[EXT4] active orphan_file recovery is unsupported\n");
        return NULL;
    }
    if ((flags & VFS_MOUNT_RDONLY) && sb.s_last_orphan != 0) {
        printf("[EXT4] read-only mount refused: legacy orphan recovery required\n");
        return NULL;
    }

    /* ---- fail-closed feature gate ----
     * This driver understands extents, 64-bit block counts, flex_bg,
     * linear directory scans and the narrow checksummed JBD2 recovery path
     * implemented in ext4_journal.c.  It cannot safely read meta_bg,
     * bigalloc, inline-data, casefold, encryption or MMP
     * filesystems.  Refuse to mount instead of silently misreading the
     * image (mirrors how Linux rejects unknown incompatible features with a
     * clear error).
     *
     * CSUM_SEED is benign here: it only changes how the (unchecked) metadata
     * checksum seed is derived, so it is allowed.  RO-compat flags
     * (sparse_super, large_file, gdt_csum, dir_nlink, extra_isize,
     * htree-index) are ubiquitous on modern mkfs.ext4 images and are safe:
     * sparse_super/htree do not change the block layout the linear walk
     * depends on, and csums are simply not written back.  They must NOT be
     * rejected, otherwise ordinary Linux-formatted images would refuse to
     * mount (a regression). */
    {
        uint32_t ino = sb.s_feature_incompat;
        uint32_t unsupported_incompat = ino & ~(EXT4_FEATURE_INCOMPAT_FILETYPE |
                                                EXT4_FEATURE_INCOMPAT_EXTENTS |
                                                EXT4_FEATURE_INCOMPAT_64BIT |
                                                EXT4_FEATURE_INCOMPAT_FLEX_BG |
                                                EXT4_FEATURE_INCOMPAT_CSUM_SEED |
                                                EXT4_FEATURE_INCOMPAT_RECOVER);
        if (unsupported_incompat) {
            printf("[EXT4] Unsupported incompat features: 0x%x "
                   "(unsupported: 0x%x)\n", ino, unsupported_incompat);
            return NULL;
        }
    }

    if (sb.s_log_block_size > 6 || !sb.s_blocks_per_group ||
        !sb.s_inodes_per_group || !sb.s_inodes_count) {
        printf("[EXT4] Invalid superblock geometry\n");
        return NULL;
    }
    uint32_t expected_first_data_block = sb.s_log_block_size == 0 ? 1 : 0;
    if (sb.s_first_data_block != expected_first_data_block) {
        printf("[EXT4] Invalid first data block for block size\n");
        return NULL;
    }
    if (sb.s_log_cluster_size != sb.s_log_block_size) {
        printf("[EXT4] Bigalloc cluster geometry is unsupported\n");
        return NULL;
    }

    uint32_t block_size = 1024U << sb.s_log_block_size;
    uint32_t desc_size = 32;
    if (sb.s_rev_level == EXT4_DYNAMIC_REV && sb.s_desc_size >= 32)
        desc_size = sb.s_desc_size;

    uint32_t inode_size = sb.s_rev_level == EXT4_DYNAMIC_REV ?
                          sb.s_inode_size : EXT4_INODE_SIZE_STATIC;
    if (inode_size < EXT4_INODE_SIZE_STATIC || inode_size > block_size ||
        (inode_size & (inode_size - 1))) {
        printf("[EXT4] Invalid inode size: %u\n", inode_size);
        return NULL;
    }
    if ((sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) &&
        (sb.s_rev_level != EXT4_DYNAMIC_REV || sb.s_desc_size < 64)) {
        printf("[EXT4] 64-bit filesystem requires 64-byte descriptors\n");
        return NULL;
    }
    if (!(sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) &&
        (sb.s_blocks_count_hi || sb.s_r_blocks_count_hi)) {
        printf("[EXT4] High block counts without 64-bit feature\n");
        return NULL;
    }

    uint64_t blocks_count = (uint64_t)sb.s_blocks_count_lo |
                            ((uint64_t)sb.s_blocks_count_hi << 32);
    uint64_t reserved_blocks = (uint64_t)sb.s_r_blocks_count_lo |
                               ((uint64_t)sb.s_r_blocks_count_hi << 32);
    if (blocks_count <= sb.s_first_data_block || desc_size > block_size ||
        (desc_size & 7) || reserved_blocks > blocks_count ||
        sb.s_blocks_per_group > block_size * 8 ||
        sb.s_inodes_per_group > block_size * 8 ||
        (desc_size < sizeof(ext4_group_desc_t) &&
         (sb.s_blocks_per_group > 0xffffU ||
          sb.s_inodes_per_group > 0xffffU))) {
        printf("[EXT4] Invalid block-group geometry\n");
        return NULL;
    }
    uint64_t data_blocks = blocks_count - sb.s_first_data_block;
    uint64_t groups64 = data_blocks / sb.s_blocks_per_group +
                        (data_blocks % sb.s_blocks_per_group != 0);
    uint64_t inode_groups = sb.s_inodes_count / sb.s_inodes_per_group +
                            (sb.s_inodes_count % sb.s_inodes_per_group != 0);
    if (!groups64 || groups64 > 0xffffffffULL || inode_groups != groups64) {
        printf("[EXT4] Inconsistent block-group counts\n");
        return NULL;
    }
    uint32_t groups = (uint32_t)groups64;

    uint64_t gd_start = block_size == 1024 ? 2048ULL :
                        ((uint64_t)sb.s_first_data_block + 1) * block_size;
    if (blocks_count > ~0ULL / block_size) {
        printf("[EXT4] Filesystem byte size overflows\n");
        return NULL;
    }
    uint64_t fs_bytes = blocks_count * block_size;
    uint64_t gd_bytes = groups64 * desc_size;
    if (gd_start > fs_bytes || gd_bytes > fs_bytes - gd_start ||
        groups64 > (uint64_t)((size_t)-1) / sizeof(ext4_group_desc_t)) {
        printf("[EXT4] Group descriptor table exceeds filesystem\n");
        return NULL;
    }
    if (bc->dev && bc->dev->capacity && bc->dev->sector_size &&
        bc->dev->capacity <= ~0ULL / bc->dev->sector_size &&
        fs_bytes > bc->dev->capacity * bc->dev->sector_size) {
        printf("[EXT4] Filesystem exceeds block device capacity\n");
        return NULL;
    }

    ext4_sb_info_t *esi = (ext4_sb_info_t *)kmalloc(sizeof(ext4_sb_info_t));
    if (!esi) {
        printf("[EXT4] Failed to allocate sb_info\n");
        return NULL;
    }
    memset(esi, 0, sizeof(*esi));
    mutex_init(&esi->alloc_lock);
    rw_mutex_init(&esi->metadata_lock);
    spin_init(&esi->negative_lock);

    esi->inodes_count = sb.s_inodes_count;
    esi->first_ino = sb.s_first_ino >= 11 ? sb.s_first_ino : 11;

    esi->blocks_count = blocks_count;
    esi->reserved_blocks_count = reserved_blocks;
    esi->block_size   = block_size;
    esi->blocks_per_group = sb.s_blocks_per_group;
    esi->inodes_per_group = sb.s_inodes_per_group;
    esi->inode_size   = inode_size;
    esi->first_data_block = sb.s_first_data_block;
    esi->groups_count = groups;
    esi->addr_per_block = block_size / 4;
    esi->desc_size     = desc_size;
    esi->s_feature_incompat = sb.s_feature_incompat;
    esi->s_feature_ro_compat = sb.s_feature_ro_compat;
    memcpy(esi->s_uuid, sb.s_uuid, sizeof(esi->s_uuid));
    esi->bc           = bc;

    esi->block_group_desc_table_byte = gd_start;

    size_t gd_total = (size_t)groups * sizeof(ext4_group_desc_t);
    esi->group_descs = (ext4_group_desc_t *)kmalloc(gd_total);
    if (!esi->group_descs) {
        printf("[EXT4] Failed to allocate group descriptors\n");
        kfree(esi);
        return NULL;
    }
    if (ext4_read_group_descs(esi) < 0) {
        printf("[EXT4] Failed to read group descriptors\n");
        kfree(esi->group_descs);
        kfree(esi);
        return NULL;
    }

    /* Replay when either signal says so.  The feature bit is the fast path;
     * the journal superblock is authoritative and covers the crash window in
     * which the bit did not reach the device. */
    int journal_pending = ext4_journal_log_pending(
        esi, &sb, (flags & VFS_MOUNT_RDONLY) != 0);
    if (journal_pending < 0 ||
        ((flags & VFS_MOUNT_RDONLY) && journal_pending > 0 &&
         journal_pending != EXT4_JOURNAL_READONLY_LEGACY)) {
        printf("[EXT4] Journal state is not safe for this mount mode (%d)\n",
               journal_pending);
        kfree(esi->group_descs);
        kfree(esi);
        return NULL;
    }
    if ((sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) ||
        (journal_pending > 0 &&
         journal_pending != EXT4_JOURNAL_READONLY_LEGACY)) {
        int jret = ext4_journal_recover(esi, &sb);
        if (jret < 0) {
            printf("[EXT4] Refusing mount after journal recovery failure\n");
            kfree(esi->group_descs);
            kfree(esi);
            return NULL;
        }
        if (jret == EXT4_JOURNAL_DEFERRED)
            printf("[EXT4] Journal cleanup deferred; mounting with replayed "
                   "metadata from cache (writes will retry in background)\n");
        /* Journal replay can replace the primary group descriptor table.
         * Refresh the in-memory copy before allocation or inode lookup. */
        if (ext4_read_group_descs(esi) < 0) {
            printf("[EXT4] Failed to refresh group descriptors after recovery\n");
            kfree(esi->group_descs);
            kfree(esi);
            return NULL;
        }
    }

    /* Open the log for writing.  This is fail-closed: a journal whose
     * superblock we cannot parse, or which is non-empty without the recover
     * flag, refuses the mount instead of being ignored. */
    if (journal_pending != EXT4_JOURNAL_READONLY_LEGACY &&
        ext4_journal_open(esi, &sb) < 0) {
        printf("[EXT4] Refusing mount: the filesystem has a journal this "
               "kernel cannot use\n");
        kfree(esi->group_descs);
        kfree(esi);
        return NULL;
    }
    if (esi->journal)
        bcache_set_sync_hook(esi->bc, ext4_journal_sync_hook, esi);

    /* For no-journal filesystems, durably clear VALID_FS before any recovery
     * mutation or writable vnode escapes. A crash or later metadata failure
     * then makes the next RW mount fail closed instead of trusting volatile
     * quarantine state. */
    if (!esi->journal && !(flags & VFS_MOUNT_RDONLY)) {
        int state_ret = ext4_persist_state_transition(bc, EXT4_STATE_BEGIN);
        if (state_ret < 0) {
            printf("[EXT4] refusing writable mount: could not persist dirty state (%d)\n",
                   state_ret);
            ext4_mount_discard(esi);
            return NULL;
        }
        esi->mount_state_started = 1;
    }

    if (ext4_validate_group_counts(esi) < 0) {
        printf("[EXT4] Invalid per-group free counts or bitmap bounds\n");
        ext4_mount_discard(esi);
        return NULL;
    }

    esi->block_alloc_hints = (uint32_t *)kcalloc(groups, sizeof(uint32_t));
    esi->inode_alloc_hints = (uint32_t *)kcalloc(groups, sizeof(uint32_t));
    if (!esi->block_alloc_hints || !esi->inode_alloc_hints) {
        printf("[EXT4] Failed to allocate allocator hints\n");
        ext4_mount_discard(esi);
        return NULL;
    }

    /* Journal replay and writer initialization precede orphan processing.
     * Only after replay is it safe to interpret s_last_orphan and issue the
     * recovery metadata transaction. */
    int orphan_ret = (flags & VFS_MOUNT_RDONLY) ? 0 : ext4_orphan_recover(esi);
    if (orphan_ret < 0) {
        printf("[EXT4] refusing mount: orphan recovery failed (%d)\n", orphan_ret);
        ext4_mount_discard(esi);
        return NULL;
    }

    printf("[EXT4] Mounted: block_size=%u groups=%u inode_size=%u inodes/group=%u\n",
           block_size, groups, esi->inode_size, sb.s_inodes_per_group);

    ext4_inode_t root_inode;
    if (ext4_read_inode(esi, EXT4_ROOT_INO, &root_inode) < 0) {
        printf("[EXT4] Failed to read root inode\n");
        ext4_mount_discard(esi);
        return NULL;
    }

    vnode_t *root;
    if (ext4_make_vnode(esi, EXT4_ROOT_INO, &root_inode, VFS_FT_DIR, NULL, &root) < 0) {
        ext4_mount_discard(esi);
        return NULL;
    }
    root->parent = root;
    return root;
}

vnode_t *ext4_mount(bcache_t *bc) {
    return ext4_mount_flags(bc, 0);
}

int ext4_unmount(vnode_t *root) {
    if (!root || !root->fs_data) return 0;
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)root->fs_data;
    ext4_sb_info_t *esi = fp->sb;
    /* Drop all cache-owned vnode references for this filesystem; survivors
     * (still-open files) stay alive on their remaining references. Keep the
     * journal active while release() reaps last-link orphan records. */
    vnode_t *held[64];
    int held_count;
    do {
        held_count = 0;
        rw_mutex_write_lock(&esi->metadata_lock);
        uint64_t cache_flags = spin_lock_irqsave(&g_ext4_vcache_lock);
        ext4_vcache_init_locked();
        for (int i = 0; i < EXT4_VCACHE_MAX && held_count < 64; i++) {
            if (g_ext4_vcache[i].vn && g_ext4_vcache[i].sb == esi) {
                held[held_count++] = g_ext4_vcache[i].vn;
                ext4_vcache_free_slot_locked(i);
            }
        }
        spin_unlock_irqrestore(&g_ext4_vcache_lock, cache_flags);
        rw_mutex_write_unlock(&esi->metadata_lock);
        for (int i = 0; i < held_count; i++)
            vnode_put(held[i]);
    } while (held_count != 0);

    /* Commit only after vnode release has completed any last-link orphan
     * cleanup. Closing first would strand the durable orphan list after its
     * final in-memory reference disappeared. */
    ext4_journal_report(esi);
    int close_ret = ext4_journal_close(esi);
    if (close_ret < 0) {
        printf("[EXT4/JBD2] unmount refused: transaction remains live (%d)\n",
               close_ret);
        return close_ret;
    }
    bcache_set_sync_hook(esi->bc, NULL, NULL);
    int sync_ret = bcache_sync_checked(esi->bc);
    if (sync_ret < 0) return sync_ret;
    if (esi->mount_state_started) {
        if (ext4_is_inconsistent(esi)) return -117;
        int state_ret = ext4_persist_state_transition(esi->bc, EXT4_STATE_CLEAN);
        if (state_ret < 0) return state_ret;
        esi->mount_state_started = 0;
    }

    if (root->ops && root->ops->release) root->ops->release(root);
    if (esi->group_descs) {
        kfree(esi->group_descs);
        esi->group_descs = NULL;
    }
    kfree(esi->block_alloc_hints);
    kfree(esi->inode_alloc_hints);
    esi->block_alloc_hints = NULL;
    esi->inode_alloc_hints = NULL;
    kfree(esi);
    return 0;
}

/* Final system shutdown is not a namespace unmount: other tasks may still
 * hold root/cwd references, so freeing ext4_sb_info_t here would turn those
 * references into dangling pointers if firmware shutdown is delayed or
 * refused.  The system-wide VFS/MM gates stay closed after this succeeds.
 * Commit the journal, flush the cache, and persist VALID_FS, but retain the
 * live in-memory mount objects until reset. */
int ext4_shutdown_clean(vnode_t *root)
{
    if (!root || !root->fs_data)
        return 0;
    ext4_vnode_priv_t *fp = (ext4_vnode_priv_t *)root->fs_data;
    ext4_sb_info_t *esi = fp->sb;
    if (!esi || ext4_is_inconsistent(esi))
        return -117;

    /* The final shutdown gate has stopped VFS/MM writers and flushed file
     * data. Cached or mapped unlinked vnodes may still hold references, but
     * no task can use them again. Drain their on-disk orphan records before
     * marking CLEAN; otherwise e2fsck sees allocated zero-link inodes on a
     * supposedly clean filesystem after every desktop shutdown. */
    int ret = ext4_orphan_recover(esi);
    if (ret < 0)
        return ret;
    ret = ext4_journal_close(esi);
    if (ret < 0)
        return ret;
    bcache_t *bc = esi->bc;
    if (!bc)
        return -EIO;
    ret = bcache_sync_checked(bc);
    if (ret < 0)
        return ret;
    if (esi->mount_state_started) {
        ret = ext4_persist_state_transition(bc, EXT4_STATE_CLEAN);
        if (ret < 0)
            return ret;
        esi->mount_state_started = 0;
    }
    return 0;
}

/* ================================================================
 * VFS open hook: create vfile for an ext4 vnode
 * ================================================================ */
