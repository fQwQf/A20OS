#ifndef _EXT4_INTERNAL_H
#define _EXT4_INTERNAL_H

#include "fs/ext4.h"

struct vfile;
struct vnode;

/*
 * Internal helpers shared across fs/diskfs/ext4/ext4*.c translation units.
 * The public on-disk structures and ext4_mount/ext4_unmount live in ext4.h.
 */

/* Flattened extent used by the extent-truncate coalescing helpers. */
typedef struct {
    uint32_t start;
    uint32_t len;
    uint64_t phys;
} ext4_flatext_t;

#define EXT4_MAX_FLATEXT (4 * 512)   /* 4 depth-1 leaves × max entries */

static inline uint64_t ext4_inode_size(const ext4_inode_t *in) {
    return ((uint64_t)in->i_size_high << 32) | in->i_size_lo;
}
static inline void ext4_inode_set_size(ext4_inode_t *in, uint64_t size) {
    in->i_size_lo  = (uint32_t)(size & 0xffffffffu);
    in->i_size_high = (uint32_t)(size >> 32);
}

/* crc32c as ext4 stores it: seeded, not final-xored.  Lives in
 * ext4_journal.c because JBD2 needs the identical function. */
uint32_t ext4_crc32c(uint32_t seed, const void *data, size_t len);

/* True when the filesystem carries EXT4_FEATURE_RO_COMPAT_METADATA_CSUM, and
 * the crc32c(~0, uuid) seed every metadata checksum derives from. */
int ext4_has_metadata_csum(const ext4_sb_info_t *sb);
uint32_t ext4_checksum_seed(const ext4_sb_info_t *sb);

/* How many extents the extent header inside an inode may declare: the header
 * itself claims twelve of the inode's sixty i_block bytes.  e2fsck rejects an
 * inode whose root header declares more, and calls one that declares fewer
 * "could be narrower", so every root header has to use exactly this. */
#define EXT4_EXT_ROOT_MAX 4

/* The primary superblock always occupies the second 1 KiB of the device, no
 * matter how large the filesystem's blocks are.  Both the driver and the
 * journal writer reach it, so the offset lives here rather than in ext4.c. */
#define EXT4_SB_OFFSET            1024
#define EXT4_SB_SIZE              1024

/* Where bg_checksum sits in the on-disk descriptor for this desc_size. */
size_t ext4_group_desc_checksum_offset(size_t desc_size);

/* Rewrite the trailing checksum of an on-disk group descriptor, hashing the
 * bytes the filesystem will read back rather than the in-memory struct. */
void ext4_group_desc_checksum_put(ext4_sb_info_t *sb, uint32_t group,
                                  uint8_t *raw, size_t desc_size);

/* Serialise a descriptor for a filesystem whose s_desc_size is the legacy 32. */
void ext4_group_desc_pack_legacy(const ext4_group_desc_t *gd, uint8_t *out);

/* Rewrite the trailing checksum halves of an on-disk inode image. */
void ext4_inode_checksum_put(ext4_sb_info_t *sb, uint32_t ino, uint8_t *raw,
                             size_t inode_size);

/* Refresh bg_block_bitmap_csum / bg_inode_bitmap_csum from the bitmap bytes
 * just written (the descriptor carrying them is written back separately). */
void ext4_block_bitmap_checksum_put(ext4_sb_info_t *sb, uint32_t group,
                                    const uint8_t *raw, size_t len);
void ext4_inode_bitmap_checksum_put(ext4_sb_info_t *sb, uint32_t group,
                                    const uint8_t *raw, size_t len);

/* A checksummed directory block ends in a 12-byte tail instead of a free inode
 * number.  ext4_dir_block_tail_set() installs one; the checksum helper then
 * hashes the whole block with the tail's own checksum read as zero. */
size_t ext4_dir_block_tail_off(size_t block_size);
void ext4_dir_block_tail_set(uint8_t *raw, size_t block_size);
void ext4_dir_block_checksum_put(ext4_sb_info_t *sb, uint32_t ino,
                                 uint32_t generation, uint8_t *raw,
                                 size_t block_size);

/* Same shape for an extent tree block: a bare crc32c in the last four bytes,
 * over everything before it. */
void ext4_extent_block_checksum_put(ext4_sb_info_t *sb, uint32_t ino,
                                    uint32_t generation, uint8_t *raw,
                                    size_t block_size);

int ext4_vn_writepage(vnode_t *vn, uint64_t index,
                             const void *data, size_t len)
;
int ext4_vn_writepages(vnode_t *vn, uint64_t index,
                              const void *data, size_t len)
;
int ext4_vn_readpage(vnode_t *vn, uint64_t index,
                            void *data, size_t len)
;
int ext4_vn_readpages(vnode_t *vn, uint64_t index,
                             void *data, size_t len)
;
ext4_inode_t *ext4_fctx_inode(ext4_fctx_t *fc) ;
void ext4_fctx_inode_dirty(ext4_fctx_t *fc) ;
uint64_t ext4_block_map_cached(ext4_fctx_t *fc, ext4_inode_t *inode,
                                       uint32_t lblk) ;
/* Return the physical start and consecutive length of a bounded read run. */
uint64_t ext4_block_read_run(ext4_fctx_t *fc, ext4_inode_t *inode,
                            uint32_t lblk, uint32_t limit, uint32_t *blocks);
/* Returns a caller-owned vnode reference on a cache hit. */
vnode_t *ext4_vnode_cache_lookup(ext4_sb_info_t *sb, uint32_t ino) ;
/* Return the canonical vnode with the caller's reference (possibly a racing
 * winner), or NULL if publication capacity is exhausted. */
vnode_t *ext4_vnode_cache_insert(ext4_sb_info_t *sb, uint32_t ino, vnode_t *vn);
vnode_t *ext4_vnode_cache_remove(ext4_sb_info_t *sb, uint32_t ino) ;
/* The only writer for ext4 metadata.  Journalled when the filesystem has a
 * log, plain buffered otherwise; file data does not use it. */
int ext4_meta_write(ext4_sb_info_t *sb, uint64_t byte_off, const void *buf,
                    size_t len);
int ext4_read_inode(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *out) ;
int ext4_write_inode(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inp) ;
int ext4_writeback_gd(ext4_sb_info_t *sb, uint32_t group) ;
int ext4_bitmap_alloc(ext4_sb_info_t *sb, uint64_t bm_blk, uint32_t max,
                      uint32_t start) ;
int ext4_bitmap_free(ext4_sb_info_t *sb, uint64_t bm_blk, uint32_t bit) ;
uint64_t ext4_alloc_block(ext4_sb_info_t *sb) ;
/* Allocate one physically contiguous run without zeroing it.  This is only
 * for callers that immediately overwrite every returned block in full. */
size_t ext4_alloc_blocks_uninitialized(ext4_sb_info_t *sb, size_t wanted,
                                       uint64_t *first_phys) ;
int ext4_free_block(ext4_sb_info_t *sb, uint64_t phys) ;
uint32_t ext4_alloc_inode(ext4_sb_info_t *sb) ;
int ext4_free_inode(ext4_sb_info_t *sb, uint32_t ino) ;
int ext4_extent_grow(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode,
                             uint32_t lblk, uint64_t pb) ;
void ext4_extent_truncate(ext4_sb_info_t *sb, uint32_t ino,
                          ext4_inode_t *inode) ;
int ext4_extent_collect(ext4_sb_info_t *sb, const ext4_inode_t *inode,
                               ext4_flatext_t *out, int max) ;
void ext4_extent_free_tree(ext4_sb_info_t *sb, const ext4_inode_t *inode) ;
void ext4_inode_sync_i_blocks(ext4_sb_info_t *sb, ext4_inode_t *inode) ;

/* Recompute the superblock's filesystem-wide free block / free inode totals
 * from the group descriptors and write them back, checksum included. */
int ext4_superblock_sync_counts(ext4_sb_info_t *sb);
int ext4_superblock_set_last_orphan(ext4_sb_info_t *sb, uint32_t ino);
int ext4_block_truncate_checked(ext4_sb_info_t *sb, uint32_t ino,
                                ext4_inode_t *inode);
int ext4_block_truncate_at_checked(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inode, uint32_t lblk);
int ext4_orphan_recover(ext4_sb_info_t *sb);

/* Add (delta > 0) or remove (delta < 0) a directory from the used-directory
 * count of the group that owns the inode. */
int ext4_account_directory(ext4_sb_info_t *sb, uint32_t ino, int delta);
int ext4_extent_truncate_at(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inode, uint32_t lblk) ;
uint64_t ext4_indirect_map(ext4_sb_info_t *sb, ext4_inode_t *inode, uint32_t lblk) ;
int ext4_indirect_grow(ext4_sb_info_t *sb, uint32_t ino,
                               ext4_inode_t *inode, uint32_t lblk,
                               uint64_t phys) ;
void ext4_indirect_truncate(ext4_sb_info_t *sb, uint32_t ino,
                                  ext4_inode_t *inode) ;
void ext4_indirect_truncate_at(ext4_sb_info_t *sb, uint32_t ino,
                                      ext4_inode_t *inode, uint32_t lblk) ;
uint64_t ext4_block_map(ext4_sb_info_t *sb, ext4_inode_t *inode, uint32_t lblk) ;
/* ext4_journal_recover return convention: 0 = journal fully cleaned on disk,
 * EXT4_JOURNAL_DEFERRED = replay succeeded into the block cache but the
 * device refused the flush, so journal cleanup is deferred (the on-disk
 * journal is left untouched and the next mount replays it idempotently),
 * <0 = the journal could not be replayed even in memory; refuse the mount. */
#define EXT4_JOURNAL_DEFERRED 1
int ext4_journal_recover(ext4_sb_info_t *sb, ext4_superblock_t *disk_sb) ;
int ext4_dir_entry_check(const ext4_dir_entry_t *de, uint32_t off,
                         uint32_t block_size, uint16_t *actual_len) ;
int ext4_block_grow(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode,
                            uint32_t lblk, uint64_t phys) ;
/* metadata_lock held. Success persists mapping+size; an ordinary error
 * leaves phys private to the caller; EUCLEAN requires retaining it. */
int ext4_block_grow_commit(ext4_sb_info_t *sb, uint32_t ino, ext4_inode_t *inode,
                            uint32_t lblk, uint64_t phys, uint64_t new_size);
void ext4_block_truncate(ext4_sb_info_t *sb, uint32_t ino,
                                ext4_inode_t *inode) ;
void ext4_block_truncate_at(ext4_sb_info_t *sb, uint32_t ino,
                                   ext4_inode_t *inode, uint32_t lblk) ;
int ext4_dir_find(ext4_sb_info_t *sb, ext4_inode_t *di, uint64_t dsz,
                          const char *name, uint32_t *out_ino, uint8_t *out_ft) ;
/* Success persists any directory growth and updates both di and dsz. */
int ext4_dir_add(ext4_sb_info_t *sb, ext4_inode_t *di, uint32_t dir_ino,
                         uint64_t *dsz, const char *name, uint32_t ino,
                         uint8_t ft) ;
int ext4_dir_remove(ext4_sb_info_t *sb, ext4_inode_t *di, uint32_t dir_ino,
                            uint64_t dsz, const char *name) ;
int ext4_dir_update_entry(ext4_sb_info_t *sb, ext4_inode_t *di, uint32_t dir_ino,
                                  uint64_t *dsz, const char *name, uint32_t ino,
                                  uint8_t ft) ;
int ext4_inode_remove(ext4_sb_info_t *sb, mount_t *mnt, uint32_t dir_ino,
                               ext4_inode_t *di, const char *name, uint32_t ino,
                               vnode_t **deferred_put) ;
int ext4_stat(vnode_t *vn, kstat_t *st) ;
void ext4_release_vn(vnode_t *vn) ;
int ext4_vn_create_unlocked(vnode_t *dir, const char *name, int mode, vnode_t **out) ;
int ext4_vn_mkdir_unlocked(vnode_t *dir, const char *name, int mode) ;
int ext4_vn_link_unlocked(vnode_t *dir, const char *name, vnode_t *target) ;
int ext4_vn_link(vnode_t *dir, const char *name, vnode_t *target) ;
int ext4_vn_unlink_unlocked(vnode_t *dir, const char *name, vnode_t **deferred_put) ;
int ext4_dir_empty(ext4_sb_info_t *sb, ext4_inode_t *di, uint64_t dsz) ;
int ext4_vn_rmdir_unlocked(vnode_t *dir, const char *name, vnode_t **deferred_put) ;
int ext4_vn_rename_unlocked(vnode_t *old_dir, const char *old_name,
                                   vnode_t *new_dir, const char *new_name,
                                   unsigned int flags, vnode_t **deferred_put,
                                   vnode_t **deferred_parent_put) ;
int ext4_readlink(vnode_t *vn, char *buf, size_t sz) ;
int ext4_vn_symlink_unlocked(vnode_t *dir, const char *name,
                                    const char *target);
int ext4_vn_truncate_unlocked(vnode_t *vn, size_t size) ;
int ext4_vn_chmod(vnode_t *vn, int mode) ;
int ext4_vn_set_times(vnode_t *vn, const uint64_t atime[2],
                     const uint64_t mtime[2], const uint64_t ctime[2]);
int ext4_write_inode_times(ext4_sb_info_t *sb, uint32_t ino,
                           ext4_inode_t *inode, bool timestamps_only);
int ext4_vn_chown(vnode_t *vn, int uid, int gid) ;
int ext4_lookup(vnode_t *dir, const char *name, vnode_t **out)
;
int ext4_vn_create(vnode_t *dir, const char *name, int mode,
                          vnode_t **out)
;
int ext4_vn_mkdir(vnode_t *dir, const char *name, int mode)
;
int ext4_vn_unlink(vnode_t *dir, const char *name)
;
int ext4_vn_rmdir(vnode_t *dir, const char *name)
;
int ext4_vn_rename(vnode_t *old_dir, const char *old_name,
                          vnode_t *new_dir, const char *new_name,
                          unsigned int flags)
;
int ext4_vn_symlink(vnode_t *dir, const char *name,
                           const char *target)
;
int ext4_vn_truncate(vnode_t *vn, size_t size)
;
int ext4_vn_statfs(vnode_t *vn, kstatfs_t *st)
;
void ext4_fctx_refresh_size(vfile_t *vf, ext4_fctx_t *fc) ;
void ext4_fctx_set_size(vfile_t *vf, ext4_fctx_t *fc, uint64_t size) ;
int ext4_fread(vfile_t *vf, char *buf, size_t count) ;
int ext4_fwrite(vfile_t *vf, const char *buf, size_t count) ;
long ext4_flseek(vfile_t *vf, long offset, int whence) ;
int ext4_freaddir(vfile_t *vf, void *dirp, size_t count) ;
int ext4_fclose(vfile_t *vf) ;
int ext4_make_vnode(ext4_sb_info_t *sb, uint32_t ino, const ext4_inode_t *inode,
                   int type, vnode_t *parent, vnode_t **out);
vnode_t *ext4_mount(bcache_t *bc) ;
vnode_t *ext4_mount_flags(bcache_t *bc, int flags) ;
int ext4_unmount(vnode_t *root) ;
vfile_t *ext4_open_vnode(vnode_t *vn, int flags) ;

extern vnode_ops_t g_ext4_vnode_ops;
extern vfile_ops_t g_ext4_fops;
#endif /* _EXT4_INTERNAL_H */
