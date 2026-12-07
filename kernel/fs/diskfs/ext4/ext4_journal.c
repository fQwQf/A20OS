#include "fs/ext4_internal.h"
#include "fs/ext4_journal.h"
#include "fs/block_cache.h"
#include "mm/slab.h"
#include "core/bootargs.h"
#include "core/defs.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/arch.h"
#include "core/timer.h"

/*
 * Minimal, fail-closed JBD2 for ext4's internal journal.
 *
 * Reading: replay a pre-existing, checksummed recovery log before the
 * filesystem becomes writable, then mark that log empty and clear
 * EXT4_FEATURE_INCOMPAT_RECOVER.  Unknown JBD2 formats are rejected instead of
 * being mounted unsafely.
 *
 * Writing: ordered data and log payloads reach stable storage before the
 * commit record. A recycled journal target keeps its cache hold and its
 * current data is logged until checkpoint retires the replayable prefix.
 */

#define JBD2_MAGIC_NUMBER             0xc03b3998U
#define JBD2_DESCRIPTOR_BLOCK         1U
#define JBD2_COMMIT_BLOCK             2U
#define JBD2_SUPERBLOCK_V2            4U
#define JBD2_REVOKE_BLOCK             5U

#define JBD2_FLAG_ESCAPE              0x1U
#define JBD2_FLAG_SAME_UUID           0x2U
#define JBD2_FLAG_DELETED             0x4U
#define JBD2_FLAG_LAST_TAG            0x8U
#define JBD2_KNOWN_TAG_FLAGS          0xfU

#define JBD2_FEATURE_COMPAT_CHECKSUM  0x1U
#define JBD2_FEATURE_INCOMPAT_REVOKE  0x1U
#define JBD2_FEATURE_INCOMPAT_64BIT   0x2U
#define JBD2_FEATURE_INCOMPAT_CSUM_V2 0x8U
#define JBD2_FEATURE_INCOMPAT_CSUM_V3 0x10U
#define JBD2_SUPPORTED_INCOMPAT       (JBD2_FEATURE_INCOMPAT_REVOKE | \
                                       JBD2_FEATURE_INCOMPAT_64BIT | \
                                       JBD2_FEATURE_INCOMPAT_CSUM_V3)

#define JBD2_CRC32C_CHKSUM            4U
#define JBD2_HEADER_BYTES             12U
#define JBD2_TAG3_BYTES               16U
#define JBD2_REVOKE_HEADER_BYTES      16U
#define JBD2_CHECKSUM_TAIL_BYTES      4U
#define JBD2_SUPERBLOCK_BYTES         1024U
#define JBD2_SUPERBLOCK_CHECKSUM_OFF  252U
#define JBD2_MAX_JOURNAL_BLOCKS       65536U

#ifdef CONFIG_UFSD_RUST_JBD2_POLICY
extern int a20_jbd2_allow_clean_legacy_readonly(
    int read_only, uint32_t compat, uint32_t incompat, uint32_t ro_compat,
    uint32_t checksum_type, uint32_t block_size, uint32_t maxlen,
    uint32_t first, uint32_t start, uint32_t fs_block_size,
    uint64_t inode_blocks);
#endif
/* s_sequence / s_start / s_head inside the journal superblock. */
#define JBD2_SB_SEQUENCE_OFF          24U
#define JBD2_SB_START_OFF             28U
#define JBD2_SB_HEAD_OFF              88U
/* Descriptor payload available for tags: one 12-byte header, a trailing
 * checksum, and 16 bytes of UUID per tag.  Capped below what that allows so a
 * transaction can never come within one block of not fitting. */
#define JBD2_MAX_TAGS_PER_DESCRIPTOR  240U
#define JBD2_MAX_RECORD_ACTIONS       255U

#define EXT4_SUPERBLOCK_CHECKSUM_OFF  1020U

enum jbd2_recovery_pass {
    JBD2_PASS_SCAN,
    JBD2_PASS_REVOKE,
    JBD2_PASS_REPLAY,
};

typedef struct jbd2_revoke_entry {
    uint64_t block;
    uint32_t sequence;
} jbd2_revoke_entry_t;

/* Shared reader/writer state.  Recovery uses one on the stack; the persistent
 * writer embeds it. */
typedef struct jbd2 {
    ext4_sb_info_t *fs;
    ext4_inode_t journal_inode;
    uint32_t block_size;
    uint32_t maxlen;
    uint32_t first;
    uint32_t start;
    uint32_t sequence;
    uint32_t end_sequence;
    uint32_t head;
    uint32_t incompat;
    uint32_t checksum_seed;
    uint32_t scan_revoke_records;
    uint32_t replayed_blocks;
    uint32_t revoke_hits;
    uint8_t uuid[16];
    uint8_t *meta;
    uint8_t *data;
    void *record_scratch;
    jbd2_revoke_entry_t *revokes;
    uint32_t revoke_count;
    uint32_t revoke_capacity;
} jbd2_t;

#ifdef CONFIG_UFSD_RUST_JBD2_RECORD
_Static_assert(sizeof(jbd2_record_action_t) == 16,
               "Rust JBD2 action ABI layout changed");
extern int a20_jbd2_parse_descriptor(const uint8_t *bytes, size_t len,
        uint32_t has_64bit, uint64_t filesystem_blocks,
        jbd2_record_action_t *output, size_t capacity, size_t *out_count);
extern int a20_jbd2_parse_revoke(const uint8_t *bytes, size_t len,
        size_t record_bytes, uint64_t filesystem_blocks, uint64_t *output,
        size_t capacity, size_t *out_count);
#endif

/* ---- writer state ----------------------------------------------------- */

enum jbd2_recover_state {
    JBD2_RECOVERY_CLEAN,
    JBD2_RECOVERY_PREPARED,
    JBD2_RECOVERY_ACTIVE,
    JBD2_RECOVERY_CLEARING,
};

enum jbd2_checkpoint_state {
    JBD2_CHECKPOINT_IDLE,
    JBD2_CHECKPOINT_HOME,
    JBD2_CHECKPOINT_CLEAR,
};

enum jbd2_target_kind {
    JBD2_METADATA_MOVABLE,
    JBD2_METADATA_FIXED,
    JBD2_METADATA_TIMESTAMP,
};

struct ext4_journal {
    jbd2_t     j;
    mutex_t    lock;
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    /* Rust owns the transaction block set, phase, and allocation lifetime. */
    void      *txn;
#else
    /* Physical filesystem blocks covered by the open transaction, in the
     * order they were first recorded. */
    uint64_t  *tx;
    uint32_t   tx_count;
    uint32_t   tx_capacity;
    int        txn_faulted;
    uint32_t   txn_phase; /* survives I/O failures after durable commit */
#endif
    enum jbd2_recover_state recovery;
    enum jbd2_checkpoint_state checkpoint;
    ext4_superblock_t recovery_superblock;
    uint32_t   live_blocks;
    uint32_t   checkpoint_limit;
    bool       has_data_metadata;
    bool       has_movable_metadata; /* spans commits until checkpoint */
    int        enabled;
    /* Log block the next transaction starts at.  Kept apart from j.start,
     * which is the *on-disk* pointer that recovery reads: while a transaction
     * is in flight the two differ, and mixing them up is how a log ends up
     * claiming a replay that nobody committed. */
    uint32_t   head;
    uint32_t   tags_per_descriptor;
    uint32_t   max_payload;
    uint64_t   commits;
    uint64_t   committed_blocks;
    uint32_t   last_commit_blocks; /* for post-checkpoint crash diagnostics */
    uint8_t   *superblock; /* validated image owned by the journal writer */
    char       crash_point[24];
};

static uint32_t crc32c_table[256];
static int crc32c_table_ready;

#ifdef CONFIG_UFSD_RUST_JBD2_TXN
extern void *a20_jbd2_txn_new(uint32_t capacity);
extern void a20_jbd2_txn_free(void *txn);
extern int a20_jbd2_txn_record(void *txn, uint64_t block);
extern uint32_t a20_jbd2_txn_count(const void *txn);
extern int a20_jbd2_txn_block(const void *txn, uint32_t index, uint64_t *out);
extern int a20_jbd2_txn_clear(void *txn);
extern uint32_t a20_jbd2_txn_phase(const void *txn);
extern int a20_jbd2_txn_start_commit(void *txn);
extern int a20_jbd2_txn_mark_committed(void *txn);
extern int a20_jbd2_txn_poison(void *txn);
#define JBD2_TXN_COLLECTING 0U
#define JBD2_TXN_WRITING_LOG 1U
#define JBD2_TXN_FAULTED 5U

static uint32_t jbd2_txn_count(const ext4_journal_t *ej)
{ return a20_jbd2_txn_count(ej->txn); }

static int jbd2_txn_block(const ext4_journal_t *ej, uint32_t i, uint64_t *out)
{ return a20_jbd2_txn_block(ej->txn, i, out); }

static int jbd2_txn_clear(ext4_journal_t *ej)
{ return a20_jbd2_txn_clear(ej->txn); }

static uint32_t jbd2_txn_phase(const ext4_journal_t *ej)
{ return a20_jbd2_txn_phase(ej->txn); }
#else
static uint32_t jbd2_txn_count(const ext4_journal_t *ej)
{ return ej->tx_count; }

#define JBD2_TXN_COLLECTING 0U
#define JBD2_TXN_WRITING_LOG 1U
#define JBD2_TXN_FAULTED 5U

static int jbd2_txn_block(const ext4_journal_t *ej, uint32_t i, uint64_t *out)
{
    if (i >= ej->tx_count || !out) return -EINVAL;
    *out = ej->tx[i];
    return 0;
}

static int jbd2_txn_clear(ext4_journal_t *ej)
{ ej->tx_count = 0; ej->txn_phase = JBD2_TXN_COLLECTING; return 0; }

static uint32_t jbd2_txn_phase(const ext4_journal_t *ej)
{ return ej->txn_faulted ? JBD2_TXN_FAULTED : ej->txn_phase; }
#endif

static uint32_t get_be32(const void *ptr)
{
    const uint8_t *p = (const uint8_t *)ptr;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t get_be64(const void *ptr)
{
    const uint8_t *p = (const uint8_t *)ptr;
    return ((uint64_t)get_be32(p) << 32) | get_be32(p + 4);
}

static void put_be32(void *ptr, uint32_t value)
{
    uint8_t *p = (uint8_t *)ptr;
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void put_le32(void *ptr, uint32_t value)
{
    uint8_t *p = (uint8_t *)ptr;
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void crc32c_init_table(void)
{
    if (crc32c_table_ready)
        return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0x82f63b78U : 0U);
        crc32c_table[i] = crc;
    }
    crc32c_table_ready = 1;
}

uint32_t ext4_crc32c(uint32_t seed, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = seed;
    crc32c_init_table();
    while (len--)
        crc = crc32c_table[(crc ^ *p++) & 0xffU] ^ (crc >> 8);
    return crc;
}

static uint32_t jbd2_advance(const jbd2_t *j, uint32_t block)
{
    block++;
    return block == j->maxlen ? j->first : block;
}

static uint32_t jbd2_advance_n(const jbd2_t *j, uint32_t block, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        block = jbd2_advance(j, block);
    return block;
}

static int jbd2_read_block(jbd2_t *j, uint32_t logical, void *buffer)
{
    if (logical >= j->maxlen)
        return -EINVAL;
    uint64_t physical = ext4_block_map(j->fs, &j->journal_inode, logical);
    if (!physical || physical >= j->fs->blocks_count)
        return -EIO;
    if (bcache_read_bytes(j->fs->bc, physical * j->block_size,
                          buffer, j->block_size) < 0)
        return -EIO;
    return 0;
}

static int jbd2_write_block(jbd2_t *j, uint32_t logical,
                            const void *buffer)
{
    if (logical >= j->maxlen)
        return -EINVAL;
    uint64_t physical = ext4_block_map(j->fs, &j->journal_inode, logical);
    if (!physical || physical >= j->fs->blocks_count)
        return -EIO;
    if (bcache_write_bytes(j->fs->bc, physical * j->block_size,
                           buffer, j->block_size) < 0)
        return -EIO;
    return 0;
}

static int jbd2_metadata_checksum_ok(jbd2_t *j, uint8_t *block)
{
    uint32_t offset = j->block_size - JBD2_CHECKSUM_TAIL_BYTES;
    uint32_t stored = get_be32(block + offset);
    put_be32(block + offset, 0);
    uint32_t calculated = ext4_crc32c(j->checksum_seed, block, j->block_size);
    put_be32(block + offset, stored);
    return calculated == stored;
}

static int jbd2_commit_checksum_ok(jbd2_t *j, uint8_t *block)
{
    uint32_t stored = get_be32(block + 16);
    put_be32(block + 16, 0);
    uint32_t calculated = ext4_crc32c(j->checksum_seed, block, j->block_size);
    put_be32(block + 16, stored);
    return calculated == stored;
}

/* A data block's checksum is carried by its descriptor tag and covers the
 * block image exactly as it is logged.  Nothing is written into the block
 * itself: its last four bytes belong to the filesystem -- they are inside a
 * block bitmap's hashed area, for one -- so a checksum parked there would be
 * replayed straight back into the filesystem block and desynchronise it from
 * the group descriptor that carries the matching value. */
static uint32_t jbd2_data_checksum(jbd2_t *j, const uint8_t *block,
                                   uint32_t sequence)
{
    uint8_t encoded_sequence[4];
    put_be32(encoded_sequence, sequence);
    uint32_t crc = ext4_crc32c(j->checksum_seed, encoded_sequence,
                               sizeof(encoded_sequence));
    return ext4_crc32c(crc, block, j->block_size);
}

static int jbd2_data_checksum_ok(jbd2_t *j, const uint8_t *block,
                                 uint32_t sequence, uint32_t stored)
{
    return jbd2_data_checksum(j, block, sequence) == stored;
}

static int jbd2_tid_geq(uint32_t left, uint32_t right)
{
    return (int32_t)(left - right) >= 0;
}

static int jbd2_set_revoke(jbd2_t *j, uint64_t block,
                           uint32_t sequence)
{
    for (uint32_t i = 0; i < j->revoke_count; i++) {
        if (j->revokes[i].block != block)
            continue;
        if (jbd2_tid_geq(sequence, j->revokes[i].sequence))
            j->revokes[i].sequence = sequence;
        return 0;
    }
    if (j->revoke_count >= j->revoke_capacity)
        return -EINVAL;
    j->revokes[j->revoke_count].block = block;
    j->revokes[j->revoke_count].sequence = sequence;
    j->revoke_count++;
    return 0;
}

static int jbd2_is_revoked(jbd2_t *j, uint64_t block,
                           uint32_t sequence)
{
    for (uint32_t i = 0; i < j->revoke_count; i++) {
        if (j->revokes[i].block == block &&
            jbd2_tid_geq(j->revokes[i].sequence, sequence))
            return 1;
    }
    return 0;
}

static int jbd2_process_revoke(jbd2_t *j, uint8_t *block,
                               uint32_t sequence,
                               enum jbd2_recovery_pass pass)
{
    if (!jbd2_metadata_checksum_ok(j, block))
        return -EIO;
    uint32_t record_bytes = (j->incompat & JBD2_FEATURE_INCOMPAT_64BIT) ? 8U : 4U;
#ifdef CONFIG_UFSD_RUST_JBD2_RECORD
    size_t records = 0;
    uint64_t *targets = (uint64_t *)j->record_scratch;
    int parsed = a20_jbd2_parse_revoke(
        block, j->block_size - JBD2_CHECKSUM_TAIL_BYTES, record_bytes,
        j->fs->blocks_count, targets, j->block_size / 4U, &records);
    if (parsed < 0)
        return parsed;
    if (j->scan_revoke_records > j->maxlen ||
        (pass == JBD2_PASS_SCAN &&
         records > j->maxlen - j->scan_revoke_records))
        return -EINVAL;
    if (pass == JBD2_PASS_SCAN) {
        j->scan_revoke_records += (uint32_t)records;
        return 0;
    }
    if (pass != JBD2_PASS_REVOKE)
        return 0;
    for (size_t i = 0; i < records; i++) {
        int ret = jbd2_set_revoke(j, targets[i], sequence);
        if (ret < 0)
            return ret;
    }
    return 0;
#else
    uint32_t count = get_be32(block + 12);
    if (count < JBD2_REVOKE_HEADER_BYTES ||
        count > j->block_size - JBD2_CHECKSUM_TAIL_BYTES ||
        (count - JBD2_REVOKE_HEADER_BYTES) % record_bytes != 0)
        return -EINVAL;
    uint32_t records = (count - JBD2_REVOKE_HEADER_BYTES) / record_bytes;
    if (pass == JBD2_PASS_SCAN) {
        if (records > j->maxlen - j->scan_revoke_records)
            return -EINVAL;
        j->scan_revoke_records += records;
        return 0;
    }
    if (pass != JBD2_PASS_REVOKE)
        return 0;
    uint32_t offset = JBD2_REVOKE_HEADER_BYTES;
    for (uint32_t i = 0; i < records; i++, offset += record_bytes) {
        uint64_t target = record_bytes == 8 ? get_be64(block + offset) :
                                             get_be32(block + offset);
        if (target >= j->fs->blocks_count)
            return -EINVAL;
        int ret = jbd2_set_revoke(j, target, sequence);
        if (ret < 0)
            return ret;
    }
    return 0;
#endif
}

static int jbd2_process_descriptor(jbd2_t *j, uint8_t *descriptor,
                                   uint32_t sequence, uint32_t *log_block,
                                   uint32_t *consumed,
                                   enum jbd2_recovery_pass pass)
{
    if (!jbd2_metadata_checksum_ok(j, descriptor))
        return -EIO;
    uint32_t limit = j->block_size - JBD2_CHECKSUM_TAIL_BYTES;
#ifdef CONFIG_UFSD_RUST_JBD2_RECORD
    jbd2_record_action_t *actions = (jbd2_record_action_t *)j->record_scratch;
    size_t action_count = 0;
    int parsed = a20_jbd2_parse_descriptor(
        descriptor, limit, !!(j->incompat & JBD2_FEATURE_INCOMPAT_64BIT),
        j->fs->blocks_count, actions, JBD2_MAX_RECORD_ACTIONS,
        &action_count);
    if (parsed < 0)
        return parsed;
    for (size_t i = 0; i < action_count; i++) {
        uint64_t target = actions[i].target;
        uint32_t flags = actions[i].flags;
        uint32_t checksum = actions[i].checksum;
        /* DELETED still consumes and checks its corresponding log data block:
         * Linux and e2fsprogs recovery advance once per tag, without a
         * JBD2_FLAG_DELETED branch. Treating it as a zero-length tag shifts
         * every following action and rejects valid committed transactions. */
        if (*consumed >= j->maxlen)
            return -EINVAL;
        uint32_t data_log_block = *log_block;
        *log_block = jbd2_advance(j, *log_block);
        (*consumed)++;
        if (pass == JBD2_PASS_SCAN || pass == JBD2_PASS_REPLAY) {
            int ret = jbd2_read_block(j, data_log_block, j->data);
            if (ret < 0)
                return ret;
            if (!jbd2_data_checksum_ok(j, j->data, sequence, checksum))
                return -EIO;
        }
        if (pass == JBD2_PASS_REPLAY) {
            if (jbd2_is_revoked(j, target, sequence)) {
                j->revoke_hits++;
            } else {
                if (flags & JBD2_FLAG_ESCAPE)
                    put_be32(j->data, JBD2_MAGIC_NUMBER);
                if (bcache_write_bytes(j->fs->bc, target * j->block_size,
                                       j->data, j->block_size) < 0)
                    return -EIO;
                j->replayed_blocks++;
            }
        }
    }
    return 0;
#else
    uint32_t offset = JBD2_HEADER_BYTES;
    for (;;) {
        if (offset + JBD2_TAG3_BYTES > limit)
            return -EINVAL;
        uint64_t target = get_be32(descriptor + offset);
        uint32_t flags = get_be32(descriptor + offset + 4);
        if (j->incompat & JBD2_FEATURE_INCOMPAT_64BIT)
            target |= (uint64_t)get_be32(descriptor + offset + 8) << 32;
        uint32_t checksum = get_be32(descriptor + offset + 12);
        offset += JBD2_TAG3_BYTES;
        if (flags & ~JBD2_KNOWN_TAG_FLAGS)
            return -EINVAL;
        if (!(flags & JBD2_FLAG_SAME_UUID)) {
            if (offset + 16 > limit)
                return -EINVAL;
            /* JBD2 treats this as an opaque UUID slot; existing e2fsprogs
             * images may leave it zero even though the journal UUID is set. */
            offset += 16;
        }
        if (target >= j->fs->blocks_count)
            return -EINVAL;
        if (*consumed >= j->maxlen)
            return -EINVAL;
        uint32_t data_log_block = *log_block;
        *log_block = jbd2_advance(j, *log_block);
        (*consumed)++;

        if (pass == JBD2_PASS_SCAN || pass == JBD2_PASS_REPLAY) {
            int ret = jbd2_read_block(j, data_log_block, j->data);
            if (ret < 0) {
                    return ret;
            }
            if (!jbd2_data_checksum_ok(j, j->data, sequence, checksum)) {
                return -EIO;
            }
        }

        if (pass == JBD2_PASS_REPLAY) {
            if (jbd2_is_revoked(j, target, sequence)) {
                j->revoke_hits++;
            } else {
                if (flags & JBD2_FLAG_ESCAPE)
                    put_be32(j->data, JBD2_MAGIC_NUMBER);
                if (bcache_write_bytes(j->fs->bc, target * j->block_size,
                                       j->data, j->block_size) < 0)
                    return -EIO;
                j->replayed_blocks++;
            }
        }
        if (flags & JBD2_FLAG_LAST_TAG)
            return 0;
    }
#endif
}

/*
 * Walk the log from j->start, one pass per job: find the last committed
 * transaction (SCAN), collect revokes (REVOKE), replay (REPLAY).
 *
 * *truncated reports that the scan stopped because the log ends in something
 * that is not a complete, checksummed transaction.  That is the normal shape
 * of a log whose writer died mid-transaction, and it means the incomplete tail
 * is simply discarded -- so the scan treats it as the end of the log instead of
 * an error.  The replay passes never reach it: they stop as soon as they run
 * out of committed transactions.
 */
static int jbd2_run_pass(jbd2_t *j, enum jbd2_recovery_pass pass,
                         int *truncated)
{
    uint32_t log_block = j->start;
    uint32_t sequence = j->sequence;
    uint32_t head = j->start;
    uint32_t consumed = 0;

    while (consumed < j->maxlen) {
        if (pass != JBD2_PASS_SCAN && sequence == j->end_sequence)
            break;
        uint32_t metadata_log_block = log_block;
        int ret = jbd2_read_block(j, metadata_log_block, j->meta);
        if (ret < 0) {
            if (pass != JBD2_PASS_SCAN)
                return ret;
            if (truncated)
                *truncated = 1;
            break;
        }
        log_block = jbd2_advance(j, log_block);
        consumed++;

        uint32_t magic = get_be32(j->meta);
        uint32_t type = get_be32(j->meta + 4);
        uint32_t block_sequence = get_be32(j->meta + 8);
        if (magic != JBD2_MAGIC_NUMBER || block_sequence != sequence) {
            if (pass != JBD2_PASS_SCAN)
                return -EIO;
            if (truncated)
                *truncated = 1;
            break;
        }

        int ok = 1;
        switch (type) {
        case JBD2_DESCRIPTOR_BLOCK:
            ok = jbd2_process_descriptor(j, j->meta, sequence, &log_block,
                                         &consumed, pass) >= 0;
            break;
        case JBD2_REVOKE_BLOCK:
            ok = jbd2_process_revoke(j, j->meta, sequence, pass) >= 0;
            break;
        case JBD2_COMMIT_BLOCK:
            ok = jbd2_commit_checksum_ok(j, j->meta);
            if (ok) {
                sequence++;
                head = log_block;
            }
            break;
        default:
            ok = 0;
            break;
        }
        if (!ok) {
            if (pass != JBD2_PASS_SCAN)
                return -EIO;
            if (truncated)
                *truncated = 1;
            break;
        }
    }

    if (pass == JBD2_PASS_SCAN) {
        j->end_sequence = sequence;
        j->head = head;
        return 0;
    }
    return sequence == j->end_sequence ? 0 : -EIO;
}

static int jbd2_superblock_checksum_ok(uint8_t *block)
{
    uint32_t stored = get_be32(block + JBD2_SUPERBLOCK_CHECKSUM_OFF);
    put_be32(block + JBD2_SUPERBLOCK_CHECKSUM_OFF, 0);
    uint32_t calculated = ext4_crc32c(0xffffffffU, block,
                                 JBD2_SUPERBLOCK_BYTES);
    put_be32(block + JBD2_SUPERBLOCK_CHECKSUM_OFF, stored);
    return calculated == stored;
}

static int jbd2_load_superblock(jbd2_t *j)
{
    int ret = jbd2_read_block(j, 0, j->meta);
    if (ret < 0)
        return ret;
    if (get_be32(j->meta) != JBD2_MAGIC_NUMBER ||
        get_be32(j->meta + 4) != JBD2_SUPERBLOCK_V2)
        return -EINVAL;

    uint32_t compat = get_be32(j->meta + 36);
    j->incompat = get_be32(j->meta + 40);
    uint32_t ro_compat = get_be32(j->meta + 44);
    /* The journal-superblock CRC is defined for csum-v2/v3. Legacy v1
     * checksums live in transaction commit records, so this field cannot
     * reject its explicit clean/read-only fallback. */
    if ((j->incompat & (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                        JBD2_FEATURE_INCOMPAT_CSUM_V3)) &&
        !jbd2_superblock_checksum_ok(j->meta))
        return -EINVAL;
    if (compat & JBD2_FEATURE_COMPAT_CHECKSUM)
        return -EOPNOTSUPP;
    if (ro_compat || (j->incompat & ~JBD2_SUPPORTED_INCOMPAT) ||
        !(j->incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3))
        return -EOPNOTSUPP;
    if (j->meta[80] != JBD2_CRC32C_CHKSUM)
        return -EOPNOTSUPP;

    j->block_size = get_be32(j->meta + 12);
    j->maxlen = get_be32(j->meta + 16);
    j->first = get_be32(j->meta + 20);
    j->sequence = get_be32(j->meta + 24);
    j->start = get_be32(j->meta + 28);
    memcpy(j->uuid, j->meta + 48, sizeof(j->uuid));
    j->checksum_seed = ext4_crc32c(0xffffffffU, j->uuid, sizeof(j->uuid));

    if (j->block_size != j->fs->block_size || j->block_size != 4096 ||
        j->maxlen < 2 || j->maxlen > JBD2_MAX_JOURNAL_BLOCKS ||
        j->first < 1 || j->first >= j->maxlen ||
        (j->start && (j->start < j->first || j->start >= j->maxlen)) ||
        ext4_inode_size(&j->journal_inode) /
            j->block_size < j->maxlen)
        return -EINVAL;
    return 0;
}

static int jbd2_mark_empty(jbd2_t *j)
{
    int ret = jbd2_read_block(j, 0, j->meta);
    if (ret < 0)
        return ret;
    if (!jbd2_superblock_checksum_ok(j->meta))
        return -EIO;
    /* end_sequence is advanced after each valid commit, so it already is
     * the first transaction id available after the recovered log. */
    put_be32(j->meta + 24, j->end_sequence);
    put_be32(j->meta + 28, 0);
    put_be32(j->meta + 88, j->head);
    put_be32(j->meta + JBD2_SUPERBLOCK_CHECKSUM_OFF, 0);
    uint32_t checksum = ext4_crc32c(0xffffffffU, j->meta,
                               JBD2_SUPERBLOCK_BYTES);
    put_be32(j->meta + JBD2_SUPERBLOCK_CHECKSUM_OFF, checksum);
    return jbd2_write_block(j, 0, j->meta);
}

/*
 * Update the primary superblock's recovery flag in cache. The writer takes
 * its first snapshot before any transaction can hold allocation counters.
 *
 * The metadata_csum checksum covering the first 1020 bytes is verified on the
 * way in and recomputed on the way out, so a superblock we did not understand
 * is never silently rewritten.
 */
static int ext4_set_recover_feature(jbd2_t *j, ext4_superblock_t *disk_sb,
                                    int set)
{
    ext4_superblock_t updated;
    if (bcache_read_bytes(j->fs->bc, 1024, &updated,
                          sizeof(updated)) < 0)
        return -EIO;
    if (updated.s_magic != EXT4_DISK_MAGIC)
        return -EINVAL;
    uint8_t *raw = (uint8_t *)&updated;
    if (updated.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
        uint32_t stored = (uint32_t)raw[EXT4_SUPERBLOCK_CHECKSUM_OFF] |
                          ((uint32_t)raw[EXT4_SUPERBLOCK_CHECKSUM_OFF + 1] << 8) |
                          ((uint32_t)raw[EXT4_SUPERBLOCK_CHECKSUM_OFF + 2] << 16) |
                          ((uint32_t)raw[EXT4_SUPERBLOCK_CHECKSUM_OFF + 3] << 24);
        uint32_t calculated = ext4_crc32c(0xffffffffU, raw,
                                     EXT4_SUPERBLOCK_CHECKSUM_OFF);
        if (stored != calculated)
            return -EIO;
    }
    if (set)
        updated.s_feature_incompat |= EXT4_FEATURE_INCOMPAT_RECOVER;
    else
        updated.s_feature_incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER;
    if (updated.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
        uint32_t checksum = ext4_crc32c(0xffffffffU, raw,
                                   EXT4_SUPERBLOCK_CHECKSUM_OFF);
        put_le32(raw + EXT4_SUPERBLOCK_CHECKSUM_OFF, checksum);
    }
    if (bcache_write_bytes(j->fs->bc, 1024, &updated,
                           sizeof(updated)) < 0)
        return -EIO;
    *disk_sb = updated;
    j->fs->s_feature_incompat = updated.s_feature_incompat;
    return 0;
}

int ext4_journal_recover(ext4_sb_info_t *fs, ext4_superblock_t *disk_sb)
{
    if (!fs || !disk_sb ||
        !(disk_sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) ||
        !disk_sb->s_journal_inum)
        return -EINVAL;

    jbd2_t j;
    memset(&j, 0, sizeof(j));
    j.fs = fs;
    int ret = ext4_read_inode(fs, disk_sb->s_journal_inum,
                              &j.journal_inode);
    if (ret < 0)
        return ret;

    /* The published reference images use 4 KiB journal blocks.  Allocate before
     * reading the superblock because the ext4 block size is already known. */
    j.block_size = fs->block_size;
    uint64_t journal_blocks = ext4_inode_size(&j.journal_inode) /
                              j.block_size;
    if (journal_blocks < 2 || journal_blocks > JBD2_MAX_JOURNAL_BLOCKS)
        return -EINVAL;
    /* Bootstrap the bounds check used to read logical block zero.  The
     * on-disk s_maxlen replaces this value after its checksum is verified. */
    j.maxlen = (uint32_t)journal_blocks;
    j.meta = (uint8_t *)kmalloc(j.block_size);
    j.data = (uint8_t *)kmalloc(j.block_size);
#ifdef CONFIG_UFSD_RUST_JBD2_RECORD
    j.record_scratch = kmalloc((size_t)j.block_size * 2U);
#endif
    if (!j.meta || !j.data
#ifdef CONFIG_UFSD_RUST_JBD2_RECORD
        || !j.record_scratch
#endif
    ) {
        ret = -ENOMEM;
        goto out;
    }

    ret = jbd2_load_superblock(&j);
    if (ret < 0)
        goto out;

    if (!j.start) {
        j.end_sequence = j.sequence;
        j.head = get_be32(j.meta + 88);
        if (j.head < j.first || j.head >= j.maxlen)
            j.head = j.first;
        kdebug("[EXT4/JBD2] journal already empty; clearing stale recover flag\n");
    } else {
        kdebug("[EXT4/JBD2] recovery start=%u sequence=%u blocks=%u features=0x%x\n",
               j.start, j.sequence, j.maxlen, j.incompat);
        int truncated = 0;
        ret = jbd2_run_pass(&j, JBD2_PASS_SCAN, &truncated);
        if (ret < 0)
            goto out;
        if (truncated)
            kdebug("[EXT4/JBD2] log ends in an incomplete transaction; "
                   "discarding it\n");
        if (j.scan_revoke_records) {
            j.revoke_capacity = j.scan_revoke_records;
            j.revokes = (jbd2_revoke_entry_t *)kmalloc(
                (size_t)j.revoke_capacity * sizeof(*j.revokes));
            if (!j.revokes) {
                ret = -ENOMEM;
                goto out;
            }
        }
        ret = jbd2_run_pass(&j, JBD2_PASS_REVOKE, NULL);
        if (ret < 0)
            goto out;
        ret = jbd2_run_pass(&j, JBD2_PASS_REPLAY, NULL);
        if (ret < 0)
            goto out;
        ret = bcache_sync_checked(fs->bc);
        if (ret < 0) {
            /* Deferral is safe here: the on-disk journal still holds the
             * uncommitted transactions (mark_empty has not run), so the next
             * mount replays them again.  Replay is full-block blind writes,
             * therefore idempotent over any partially flushed prefix. */
            kwarn("[EXT4/JBD2] replay flush failed (%d); keeping replayed "
                  "blocks in cache and deferring journal cleanup\n", ret);
            ret = EXT4_JOURNAL_DEFERRED;
            goto out;
        }
        kdebug("[EXT4/JBD2] replay complete transactions=%u blocks=%u "
               "revokes=%u hits=%u head=%u\n",
               j.end_sequence - j.sequence, j.replayed_blocks,
               j.revoke_count, j.revoke_hits, j.head);
    }

    ret = jbd2_mark_empty(&j);
    if (ret < 0)
        goto out;
    ret = bcache_sync_checked(fs->bc);
    if (ret < 0) {
        /* All replayed blocks are already durable (the post-replay sync
         * succeeded), so the emptied journal superblock may reach the disk
         * at any later time without risking inconsistency.  If it never
         * does, the next mount simply replays the same transactions. */
        kwarn("[EXT4/JBD2] mark-empty flush failed (%d); deferring\n", ret);
        ret = EXT4_JOURNAL_DEFERRED;
        goto out;
    }
    ret = ext4_set_recover_feature(&j, disk_sb, 0);
    if (ret < 0)
        goto out;
    ret = bcache_sync_checked(fs->bc);
    if (ret < 0) {
        /* Worst case on disk: empty journal with the recover flag still
         * set, which the next mount handles through the already-empty
         * path. */
        kwarn("[EXT4/JBD2] recover-flag flush failed (%d); deferring\n",
              ret);
        ret = EXT4_JOURNAL_DEFERRED;
        goto out;
    }
    kdebug("[EXT4/JBD2] journal marked empty and recover flag cleared\n");

out:
    if (ret < 0)
        kerr("[EXT4/JBD2] recovery failed: %d\n", ret);
    if (j.revokes)
        kfree(j.revokes);
    if (j.record_scratch)
        kfree(j.record_scratch);
    if (j.data)
        kfree(j.data);
    if (j.meta)
        kfree(j.meta);
    return ret;
}

/* =====================================================================
 * Writer: ordered-mode transactions
 * =====================================================================
 *
 * Writer durability boundaries:
 *   1. Ordered data, recovery flag, journal start, descriptor and payload.
 *   2. Commit record. Recovery can now replay the complete transaction.
 *   3. Checkpoint. Hold home metadata until the commit record is durable.
 *   4. Empty journal and clear the recovery flag. Home metadata is already
 *      durable, so either of these writes can reach disk first.
 *
 * Log writes bypass the cache. The ordered data flush also covers direct
 * writes sent to the same device before it. Held metadata stays out of that
 * flush, including the superblock if it was journaled.
 */

/* The point the next commit should die at, or "" for none.  Two sources set
 * it: a20.journal_crash= on the command line (handy interactively) and
 * /proc/a20/journal (which is what the crash-consistency gate uses, because
 * not every machine hands QEMU's -append to the kernel -- LoongArch's virt
 * board creates an empty /chosen and drops it).  The command line is copied
 * into the journal at open time so a mount-time decision cannot race a later
 * procfs write; the global is what the running commit consults. */
static char g_journal_crash_point[24];
static uint32_t journal_batch_override;  /* zero selects automatic batching */

/* The injection points, in the order a commit reaches them.  Kept as a table
 * rather than as string literals at the call sites so /proc/a20/journal can
 * reject a typo: a misspelled point would otherwise look armed and silently
 * never fire, which is exactly the failure this gate exists to rule out. */
static const char *const jbd2_crash_points[] = {
    "post-recover-flag",
    "post-journal",
    "post-commit",
    "post-checkpoint",
};

static int jbd2_crash_point_known(const char *point)
{
    for (size_t i = 0; i < sizeof(jbd2_crash_points) /
                        sizeof(jbd2_crash_points[0]); i++) {
        if (strcmp(jbd2_crash_points[i], point) == 0)
            return 1;
    }
    return 0;
}

int ext4_journal_crash_points_format(char *buf, size_t bufsz)
{
    if (!bufsz) return 0;
    int n = snprintf(buf, bufsz,
                     "batch_blocks: %u (0=auto)\ncrash_point: %s\npoints:",
                     __atomic_load_n(&journal_batch_override, __ATOMIC_RELAXED),
                     g_journal_crash_point[0] ? g_journal_crash_point : "none");
    if (n < 0)
        return 0;
    size_t off = (size_t)n < bufsz ? (size_t)n : bufsz - 1;
    for (size_t i = 0; i < sizeof(jbd2_crash_points) /
                        sizeof(jbd2_crash_points[0]) && off + 1 < bufsz; i++) {
        n = snprintf(buf + off, bufsz - off, " %s", jbd2_crash_points[i]);
        if (n < 0)
            break;
        off += (size_t)n < bufsz - off ? (size_t)n : bufsz - off - 1;
    }
    if (off + 1 < bufsz)
        buf[off++] = '\n';
    buf[off] = '\0';
    return (int)off;
}

int ext4_journal_set_batch(const char *value)
{
    uint32_t n = 0;
    if (strcmp(value, "auto") != 0) {
        for (; *value; value++) {
            if (*value < '0' || *value > '9' ||
                n > ((uint32_t)-1 - (unsigned)(*value - '0')) / 10)
                return -EINVAL;
            n = n * 10 + (*value - '0');
        }
        if (!n)
            return -EINVAL;
    }
    __atomic_store_n(&journal_batch_override, n, __ATOMIC_RELAXED);
    return 0;
}

int ext4_journal_set_crash_point(const char *point)
{
    if (!point)
        return -EINVAL;
    size_t len = strlen(point);
    if (len >= sizeof(g_journal_crash_point))
        return -EINVAL;
    if (len && !jbd2_crash_point_known(point))
        return -EINVAL;
    memcpy(g_journal_crash_point, point, len + 1);
    printf("[EXT4/JBD2] crash point set to '%s'\n", g_journal_crash_point);
    return 0;
}

const char *ext4_journal_crash_point(void)
{
    return g_journal_crash_point;
}

/* A soft batching threshold, checked between filesystem operations. Leave
 * headroom for one operation to exceed it without splitting its metadata. */
static uint32_t jbd2_commit_target(ext4_sb_info_t *fs, uint32_t limit)
{
    uint32_t budget = limit;
    if (fs->bc->page_pool_size > 0 && (uint32_t)fs->bc->page_pool_size < budget)
        budget = fs->bc->page_pool_size;
    uint32_t target = __atomic_load_n(&journal_batch_override, __ATOMIC_RELAXED);
    if (!target)
        target = budget / 4;
    else if (target > budget / 2)
        target = budget / 2;
    return target ? target : 1;
}

/* The hook guard must be active when the commit flushes its own cache. */
int ext4_journal_sync(ext4_sb_info_t *fs)
{
    if (fs && fs->journal && fs->bc->sync_hook == ext4_journal_sync_hook)
        return bcache_sync_checked(fs->bc);
    return ext4_journal_commit(fs);
}

int ext4_journal_before_update(ext4_sb_info_t *fs)
{
    ext4_journal_t *ej = fs->journal;
    if (!ej || !ej->enabled)
        return 0;
    mutex_lock(&ej->lock);
    int due = jbd2_txn_count(ej) >= jbd2_commit_target(fs, ej->max_payload) ||
              ej->checkpoint != JBD2_CHECKPOINT_IDLE;
    mutex_unlock(&ej->lock);
    if (!due)
        return 0;
    return ext4_journal_sync(fs);
}

int ext4_lock_update(ext4_sb_info_t *fs)
{
    rw_mutex_write_lock(&fs->metadata_lock);
    int ret = ext4_journal_before_update(fs);
    if (ret < 0)
        rw_mutex_write_unlock(&fs->metadata_lock);
    return ret;
}

/* halt the machine at a named point in the commit sequence.
 * The only way to be sure a crash-consistency claim is true is to actually
 * crash at each step and check what the next mount makes of the result. */
static bool jbd2_crash_armed(const ext4_journal_t *ej, const char *point)
{
    const char *armed = g_journal_crash_point[0] ? g_journal_crash_point
                                                 : ej->crash_point;
    return armed[0] && strcmp(armed, point) == 0;
}

static void jbd2_crash_point(ext4_journal_t *ej, const char *point)
{
    if (!jbd2_crash_armed(ej, point))
        return;
    printf("[EXT4/JBD2] crash injection at %s: halting\n", point);
    /* The transaction has already been retired at post-checkpoint, so report
     * the batch that was checkpointed rather than the now-empty collector. */
    uint32_t blocks = jbd2_txn_count(ej);
    if (!blocks)
        blocks = ej->last_commit_blocks;
    printf("[EXT4/JBD2] CRASH-INJECT %s blocks=%u sequence=%u\n", point,
           blocks, ej->j.sequence);
    /* The panic logger can write to disk. Stop at this durability boundary
     * without adding a crash record or invoking filesystem shutdown. */
    arch_local_irq_disable();
    firmware_shutdown();
    for (;;)
        arch_halt();
}

static int jbd2_physical_block(jbd2_t *j, uint32_t logical, uint64_t *out)
{
    if (logical >= j->maxlen) {
        kerr("[EXT4/JBD2] journal logical block out of range logical=%u "
             "maxlen=%u first=%u\n", logical, j->maxlen, j->first);
        return -EINVAL;
    }
    uint64_t physical = ext4_block_map(j->fs, &j->journal_inode, logical);
    if (!physical || physical >= j->fs->blocks_count)
        return -EIO;
    *out = physical;
    return 0;
}

static int jbd2_direct_flush(jbd2_t *j)
{
    block_dev_t *dev = j->fs->bc ? j->fs->bc->dev : NULL;
    if (!dev || !dev->flush)
        return -EOPNOTSUPP;
    return dev->flush(dev);
}

static int jbd2_direct_write(jbd2_t *j, uint32_t logical, const void *buffer)
{
    uint64_t physical;
    int ret = jbd2_physical_block(j, logical, &physical);
    if (ret < 0)
        return ret;
    block_dev_t *dev = j->fs->bc ? j->fs->bc->dev : NULL;
    if (!dev)
        return -EIO;
    /* The cached image of this log block is stale the moment it is written;
     * drop it so the next read goes to the device. */
    bcache_invalidate_page(j->fs->bc,
                           physical * j->block_size / PCACHE_PAGE_SIZE);
    int wrote = dev->write_sector(dev,
                                  physical * j->block_size / BCACHE_BLOCK_SIZE,
                                  (const void *)buffer,
                                  j->block_size / BCACHE_BLOCK_SIZE);
    return wrote < 0 ? wrote : 0;
}

static void jbd2_metadata_checksum_put(jbd2_t *j, uint8_t *block)
{
    uint32_t offset = j->block_size - JBD2_CHECKSUM_TAIL_BYTES;
    put_be32(block + offset, 0);
    put_be32(block + offset,
             ext4_crc32c(j->checksum_seed, block, j->block_size));
}

/* Pull one held block's current image out of the block cache.  It is
 * resident and dirty -- ext4_meta_write() put it there and the hold keeps it
 * from being evicted -- so this is the post-transaction content, which is
 * exactly what a replay has to reproduce. */
static int jbd2_metadata_image(ext4_journal_t *ej, uint64_t block, uint8_t *out)
{
    if (bcache_read_bytes(ej->j.fs->bc, block * ej->j.block_size,
                          out, ej->j.block_size) < 0)
        return -EIO;
    return 0;
}

static int jbd2_record_block(ext4_journal_t *ej, uint64_t block)
{
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    return a20_jbd2_txn_record(ej->txn, block);
#else
    for (uint32_t i = 0; i < ej->tx_count; i++)
        if (ej->tx[i] == block)
            return 0;
    if (ej->tx_count >= ej->tx_capacity)
        return -ENOSPC;
    ej->tx[ej->tx_count++] = block;
    return 0;
#endif
}

static int jbd2_meta_write(ext4_sb_info_t *fs, uint64_t byte_off,
                           const void *buf, size_t len, enum jbd2_target_kind kind)
{
    if (!fs) return -EINVAL;
    if (ext4_is_inconsistent(fs)) return -117;
    ext4_journal_t *ej = fs->journal;
    if (!ej || !ej->enabled)
        return bcache_write_bytes(fs->bc, byte_off, buf, len);
    if (len == 0)
        return 0;
    if (byte_off > ~(uint64_t)0 - (uint64_t)len)
        return -EINVAL;

    mutex_lock(&ej->lock);
    if (jbd2_txn_phase(ej) != JBD2_TXN_COLLECTING ||
        ej->checkpoint != JBD2_CHECKPOINT_IDLE) {
        mutex_unlock(&ej->lock);
        return -EIO;
    }
    if (ej->recovery == JBD2_RECOVERY_CLEAN ||
        ej->recovery == JBD2_RECOVERY_CLEARING) {
        /* Freeze the primary superblock before journaling counters in it.
         * It can then be published independently of their held cache page. */
        int ret = ext4_set_recover_feature(&ej->j, &ej->recovery_superblock, 1);
        if (ret < 0) {
            mutex_unlock(&ej->lock);
            return ret;
        }
        ej->recovery = JBD2_RECOVERY_PREPARED;
    }
    if (kind != JBD2_METADATA_TIMESTAMP)
        ej->has_data_metadata = true;
    if (kind == JBD2_METADATA_MOVABLE)
        ej->has_movable_metadata = true;
    int ret = bcache_write_held_bytes(fs->bc, byte_off, buf, len);
    if (ret == 0 && byte_off == 1024 && len == sizeof(ext4_superblock_t) &&
        !(((const ext4_superblock_t *)buf)->s_feature_incompat &
          EXT4_FEATURE_INCOMPAT_RECOVER)) {
        /* The first write may itself be a superblock image assembled
         * before we staged the recovery bit. Preserve its new counters
         * and recompute the checksum with the bit set. */
        ext4_superblock_t updated;
        ret = ext4_set_recover_feature(&ej->j, &updated, 1);
    }
    if (ret == 0) {
        /* Hold and record every filesystem block the write touched.  Doing
         * this under the journal lock is what closes the window in which a
         * concurrent commit could checkpoint metadata this write has just
         * made, but has not yet logged. */
        uint64_t first = byte_off / fs->block_size;
        uint64_t last = (byte_off + len - 1) / fs->block_size;
        for (uint64_t blk = first; blk <= last; blk++) {
            ret = jbd2_record_block(ej, blk);
            if (ret < 0)
                break;
        }
        if (ret < 0) {
            /* A transaction that cannot grow is refused rather than silently
             * shrunk: a commit missing a block would replay a filesystem whose
             * inode and bitmap disagree. */
            kerr("[EXT4/JBD2] transaction record failed offset=%llu rc=%d; "
                   "refusing further writes; retained held pages\n",
                   (unsigned long long)byte_off, ret);
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
            (void)a20_jbd2_txn_poison(ej->txn);
#else
            ej->txn_faulted = 1;
#endif
        }
    } else {
        kerr("[EXT4/JBD2] metadata write failed offset=%llu length=%llu rc=%d; transaction poisoned\n",
               (unsigned long long)byte_off, (unsigned long long)len, ret);
        /* A failed metadata mutation may have left earlier blocks from the
         * same filesystem operation dirty. Do not let a later commit claim a
         * partial transaction complete. */
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
        (void)a20_jbd2_txn_poison(ej->txn);
#else
        ej->txn_faulted = 1;
#endif
    }
    mutex_unlock(&ej->lock);
    return ret;
}

/* Ordered data normally goes straight to its home block. A block that
 * was directory or extent metadata may have been freed and reused while
 * its older image is still replayable. The checkpoint holds that block
 * in cache. Log its new contents in the transaction that supersedes it.
 * The journal lock covers both the hold lookup and the data write so a
 * commit cannot snapshot an earlier image and acknowledge the new data. */
int ext4_journal_write_data(ext4_sb_info_t *fs, uint64_t offset,
                            const void *buf, size_t len)
{
    ext4_journal_t *ej = fs->journal;
    if (!ej || !ej->enabled || !len)
        return bcache_write_bytes(fs->bc, offset, buf, len);
    uint64_t end;
    if (__builtin_add_overflow(offset, (uint64_t)len - 1, &end))
        return -EINVAL;
    mutex_lock(&ej->lock);
    int ret = -EIO;
    if (jbd2_txn_phase(ej) != JBD2_TXN_COLLECTING ||
        ej->checkpoint != JBD2_CHECKPOINT_IDLE)
        goto out;
    if (ej->has_movable_metadata) {
        for (uint64_t block = offset / PCACHE_PAGE_SIZE;
             block <= end / PCACHE_PAGE_SIZE; block++) {
            if (!bcache_page_is_held(fs->bc, block))
                continue;
            ret = jbd2_record_block(ej, block);
            if (ret < 0)
                goto out;
            ej->has_data_metadata = true;
        }
    }
    ret = bcache_write_bytes(fs->bc, offset, buf, len);
out:
    mutex_unlock(&ej->lock);
    return ret;
}

int ext4_journal_meta_write(ext4_sb_info_t *fs, uint64_t byte_off,
                            const void *buf, size_t len)
{
    return jbd2_meta_write(fs, byte_off, buf, len, JBD2_METADATA_MOVABLE);
}

int ext4_journal_fixed_write(ext4_sb_info_t *fs, uint64_t byte_off,
                             const void *buf, size_t len)
{
    return jbd2_meta_write(fs, byte_off, buf, len, JBD2_METADATA_FIXED);
}

int ext4_journal_time_write(ext4_sb_info_t *fs, uint64_t byte_off,
                            const void *buf, size_t len)
{
    return jbd2_meta_write(fs, byte_off, buf, len, JBD2_METADATA_TIMESTAMP);
}

bool ext4_journal_can_sync_data(ext4_sb_info_t *fs)
{
    ext4_journal_t *ej = fs->journal;
    if (!ej || !ej->enabled)
        return false;

    mutex_lock(&ej->lock);
    bool ready = jbd2_txn_phase(ej) == JBD2_TXN_COLLECTING &&
                 ej->checkpoint == JBD2_CHECKPOINT_IDLE &&
                 !ej->has_data_metadata;
    mutex_unlock(&ej->lock);
    return ready;
}

int ext4_journal_poison(ext4_sb_info_t *fs)
{
    ext4_journal_t *ej = fs ? fs->journal : NULL;
    if (!ej || !ej->enabled)
        return -EOPNOTSUPP;
    mutex_lock(&ej->lock);
    if (jbd2_txn_phase(ej) != JBD2_TXN_FAULTED)
        kerr("[EXT4/JBD2] poison caller=%p phase=%u blocks=%u\n",
               __builtin_return_address(0), jbd2_txn_phase(ej), jbd2_txn_count(ej));
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    int ret = a20_jbd2_txn_poison(ej->txn);
#else
    ej->txn_faulted = 1;
    int ret = 0;
#endif
    mutex_unlock(&ej->lock);
    return ret;
}

static int jbd2_format_descriptor(ext4_journal_t *ej, uint8_t *descriptor,
                                   uint32_t first, uint32_t count,
                                   uint8_t *payload)
{
    jbd2_t *j = &ej->j;
    uint8_t *block = descriptor;
    memset(block, 0, j->block_size);
    put_be32(block, JBD2_MAGIC_NUMBER);
    put_be32(block + 4, JBD2_DESCRIPTOR_BLOCK);
    put_be32(block + 8, j->sequence);

    uint32_t offset = JBD2_HEADER_BYTES;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t target;
        if (jbd2_txn_block(ej, first + i, &target) < 0)
            return -EIO;
        if (target >= j->fs->blocks_count) {
            kerr("[EXT4/JBD2] descriptor target out of range block=%llu "
                 "blocks=%llu index=%u\n",
                 (unsigned long long)target,
                 (unsigned long long)j->fs->blocks_count, i);
            return -EINVAL;
        }
        uint32_t flags = i ? JBD2_FLAG_SAME_UUID : 0;
        if (i == count - 1)
            flags |= JBD2_FLAG_LAST_TAG;
        uint8_t *image = payload ? payload + i * j->block_size : j->data;
        int ret = jbd2_metadata_image(ej, target, image);
        if (ret < 0)
            return ret;
        if (get_be32(image) == JBD2_MAGIC_NUMBER) {
            put_be32(image, 0);
            flags |= JBD2_FLAG_ESCAPE;
        }
        put_be32(block + offset, (uint32_t)target);
        put_be32(block + offset + 4, flags);
        put_be32(block + offset + 8, (uint32_t)(target >> 32));
        put_be32(block + offset + 12,
                 jbd2_data_checksum(j, image, j->sequence));
        offset += JBD2_TAG3_BYTES;
        if (!i) {
            memcpy(block + offset, j->uuid, sizeof(j->uuid));
            offset += sizeof(j->uuid);
        }
    }
    jbd2_metadata_checksum_put(j, block);
    return 0;
}

static int jbd2_write_transaction_data(ext4_journal_t *ej, uint32_t first_log,
                                       uint32_t start, uint32_t tx_count)
{
    jbd2_t *j = &ej->j;
    uint32_t logical = first_log;
    if (!tx_count)
        return 0;
    block_dev_t *dev = j->fs->bc ? j->fs->bc->dev : NULL;
    if (!dev || !dev->write_sector)
        return -EIO;

    /* USB BOT pays a command/data/status round trip for every write.  Journal
     * payload is normally contiguous: submit up to 128 KiB per command rather
     * than one command per metadata block.  Never cross a physical extent or
     * the log's ring boundary.  The caller still owns every durability barrier
     * and commits only after ALL payload writes have succeeded and flushed. */
    uint32_t capacity = (128U * 1024U) / j->block_size;
    if (capacity > tx_count)
        capacity = tx_count;
    uint8_t *batch = capacity > 1 ? kmalloc(capacity * j->block_size) : NULL;
    if (!batch)
        capacity = 1; /* Allocation pressure must not prevent a safe sync. */
    uint8_t *buffer = batch ? batch : j->data;
    uint32_t i = 0;
    int ret = 0;
    while (i < tx_count) {
        uint64_t first;
        ret = jbd2_physical_block(j, logical, &first);
        if (ret < 0)
            break;
        uint32_t count = 0;
        do {
            uint64_t target;
            if (jbd2_txn_block(ej, start + i, &target) < 0) {
                ret = -EIO;
                goto out;
            }
            uint8_t *image = buffer + count * j->block_size;
            ret = jbd2_metadata_image(ej, target, image);
            if (ret < 0)
                goto out;
            if (get_be32(image) == JBD2_MAGIC_NUMBER)
                put_be32(image, 0);
            count++;
            i++;
            uint32_t previous = logical;
            logical = jbd2_advance(j, logical);
            if (i == tx_count || count == capacity || logical <= previous)
                break;
            uint64_t next;
            ret = jbd2_physical_block(j, logical, &next);
            if (ret < 0)
                goto out;
            if (next != first + count)
                break;
        } while (1);
        for (uint32_t n = 0; n < count; n++)
            bcache_invalidate_page(j->fs->bc,
                (first + n) * j->block_size / PCACHE_PAGE_SIZE);
        ret = dev->write_sector(dev,
            first * j->block_size / BCACHE_BLOCK_SIZE, buffer,
            count * (j->block_size / BCACHE_BLOCK_SIZE));
        if (ret < 0)
            break;
    }
out:
    kfree(batch);
    return ret < 0 ? ret : 0;
}

/* A small descriptor and its payload usually occupy one physical run.
 * Build the checksums from the same snapshot submitted to the device. */
static int jbd2_write_log_group(ext4_journal_t *ej, uint32_t logical,
                                uint32_t first, uint32_t count)
{
    jbd2_t *j = &ej->j;
    block_dev_t *dev = j->fs->bc ? j->fs->bc->dev : NULL;
    if (!dev || !dev->write_sector)
        return -EIO;
    if (!count || count > ej->tags_per_descriptor) {
        kerr("[EXT4/JBD2] invalid descriptor count count=%u tags=%u\n",
             count, ej->tags_per_descriptor);
        return -EINVAL;
    }
    uint64_t physical;
    int ret = jbd2_physical_block(j, logical, &physical);
    if (ret < 0)
        return ret;
    /* Limit the snapshot to 64 KiB and keep ring wrap on the existing path. */
    uint32_t window = (64U * 1024U) / j->block_size;
    bool contiguous = count < window && count < j->maxlen - logical;
    for (uint32_t i = 1; contiguous && i <= count; i++) {
        uint64_t next;
        ret = jbd2_physical_block(j, logical + i, &next);
        if (ret < 0)
            return ret;
        contiguous = next == physical + i;
    }
    if (contiguous) {
        uint8_t *image = kmalloc((count + 1) * j->block_size);
        if (image) {
            ret = jbd2_format_descriptor(ej, image, first, count,
                                          image + j->block_size);
            if (ret == 0) {
                for (uint32_t i = 0; i <= count; i++)
                    bcache_invalidate_page(j->fs->bc,
                        (physical + i) * j->block_size / PCACHE_PAGE_SIZE);
                ret = dev->write_sector(dev,
                    physical * j->block_size / BCACHE_BLOCK_SIZE, image,
                    (count + 1) * (j->block_size / BCACHE_BLOCK_SIZE));
            }
            kfree(image);
            return ret < 0 ? ret : 0;
        }
    }

    ret = jbd2_format_descriptor(ej, j->meta, first, count, NULL);
    if (ret < 0)
        return ret;
    ret = jbd2_direct_write(j, logical, j->meta);
    if (ret < 0)
        return ret;
    return jbd2_write_transaction_data(ej, jbd2_advance(j, logical),
                                       first, count);
}

static int jbd2_write_commit(ext4_journal_t *ej, uint32_t logical)
{
    jbd2_t *j = &ej->j;
    uint8_t *block = j->meta;
    memset(block, 0, j->block_size);
    put_be32(block, JBD2_MAGIC_NUMBER);
    put_be32(block + 4, JBD2_COMMIT_BLOCK);
    put_be32(block + 8, j->sequence);
    /* Offset 12 would hold the revoke-table pointer in a journal that uses
     * one; zero means there is none, which is what the reader expects. */
    put_be32(block + 12, 0);
    put_be32(block + 16, 0);
    put_be32(block + 16, ext4_crc32c(j->checksum_seed, block, j->block_size));
    return jbd2_direct_write(j, logical, block);
}

/* Write the journal superblock through unbuffered I/O, optionally pointing
 * s_start at a transaction that is about to be committed. */
static int jbd2_write_journal_superblock(ext4_journal_t *ej, uint32_t start,
                                          uint32_t sequence, uint32_t head)
{
    /* Mount has validated this block. The writer owns it until close, so
     * retries can reconstruct it even after a failed write to the disk. */
    uint8_t *block = ej->superblock;
    put_be32(block + JBD2_SB_SEQUENCE_OFF, sequence);
    put_be32(block + JBD2_SB_START_OFF, start);
    put_be32(block + JBD2_SB_HEAD_OFF, head);
    put_be32(block + JBD2_SUPERBLOCK_CHECKSUM_OFF, 0);
    put_be32(block + JBD2_SUPERBLOCK_CHECKSUM_OFF,
             ext4_crc32c(0xffffffffU, block, JBD2_SUPERBLOCK_BYTES));
    return jbd2_direct_write(&ej->j, 0, block);
}

static void jbd2_arm_crash_point(ext4_journal_t *ej)
{
    if (g_journal_crash_point[0])
        return;
    const char *cmdline = bootargs_get();
    static const char key[] = "a20.journal_crash=";
    const char *p = cmdline;
    while (p && *p) {
        const char *tok = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (strncmp(tok, key, sizeof(key) - 1) == 0) {
            const char *v = tok + sizeof(key) - 1;
            size_t vlen = (size_t)(p - v);
            if (vlen >= sizeof(ej->crash_point))
                vlen = sizeof(ej->crash_point) - 1;
            memcpy(ej->crash_point, v, vlen);
            ej->crash_point[vlen] = '\0';
            if (!jbd2_crash_point_known(ej->crash_point)) {
                printf("[EXT4/JBD2] unknown crash point '%s', not armed\n",
                       ej->crash_point);
                ej->crash_point[0] = '\0';
                return;
            }
            printf("[EXT4/JBD2] crash injection armed at '%s'\n",
                   ej->crash_point);
            return;
        }
        while (*p == ' ' || *p == '\t')
            p++;
    }
}

int ext4_journal_open(ext4_sb_info_t *fs, const void *disk_sb_ptr)
{
    const ext4_superblock_t *disk_sb = (const ext4_superblock_t *)disk_sb_ptr;
    if (!fs || !disk_sb)
        return -EINVAL;
    if (!(disk_sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) ||
        !disk_sb->s_journal_inum)
        return 0;

    ext4_journal_t *ej = (ext4_journal_t *)kmalloc(sizeof(*ej));
    if (!ej)
        return -ENOMEM;
    memset(ej, 0, sizeof(*ej));
    mutex_init(&ej->lock);
    ej->j.fs = fs;
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    ej->txn = a20_jbd2_txn_new(JBD2_MAX_TAGS_PER_DESCRIPTOR);
    if (!ej->txn) {
#else
    ej->tx_capacity = JBD2_MAX_TAGS_PER_DESCRIPTOR;
    ej->tx = (uint64_t *)kmalloc(sizeof(uint64_t) * ej->tx_capacity);
    if (!ej->tx) {
#endif
        kfree(ej);
        return -ENOMEM;
    }
    int ret = ext4_read_inode(fs, disk_sb->s_journal_inum, &ej->j.journal_inode);
    if (ret < 0)
        goto fail;
    ej->j.block_size = fs->block_size;
    uint64_t journal_blocks = ext4_inode_size(&ej->j.journal_inode) /
                              ej->j.block_size;
    if (journal_blocks < 2 || journal_blocks > JBD2_MAX_JOURNAL_BLOCKS) {
        ret = -EINVAL;
        goto fail;
    }
    /* A log block is one filesystem block is one block-cache page.  Refuse
     * any other geometry rather than copy a 4 KiB page into every 1 KiB log
     * block and hope the reader notices. */
    if (fs->block_size != 4096) {
        kerr("[EXT4/JBD2] %u-byte filesystem blocks are not supported by "
               "the journal writer\n", fs->block_size);
        ret = -EOPNOTSUPP;
        goto fail;
    }
    ej->j.maxlen = (uint32_t)journal_blocks;
    ej->j.meta = (uint8_t *)kmalloc(ej->j.block_size);
    ej->j.data = (uint8_t *)kmalloc(ej->j.block_size);
    if (!ej->j.meta || !ej->j.data) {
        ret = -ENOMEM;
        goto fail;
    }
    ret = jbd2_load_superblock(&ej->j);
    if (ret < 0) {
        kerr("[EXT4/JBD2] journal superblock rejected (%d); refusing to "
               "mount a filesystem whose log we cannot read\n", ret);
        goto fail;
    }
    /* Recovery runs before the writer opens. A nonempty log here must
     * not be overwritten by a newly initialized transaction. */
    if (ej->j.start) {
        kerr("[EXT4/JBD2] journal not empty at mount (start=%u) with no "
               "recover flag; refusing to mount\n", ej->j.start);
        ret = -EIO;
        goto fail;
    }
    ej->superblock = kmalloc(ej->j.block_size);
    if (!ej->superblock) {
        ret = -ENOMEM;
        goto fail;
    }
    memcpy(ej->superblock, ej->j.meta, ej->j.block_size);
    /* Each descriptor contains (tag3, UUID) pairs. Leave space for a commit
     * and one unused ring block so even a wrapped log has an end. */
    ej->tags_per_descriptor = (ej->j.block_size - JBD2_HEADER_BYTES -
                               JBD2_CHECKSUM_TAIL_BYTES) /
                              (JBD2_TAG3_BYTES + 16);
    uint32_t ring = ej->j.maxlen - ej->j.first;
    if (ring < ej->tags_per_descriptor + 2) {
        ret = -EINVAL;
        goto fail;
    }
    /* Bound both recovery work and cache pins. The largest admitted
     * transaction must still fit after the longest retained prefix,
     * including its descriptors, commit record and one unused slot. */
    uint32_t reserve = 2 * (ej->tags_per_descriptor + 2);
    if (fs->bc->page_pool_size > (int)reserve && ring > reserve) {
        uint32_t cache_budget = (uint32_t)fs->bc->page_pool_size / 8;
        ej->checkpoint_limit = MIN(ring / 8, cache_budget);
    }
    uint32_t budget = ring - 2 - ej->checkpoint_limit;
    ej->max_payload = (uint64_t)budget * ej->tags_per_descriptor /
                      (ej->tags_per_descriptor + 1);
    if (!ej->max_payload) {
        ret = -EINVAL;
        goto fail;
    }
#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    void *txn = a20_jbd2_txn_new(ej->max_payload);
    if (!txn) {
        ret = -ENOMEM;
        goto fail;
    }
    a20_jbd2_txn_free(ej->txn);
    ej->txn = txn;
#else
    uint64_t *tx = kmalloc(sizeof(uint64_t) * ej->max_payload);
    if (!tx) {
        ret = -ENOMEM;
        goto fail;
    }
    kfree(ej->tx);
    ej->tx = tx;
    ej->tx_capacity = ej->max_payload;
#endif
    ej->head = get_be32(ej->j.meta + JBD2_SB_HEAD_OFF);
    if (ej->head < ej->j.first || ej->head >= ej->j.maxlen)
        ej->head = ej->j.first;
    ej->enabled = 1;
    fs->journal = ej;
    jbd2_arm_crash_point(ej);
    kdebug("[EXT4/JBD2] writer ready: %u log blocks, block %u, head %u, "
           "sequence %u\n", ej->j.maxlen, ej->j.block_size, ej->head,
           ej->j.sequence);
    return 0;

fail:
    if (ej->superblock)
        kfree(ej->superblock);
    if (ej->j.meta)
        kfree(ej->j.meta);
    if (ej->j.data)
        kfree(ej->j.data);
 #ifdef CONFIG_UFSD_RUST_JBD2_TXN
    if (ej->txn)
        a20_jbd2_txn_free(ej->txn);
 #else
    if (ej->tx)
        kfree(ej->tx);
 #endif
    kfree(ej);
    return ret;
}

static int ext4_journal_commit_policy(ext4_sb_info_t *fs, bool closing);

int ext4_journal_close(ext4_sb_info_t *fs)
{
    ext4_journal_t *ej = fs ? fs->journal : NULL;
    if (!ej)
        return 0;
    int ret = ext4_journal_commit_policy(fs, true);
    if (ret < 0)
        return ret;
    fs->journal = NULL;
    kfree(ej->superblock);
    if (ej->j.meta)
        kfree(ej->j.meta);
    if (ej->j.data)
        kfree(ej->j.data);
 #ifdef CONFIG_UFSD_RUST_JBD2_TXN
    if (ej->txn)
        a20_jbd2_txn_free(ej->txn);
 #else
    if (ej->tx)
        kfree(ej->tx);
 #endif
    kfree(ej);
    return 0;
}

int ext4_journal_pending(const ext4_sb_info_t *fs)
{
    const ext4_journal_t *ej = fs ? fs->journal : NULL;
    return ej && ej->enabled ? (int)jbd2_txn_count(ej) : 0;
}

void ext4_journal_report(ext4_sb_info_t *fs)
{
    ext4_journal_t *ej = fs ? fs->journal : NULL;
    if (!ej || !ej->enabled) {
        kdebug("[EXT4/JBD2] no writable journal on this filesystem\n");
        return;
    }
    kdebug("[EXT4/JBD2] commits=%llu blocks=%llu pending=%u head=%u "
           "sequence=%u recover_flag=%d\n",
           (unsigned long long)ej->commits,
           (unsigned long long)ej->committed_blocks, jbd2_txn_count(ej),
           ej->head, ej->j.sequence, ej->recovery != JBD2_RECOVERY_CLEAN);
}

/* Does the on-disk journal still hold a transaction?
 *
 * The needs_recovery feature is the cheap signal, but it is written by a
 * filesystem whose cache page the open transaction holds, so a crash can
 * leave a non-empty log without it.  Reading the journal superblock is the
 * authoritative answer, and the cost is one block read on a path that already
 * reads it during recovery. */
/*
 * Explicit read-only downgrade for a legacy (v1/v2) journal.
 *
 * The same decision is owned by user/svc/jbd2_legacy_policy.rs for the
 * user-space filesystem service.  The kernel build does not link that crate,
 * so keep an equivalent fallback here: without it the downgrade is compiled
 * out and a clean legacy image is refused in the kernel while the user-space
 * backend accepts it.  A legacy journal is never replayed -- a non-empty log
 * stays an explicit mount error.
 */
#ifndef CONFIG_UFSD_RUST_JBD2_POLICY
#define JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT 0x4U
#define JBD2_FEATURE_INCOMPAT_FAST_COMMIT  0x20U
static int jbd2_legacy_readonly_allowed_c(
    int read_only, uint32_t compat, uint32_t incompat, uint32_t ro_compat,
    uint32_t checksum_type, uint32_t block_size, uint32_t maxlen,
    uint32_t first, uint32_t start, uint32_t fs_block_size,
    uint64_t inode_blocks)
{
    const uint32_t known_base = JBD2_FEATURE_INCOMPAT_REVOKE |
                                JBD2_FEATURE_INCOMPAT_64BIT;
    if (!read_only || ro_compat != 0 || block_size != fs_block_size ||
        block_size != 4096U || maxlen < 2U || maxlen > 65536U ||
        (uint64_t)maxlen > inode_blocks || first < 1U || first >= maxlen ||
        start != 0 ||
        (incompat & (JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT |
                     JBD2_FEATURE_INCOMPAT_FAST_COMMIT)) != 0 ||
        (incompat & ~(known_base | JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                      JBD2_FEATURE_INCOMPAT_CSUM_V3)) != 0)
        return 0;

    int v1 = compat == JBD2_FEATURE_COMPAT_CHECKSUM &&
             (incompat & (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                          JBD2_FEATURE_INCOMPAT_CSUM_V3)) == 0;
    int v2 = compat == 0 && (incompat & JBD2_FEATURE_INCOMPAT_CSUM_V2) != 0 &&
             (incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) == 0 &&
             checksum_type == JBD2_CRC32C_CHKSUM;
    return v1 || v2;
}
#endif

static int jbd2_legacy_readonly_allowed(
    int read_only, uint32_t compat, uint32_t incompat, uint32_t ro_compat,
    uint32_t checksum_type, uint32_t block_size, uint32_t maxlen,
    uint32_t first, uint32_t start, uint32_t fs_block_size,
    uint64_t inode_blocks)
{
#ifdef CONFIG_UFSD_RUST_JBD2_POLICY
    return a20_jbd2_allow_clean_legacy_readonly(
               read_only, compat, incompat, ro_compat, checksum_type,
               block_size, maxlen, first, start, fs_block_size,
               inode_blocks) == 1;
#else
    return jbd2_legacy_readonly_allowed_c(
        read_only, compat, incompat, ro_compat, checksum_type, block_size,
        maxlen, first, start, fs_block_size, inode_blocks);
#endif
}

/* Linux can clear journal_checksum_v3 when loading an ext4 filesystem that
 * lacks metadata_csum, even on a normal "ro" mount. Only a demonstrably clean
 * filesystem with an empty, error-free, known unchecksummed internal journal
 * can be upgraded in place. This never reinterprets or discards a dirty log. */
static int jbd2_clean_unchecked_upgrade_allowed(const jbd2_t *j,
                                               const ext4_superblock_t *sb)
{
    const uint8_t *m = j->meta;
    uint32_t size = get_be32(m + 12), maxlen = get_be32(m + 16);
    uint32_t first = get_be32(m + 20), incompat = get_be32(m + 40);
    return sb->s_state == EXT4_VALID_FS && !sb->s_last_orphan &&
        !(sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) &&
        get_be32(m) == JBD2_MAGIC_NUMBER &&
        get_be32(m + 4) == JBD2_SUPERBLOCK_V2 &&
        !get_be32(m + 28) && !get_be32(m + 32) &&
        !get_be32(m + 36) && !get_be32(m + 44) &&
        !(incompat & ~(JBD2_FEATURE_INCOMPAT_REVOKE | JBD2_FEATURE_INCOMPAT_64BIT)) &&
        (m[80] == 0 || m[80] == JBD2_CRC32C_CHKSUM) &&
        !memcmp(m + 48, sb->s_uuid, 16) &&
        size == j->fs->block_size && size == 4096 &&
        maxlen >= 2 && maxlen <= JBD2_MAX_JOURNAL_BLOCKS &&
        first >= 1 && first < maxlen &&
        ext4_inode_size(&j->journal_inode) / size >= maxlen;
}

static int jbd2_upgrade_clean_unchecked(jbd2_t *j)
{
    put_be32(j->meta + 40, get_be32(j->meta + 40) | JBD2_FEATURE_INCOMPAT_CSUM_V3);
    j->meta[80] = JBD2_CRC32C_CHKSUM;
    put_be32(j->meta + JBD2_SUPERBLOCK_CHECKSUM_OFF, 0);
    put_be32(j->meta + JBD2_SUPERBLOCK_CHECKSUM_OFF,
             ext4_crc32c(0xffffffffU, j->meta, JBD2_SUPERBLOCK_BYTES));
    int ret = jbd2_write_block(j, 0, j->meta);
    if (!ret)
        ret = bcache_sync_checked(j->fs->bc);
    if (!ret)
        kdebug("[EXT4/JBD2] clean empty unchecked journal upgraded to checksum v3\n");
    return ret;
}

int ext4_journal_log_pending(ext4_sb_info_t *fs, ext4_superblock_t *disk_sb,
                             int read_only)
{
    if (!fs || !disk_sb ||
        !(disk_sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) ||
        !disk_sb->s_journal_inum)
        return 0;

    jbd2_t j;
    memset(&j, 0, sizeof(j));
    j.fs = fs;
    int ret = ext4_read_inode(fs, disk_sb->s_journal_inum, &j.journal_inode);
    if (ret < 0)
        return ret;
    j.block_size = fs->block_size;
    uint64_t journal_blocks = ext4_inode_size(&j.journal_inode) /
                              j.block_size;
    if (journal_blocks < 2 || journal_blocks > JBD2_MAX_JOURNAL_BLOCKS)
        return -EINVAL;
    j.maxlen = (uint32_t)journal_blocks;
    j.meta = (uint8_t *)kmalloc(j.block_size);
    if (!j.meta)
        return -ENOMEM;
    /* A journal we cannot read is not a journal we can replay, but it is
     * also not proof of an empty log: report it as pending and let the
     * recovery attempt produce the diagnostic. */
    ret = jbd2_load_superblock(&j);
    if (ret == -EOPNOTSUPP && !read_only &&
        jbd2_clean_unchecked_upgrade_allowed(&j, disk_sb)) {
        ret = jbd2_upgrade_clean_unchecked(&j);
        if (!ret)
            ret = jbd2_load_superblock(&j);
        if (ret < 0) {
            kerr("[EXT4/JBD2] checksum upgrade failed (%d); refusing mount\n", ret);
            kfree(j.meta);
            return ret;
        }
    }
    if (ret == -EOPNOTSUPP && read_only) {
        uint32_t compat = get_be32(j.meta + 36);
        uint32_t incompat = get_be32(j.meta + 40);
        uint32_t ro_compat = get_be32(j.meta + 44);
        uint32_t block_size = get_be32(j.meta + 12);
        uint32_t maxlen = get_be32(j.meta + 16);
        uint32_t first = get_be32(j.meta + 20);
        uint32_t start = get_be32(j.meta + 28);
        uint64_t inode_blocks = ext4_inode_size(&j.journal_inode) /
                                fs->block_size;
        int checksum_ok = !(incompat & (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                                        JBD2_FEATURE_INCOMPAT_CSUM_V3)) ||
                          jbd2_superblock_checksum_ok(j.meta);
        if (checksum_ok && jbd2_legacy_readonly_allowed(
                1, compat, incompat, ro_compat, j.meta[80], block_size,
                maxlen, first, start, fs->block_size, inode_blocks)) {
            kdebug("[EXT4/JBD2] clean legacy checksum journal; explicit read-only downgrade\n");
            kfree(j.meta);
            return EXT4_JOURNAL_READONLY_LEGACY;
        }
        kfree(j.meta);
        return -EOPNOTSUPP;
    }
    int pending = ret < 0 ? 1 : (j.start != 0);
    kfree(j.meta);
    return pending;
}

/* Replay can still reach every committed record until all home metadata is
 * stable. Also remember a partially completed checkpoint across I/O errors. */
static int jbd2_checkpoint_locked(ext4_journal_t *ej)
{
    jbd2_t *j = &ej->j;
    int ret;
    if (ej->checkpoint == JBD2_CHECKPOINT_IDLE)
        ej->checkpoint = JBD2_CHECKPOINT_HOME;
    if (ej->checkpoint == JBD2_CHECKPOINT_HOME) {
#ifdef CONFIG_UFSD_RUST_JBD2_POLICY
        /* The host adapter retains an independent checkpoint snapshot. */
        bcache_release_holds(j->fs->bc);
#endif
        ret = bcache_sync_held(j->fs->bc);
        if (ret < 0)
            return ret;
#ifndef CONFIG_UFSD_RUST_JBD2_POLICY
        bcache_release_holds(j->fs->bc);
#endif
        ej->checkpoint = JBD2_CHECKPOINT_CLEAR;
        jbd2_crash_point(ej, "post-checkpoint");
    }
    ret = jbd2_write_journal_superblock(ej, 0, j->sequence, ej->head);
    if (ret < 0)
        return ret;
    ret = jbd2_direct_flush(j);
    if (ret < 0)
        return ret;
    ej->live_blocks = 0;
    ej->has_movable_metadata = false;
    ej->checkpoint = JBD2_CHECKPOINT_IDLE;
    return 0;
}

static int jbd2_commit_log_locked(ext4_journal_t *ej, uint32_t count,
                                  uint64_t *ordered_ticks)
{
    jbd2_t *j = &ej->j;
    bcache_t *bc = j->fs->bc;
    if (!bc || !bc->dev || !bc->dev->write_sector || !bc->dev->flush)
        return -EOPNOTSUPP;

#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    int start = a20_jbd2_txn_start_commit(ej->txn);
    if (start)
        return start < 0 ? start : -EIO;
#else
    ej->txn_phase = JBD2_TXN_WRITING_LOG;
#endif

    if (ej->recovery == JBD2_RECOVERY_PREPARED) {
        /* The held superblock may contain new allocation counters. Publish
         * only the snapshot taken before those counters were changed. */
        int ret = bc->dev->write_sector(bc->dev, 1024 / BCACHE_BLOCK_SIZE,
                                       &ej->recovery_superblock,
                                       sizeof(ej->recovery_superblock) / BCACHE_BLOCK_SIZE);
        if (ret < 0) {
            kerr("[EXT4/JBD2] commit recovery-superblock failed: %d\n", ret);
            return ret;
        }
    }
    if (jbd2_crash_armed(ej, "post-recover-flag")) {
        int ret = bcache_sync_journal_data(bc);
        if (ret < 0) {
            kerr("[EXT4/JBD2] commit crash-sync failed: %d\n", ret);
            return ret;
        }
        jbd2_crash_point(ej, "post-recover-flag");
    }

    uint32_t log = ej->head;
    uint32_t groups = (count + ej->tags_per_descriptor - 1) /
                      ej->tags_per_descriptor;
    uint32_t log_blocks = count + groups + 1;
    uint32_t ring = j->maxlen - j->first;
    if (ej->live_blocks >= ring || log_blocks >= ring - ej->live_blocks)
        return -ENOSPC;

    for (uint32_t first = 0; first < count; ) {
        uint32_t n = count - first;
        if (n > ej->tags_per_descriptor)
            n = ej->tags_per_descriptor;
        int wrote = jbd2_write_log_group(ej, log, first, n);
        if (wrote < 0) {
            kerr("[EXT4/JBD2] commit log-group failed log=%u first=%u n=%u: %d\n",
                 log, first, n, wrote);
            return wrote;
        }
        log = jbd2_advance_n(j, log, n + 1);
        first += n;
    }
    /* Appended records use the original recovery pointer. A prefix starting
     * on the current transaction is needed only after a checkpoint. */
    if (!ej->live_blocks) {
        int ret = jbd2_write_journal_superblock(ej, ej->head, j->sequence, ej->head);
        if (ret < 0) {
            kerr("[EXT4/JBD2] commit journal-superblock failed: %d\n", ret);
            return ret;
        }
    }

    uint64_t ordered_start = ordered_ticks ? timer_get_ticks() : 0;
    int ret = bcache_sync_journal_data(bc);
    if (ret < 0) {
        kerr("[EXT4/JBD2] commit data-sync failed: %d\n", ret);
        return ret;
    }
    ej->recovery = JBD2_RECOVERY_ACTIVE;
    if (ordered_ticks)
        *ordered_ticks = timer_get_ticks() - ordered_start;
    jbd2_crash_point(ej, "post-journal");
    ret = jbd2_write_commit(ej, log);
    if (ret < 0) {
        kerr("[EXT4/JBD2] commit record failed log=%u: %d\n", log, ret);
        return ret;
    }
    ret = jbd2_direct_flush(j);
    if (ret < 0) {
        kerr("[EXT4/JBD2] commit flush failed: %d\n", ret);
        return ret;
    }

#ifdef CONFIG_UFSD_RUST_JBD2_TXN
    ret = a20_jbd2_txn_mark_committed(ej->txn);
    if (ret < 0) {
        kerr("[EXT4/JBD2] commit mark-committed failed: %d\n", ret);
        return ret;
    }
#endif
    ej->live_blocks += log_blocks;
    ej->head = jbd2_advance(j, log);
    ej->j.sequence++;
    ej->commits++;
    ej->committed_blocks += count;
    ej->last_commit_blocks = count;
    jbd2_crash_point(ej, "post-commit");
    return jbd2_txn_clear(ej);
}

static int ext4_journal_commit_policy(ext4_sb_info_t *fs, bool closing)
{
    if (ext4_is_inconsistent(fs))
        return -117;
    ext4_journal_t *ej = fs ? fs->journal : NULL;
    if (!ej || !ej->enabled)
        return 0;

    mutex_lock(&ej->lock);
    if (jbd2_txn_phase(ej) == JBD2_TXN_FAULTED) {
        mutex_unlock(&ej->lock);
        return -EIO;
    }

    uint32_t count = jbd2_txn_count(ej);
    /* Batch-size tracing is part of the journal acceptance contract, not just
     * a debug aid: the gate parses this line to prove one large transaction
     * was committed as a single atomic batch. */
    bool trace_commit = count != 0;
    uint64_t started = trace_commit ? timer_get_ticks() : 0;
    uint64_t ordered_ticks = 0;
    uint32_t sequence = ej->j.sequence;
    int ret = 0;
    bool checkpoint = closing || ej->checkpoint != JBD2_CHECKPOINT_IDLE;
    if (count) {
        ret = jbd2_commit_log_locked(ej, count, trace_commit ? &ordered_ticks : NULL);
        if (ret < 0)
            goto out;
        /* Held home blocks may be written once for the whole committed
         * prefix. Ordered writes to a recycled target re-log its image. */
        checkpoint |= ej->live_blocks >= ej->checkpoint_limit ||
                      jbd2_crash_armed(ej, "post-checkpoint");
        ej->has_data_metadata = false;
    }
    uint64_t log_done = trace_commit ? timer_get_ticks() : 0;

    if (checkpoint && ej->live_blocks) {
        ret = jbd2_checkpoint_locked(ej);
        if (ret < 0)
            goto out;
    }
    uint64_t checkpoint_done = trace_commit ? timer_get_ticks() : 0;

    if (closing && ej->recovery != JBD2_RECOVERY_CLEAN) {
        /* A failed clean shutdown can be retried. If ordinary mutations
         * resume first, they must rebuild the recovery snapshot. */
        ej->recovery = JBD2_RECOVERY_CLEARING;
        ret = ext4_set_recover_feature(&ej->j, &ej->recovery_superblock, 0);
        if (ret < 0)
            goto out;
        ret = bcache_sync_journal_data(fs->bc);
        if (ret < 0)
            goto out;
        ej->recovery = JBD2_RECOVERY_CLEAN;
    }

    unsigned commits = (unsigned)ej->commits;
    uint32_t next_sequence = ej->j.sequence;
    uint32_t head = ej->head;
    uint64_t finished = trace_commit ? timer_get_ticks() : 0;
    mutex_unlock(&ej->lock);
    if (trace_commit)
        kdebug("[EXT4/JBD2] commit %u: %u metadata blocks, sequence %u->%u, "
               "head %u; ms ordered=%llu log=%llu checkpoint=%llu finish=%llu\n",
               commits, count, sequence, next_sequence, head,
               (unsigned long long)(ordered_ticks * 1000 / TICKS_PER_SEC),
               (unsigned long long)((log_done - started - ordered_ticks) * 1000 / TICKS_PER_SEC),
               (unsigned long long)((checkpoint_done - log_done) * 1000 / TICKS_PER_SEC),
               (unsigned long long)((finished - checkpoint_done) * 1000 / TICKS_PER_SEC));
    return 0;

out:
    mutex_unlock(&ej->lock);
    kerr("[EXT4/JBD2] commit failed: %d (transaction stays pending)\n", ret);
    return ret;
}

int ext4_journal_commit(ext4_sb_info_t *fs)
{
    return ext4_journal_commit_policy(fs, false);
}

/* Pre-sync hook: a sync() or fsync() must not let metadata out ahead of its
 * log, so every sync commits first. */
int ext4_journal_sync_hook(bcache_t *bc)
{
    return ext4_journal_commit((ext4_sb_info_t *)bc->owner);
}
