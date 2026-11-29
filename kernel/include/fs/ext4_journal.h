#ifndef _EXT4_JOURNAL_H
#define _EXT4_JOURNAL_H

#include "core/types.h"
#include "fs/ext4_internal.h"

typedef struct ext4_sb_info ext4_sb_info_t;
typedef struct ext4_journal ext4_journal_t;

/* Stable C/Rust record action layout used by the bounded JBD2 decoder. */
typedef struct jbd2_record_action {
    uint64_t target;
    uint32_t checksum;
    uint32_t flags;
} jbd2_record_action_t;

/* ext4_journal_log_pending result: a clean legacy-checksum journal that may
 * be exposed only through an explicit read-only mount. */
#define EXT4_JOURNAL_READONLY_LEGACY 2

/*
 * ext4's internal JBD2 log: recovery (read-only replay) and writing.
 *
 * A20OS runs the journal in ordered mode.  File data is not copied into the
 * log; it is forced to its home location first, and the metadata that
 * references it is only allowed to follow once a commit block makes the log
 * self-sufficient.  The one invariant every path depends on is expressed in
 * the block cache rather than in ext4: a metadata page covered by an
 * uncommitted transaction is *held*, so no generic sync -- not a timer, not
 * fsync, not unmount -- can write it home early.
 *
 * The crash-injection knob (a20.journal_crash=<point>) exists so the ordering
 * can be tested by stopping the machine at a chosen point instead of argued
 * about.  See tools/smoke_cases.py:smoke-journal-ext4.
 */

/* Open the journal for writing, after recovery has run.  A filesystem whose
 * superblock has no journal simply gets no writer. */
int  ext4_journal_open(ext4_sb_info_t *fs, const void *disk_sb);
int  ext4_journal_close(ext4_sb_info_t *fs);

/* Record that the metadata covering [byte_off, byte_off + len) has been
 * written to the block cache, and pin those cache pages until the next
 * commit.  This is the write path every metadata site must use: the pin and
 * the record happen under the journal lock together with the cache write, so
 * a concurrent commit can never checkpoint a block whose transaction has not
 * been logged yet.  Falls through to a plain bcache write when the filesystem
 * has no journal. */
int  ext4_journal_meta_write(ext4_sb_info_t *fs, uint64_t byte_off,
                             const void *buf, size_t len);
/* Write metadata whose disk blocks remain reserved for the life of the mount. */
int  ext4_journal_fixed_write(ext4_sb_info_t *fs, uint64_t byte_off,
                              const void *buf, size_t len);
int  ext4_journal_time_write(ext4_sb_info_t *fs, uint64_t byte_off,
                             const void *buf, size_t len);
/* True when the transaction requires no metadata for data retrieval. */
bool ext4_journal_can_sync_data(ext4_sb_info_t *fs);
/* Refuse to commit a partially completed metadata operation. This is used by
 * multi-block orphan cleanup after any checked read/write/free failure. */
int  ext4_journal_poison(ext4_sb_info_t *fs);

/* Write, commit and checkpoint the pending transaction.  Idempotent: a commit
 * with nothing pending succeeds without touching the disk. */
int  ext4_journal_commit(ext4_sb_info_t *fs);
int  ext4_journal_sync(ext4_sb_info_t *fs);
/* Called between mutations, with metadata_lock held. */
int  ext4_journal_before_update(ext4_sb_info_t *fs);
/* Start a mutation, committing a full batch first. Success owns metadata_lock. */
int  ext4_lock_update(ext4_sb_info_t *fs);

/* Crash injection for the commit sequence, selected at runtime through
 * /proc/a20/journal or at boot with a20.journal_crash=<point>.  The gate uses
 * the procfs route because QEMU's LoongArch virt board creates /chosen
 * without a bootargs property and silently drops -append; routing the gate
 * through the command line would have made it pass on four architectures and
 * quietly prove nothing on the fifth.  A name outside the table is rejected
 * rather than stored, so a typo cannot look armed and never fire. */
int         ext4_journal_set_batch(const char *value);
int         ext4_journal_set_crash_point(const char *point);
const char *ext4_journal_crash_point(void);
int         ext4_journal_crash_points_format(char *buf, size_t bufsz);

/* Non-zero when the on-disk journal still holds a transaction to replay.
 * Independent of the needs_recovery feature, which a crash can lose. */
int ext4_journal_log_pending(ext4_sb_info_t *fs, ext4_superblock_t *disk_sb,
                             int read_only);
/* bcache pre-sync hook; install with bcache_set_sync_hook() at mount. */
int  ext4_journal_sync_hook(struct bcache *bc);

int  ext4_journal_pending(const ext4_sb_info_t *fs);

/* One line of state for the journal diagnostics; never fails. */
void ext4_journal_report(ext4_sb_info_t *fs);

#endif /* _EXT4_JOURNAL_H */
