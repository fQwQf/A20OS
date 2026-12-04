#ifndef _EXT4_H
#define _EXT4_H

#include "core/types.h"
#include "core/sync.h"
#include "fs/vfs.h"
#include "fs/block_cache.h"

#define EXT4_DISK_MAGIC        0xEF53

#define EXT4_BLOCK_SIZE_MIN    1024
#define EXT4_INODE_SIZE_DEFAULT 256

#define EXT4_GOOD_OLD_REV      0
#define EXT4_DYNAMIC_REV       1

#define EXT4_SECRM_FL          0x00000001
#define EXT4_UNRM_FL           0x00000002
#define EXT4_COMPR_FL          0x00000004
#define EXT4_SYNC_FL           0x00000008
#define EXT4_IMMUTABLE_FL      0x00000010
#define EXT4_APPEND_FL         0x00000020
#define EXT4_NODUMP_FL         0x00000040
#define EXT4_NOATIME_FL        0x00000080
#define EXT4_DIRSYNC_FL        0x00010000
#define EXT4_TOPDIR_FL         0x00020000
#define EXT4_HUGE_FILE_FL      0x00040000
#define EXT4_EXTENTS_FL        0x00080000
#define EXT4_EA_INODE_FL       0x00200000

#define EXT4_FEATURE_COMPAT_HAS_JOURNAL  0x0004
#define EXT4_FEATURE_COMPAT_EXT_ATTR     0x0008
#define EXT4_FEATURE_COMPAT_RESIZE_INODE 0x0010
#define EXT4_FEATURE_COMPAT_DIR_INDEX    0x0020
/* Standard ext4 superblock s_state bits (include/uapi/linux/ext4.h). */
#define EXT4_VALID_FS 0x0001
#define EXT4_ERROR_FS 0x0002

#define EXT4_FEATURE_INCOMPAT_COMPRESSION  0x0001
#define EXT4_FEATURE_INCOMPAT_FILETYPE     0x0002
#define EXT4_FEATURE_INCOMPAT_RECOVER      0x0004
#define EXT4_FEATURE_INCOMPAT_JOURNAL_DEV  0x0008
#define EXT4_FEATURE_INCOMPAT_META_BG      0x0010
#define EXT4_FEATURE_INCOMPAT_EXTENTS      0x0040
#define EXT4_FEATURE_INCOMPAT_64BIT        0x0080
#define EXT4_FEATURE_INCOMPAT_MMP          0x0100
#define EXT4_FEATURE_INCOMPAT_FLEX_BG      0x0200
#define EXT4_FEATURE_INCOMPAT_EA_INODE     0x0400
#define EXT4_FEATURE_INCOMPAT_DIRDATA      0x1000
#define EXT4_FEATURE_INCOMPAT_CSUM_SEED    0x2000
#define EXT4_FEATURE_COMPAT_ORPHAN_FILE    0x1000
#define EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT 0x10000

#define EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER  0x0001
#define EXT4_FEATURE_RO_COMPAT_LARGE_FILE    0x0002
#define EXT4_FEATURE_RO_COMPAT_BTREE_DIR     0x0004
#define EXT4_FEATURE_RO_COMPAT_HUGE_FILE     0x0008
#define EXT4_FEATURE_RO_COMPAT_GDT_CSUM      0x0010
#define EXT4_FEATURE_RO_COMPAT_DIR_NLINK     0x0020
#define EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE   0x0040
#define EXT4_FEATURE_RO_COMPAT_METADATA_CSUM 0x0400

#define EXT4_FT_UNKNOWN    0
#define EXT4_FT_REG_FILE   1
#define EXT4_FT_DIR        2
#define EXT4_FT_CHRDEV     3
#define EXT4_FT_BLKDEV     4
#define EXT4_FT_FIFO       5
#define EXT4_FT_SOCK       6
#define EXT4_FT_SYMLINK    7
/* The file type a checksummed directory block's trailing dirent carries.  It
 * is not a name: the dirent's inode field is zero and its rec_len covers the
 * twelve bytes of the tail itself, so a walker that treats it as free space
 * writes an entry into it and then loses that entry when the tail is put
 * back. */
#define EXT4_FT_DIRENT_TAIL 0xDE

#define EXT4_ROOT_INO      2
#define EXT4_INDEX_FL      0x00001000
#define EXT4_BG_INODE_UNINIT 0x0001
#define EXT4_BG_BLOCK_UNINIT 0x0002

#ifndef S_IFLNK
#define S_IFLNK            0120000
#endif

typedef struct __attribute__((packed)) ext4_superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count_lo;
    uint32_t s_r_blocks_count_lo;
    uint32_t s_free_blocks_count_lo;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_cluster_size;
    uint32_t s_blocks_per_group;
    uint32_t s_clusters_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algo_bitmap;
    uint8_t  s_prealloc_blocks;
    uint8_t  s_prealloc_dir_blocks;
    uint16_t s_reserved_gdt_blocks;
    uint16_t s_journal_uuid[8];
    uint32_t s_journal_inum;
    uint32_t s_journal_dev;
    uint32_t s_last_orphan;
    uint32_t s_hash_seed[4];
    uint8_t  s_def_hash_version;
    uint8_t  s_jnl_backup_type;
    uint16_t s_desc_size;
    uint32_t s_default_mount_opts;
    uint32_t s_first_meta_bg;
    uint32_t s_mkfs_time;
    uint32_t s_jnl_blocks[17];
    uint32_t s_blocks_count_hi;
    uint32_t s_r_blocks_count_hi;
    uint32_t s_free_blocks_count_hi;
    uint16_t s_min_extra_isize;
    uint16_t s_want_extra_isize;
    uint32_t s_flags;
    uint16_t s_raid_stride;
    uint16_t s_mmp_interval;
    uint64_t s_mmp_block;
    uint32_t s_raid_stripe_width;
    uint8_t  s_log_groups_per_flex;
    uint8_t  s_reserved_char_pad;
    uint16_t s_reserved_pad;
    uint32_t s_reserved[162];
} ext4_superblock_t;

typedef struct __attribute__((packed)) ext4_group_desc {
    uint32_t bg_block_bitmap_lo;
    uint32_t bg_inode_bitmap_lo;
    uint32_t bg_inode_table_lo;
    uint16_t bg_free_blocks_count_lo;
    uint16_t bg_free_inodes_count_lo;
    uint16_t bg_used_dirs_count_lo;
    uint16_t bg_flags;
    uint32_t bg_exclude_bitmap_lo;
    uint16_t bg_block_bitmap_csum_lo;
    uint16_t bg_inode_bitmap_csum_lo;
    uint16_t bg_itable_unused_lo;
    uint16_t bg_checksum;
    /* The checksum sits at 0x1e and is taken over all 64 bytes, so the two
     * bitmap checksum halves have to sit where mke2fs puts them -- 0x38 and
     * 0x3a, well past the middle of the descriptor.  Everything between the
     * checksum and them is the high halves of the 64-bit counters, the exclude
     * bitmap and padding; this driver neither reads nor modifies any of it,
     * so it is carried through verbatim rather than mis-declared.  The old
     * layout declared those 24 bytes as the counters' high halves, which put
     * the bitmap checksums at 0x2c/0x2e and silently corrupted both on every
     * descriptor write. */
    uint8_t  bg_reserved0[24];
    uint16_t bg_block_bitmap_csum_hi;
    uint16_t bg_inode_bitmap_csum_hi;
    uint32_t bg_reserved_tail;
} ext4_group_desc_t;

#define EXT4_INODE_SIZE_STATIC 128
/* Extra (beyond the 128-byte base) inode bytes to declare in i_extra_isize.
 * mke2fs stamps 32, which leaves the rest of a 256-byte inode available for
 * in-inode extended attributes; declaring the whole tail, as this driver used
 * to, leaves no attribute space at all. */
#define EXT4_INODE_EXTRA_ISIZE 32

typedef struct __attribute__((packed)) ext4_inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size_lo;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks_lo;
    uint32_t i_flags;
    uint32_t i_osd1;
    union {
        struct {
            uint32_t i_block[15];
        } i_data;
        struct {
            uint16_t eh_magic;
            uint16_t eh_entries;
            uint16_t eh_max;
            uint16_t eh_depth;
            uint32_t eh_generation;
            uint8_t  eh_data[60 - 12];
        } i_extent;
    } i_block;
    uint32_t i_generation;
    uint32_t i_file_acl_lo;
    uint32_t i_size_high;
    uint32_t i_obso_faddr;
    uint32_t i_osd2[3];
    uint16_t i_extra_isize;
    uint16_t i_pad1;
    uint32_t i_ctime_extra;
    uint32_t i_mtime_extra;
    uint32_t i_atime_extra;
    uint32_t i_crtime;
    uint32_t i_crtime_extra;
    uint32_t i_version_hi;
    uint32_t i_projid;
} ext4_inode_t;

#define EXT4_EXT_MAGIC      0xF30A

typedef struct __attribute__((packed)) ext4_extent_header {
    uint16_t eh_magic;
    uint16_t eh_entries;
    uint16_t eh_max;
    uint16_t eh_depth;
    uint32_t eh_generation;
} ext4_extent_header_t;

typedef struct __attribute__((packed)) ext4_extent_idx {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t ei_unused;
} ext4_extent_idx_t;

typedef struct __attribute__((packed)) ext4_extent {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
} ext4_extent_t;

typedef struct __attribute__((packed)) ext4_dir_entry {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[0];
} ext4_dir_entry_t;

#define EXT4_NAME_MAX 255
#define EXT4_NEGATIVE_CACHE_SLOTS 32

typedef struct ext4_negative_dirent {
    uint32_t dir_ino;
    uint8_t name_len;
    char name[EXT4_NAME_MAX];
} ext4_negative_dirent_t;

typedef struct ext4_sb_info {
    struct ext4_journal *journal;  /* NULL when the filesystem has no log */
    uint64_t blocks_count;
    uint64_t reserved_blocks_count;
    uint32_t block_size;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t first_data_block;
    uint32_t groups_count;
    uint32_t addr_per_block;
    uint32_t desc_per_block;
    uint32_t desc_size;
    uint32_t inodes_count;
    uint32_t first_ino;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    /* Seed for every metadata_csum checksum; see fs/diskfs/ext4/ext4_csum.c. */
    uint8_t  s_uuid[16];
    uint64_t block_group_desc_table_byte;
    ext4_group_desc_t *group_descs;
    uint32_t *block_alloc_hints;
    uint32_t *inode_alloc_hints;
    uint32_t block_group_rotor;
    uint32_t inode_group_rotor;
    /* Sticky for this mounted instance after metadata compensation becomes
     * uncertain. Reads remain possible; all later writes fail closed. */
    int inconsistent;
    /* No-journal RW mounts clear VALID_FS before exposing the filesystem and
     * set it only after a successful checked flush at unmount. */
    int mount_state_started;
    /* Intrusive list of live orphan owners, guarded by metadata_lock. */
    struct ext4_vnode_priv *orphan_vnodes;
    bcache_t *bc;
    mutex_t alloc_lock;
    /* Namespace lock: read mode for lookups (concurrent cold lookups through
     * the block cache and the independently locked vnode cache), write mode
     * for namespace mutations.  Previously a single mutex serialized every
     * lookup against every other lookup, which eight parallel rustc processes
     * paid on each dcache miss. */
    rw_mutex_t metadata_lock;
    /* Mount-local cache of absent directory entries. */
    spinlock_t negative_lock;
    ext4_negative_dirent_t negative[EXT4_NEGATIVE_CACHE_SLOTS];
} ext4_sb_info_t;

static inline int ext4_is_inconsistent(const ext4_sb_info_t *sb)
{
    return sb && __atomic_load_n(&sb->inconsistent, __ATOMIC_ACQUIRE) != 0;
}

static inline void ext4_mark_inconsistent(ext4_sb_info_t *sb)
{
    if (sb) __atomic_store_n(&sb->inconsistent, 1, __ATOMIC_RELEASE);
}

typedef struct ext4_vnode_priv {
    ext4_sb_info_t *sb;
    uint32_t        inode_num;
    uint64_t        file_size;
    int             type;
    int             unlinked;   /* dirent removed; free blocks+inode on release */
    /* Ownership survives predecessor/next edits. Reap retires the owner
     * before this inode number can be allocated to another vnode. */
    struct ext4_vnode_priv *orphan_owner_next;
    uint32_t        open_count;  /* live vfiles sharing this canonical vnode */
} ext4_vnode_priv_t;

typedef struct ext4_fctx {
    ext4_sb_info_t *sb;
    uint32_t        inode_num;
    uint64_t        file_size;
    int             is_dir;
    size_t          file_off;
    size_t          dir_off;
    /* ---- I/O performance caches ---- */
    ext4_inode_t    inode;          /* cached inode, avoids re-read per syscall */
    int             inode_valid;    /* 1 when .inode is fresh */
    uint32_t        ext_start;      /* block-map extent cache: logical start */
    uint32_t        ext_len;        /* block-map extent cache: length in blocks */
    uint64_t        ext_phys;       /* block-map extent cache: physical start */
    int             ext_valid;      /* 1 when extent cache is usable */
} ext4_fctx_t;

vnode_t *ext4_mount(bcache_t *bc);
vnode_t *ext4_mount_flags(bcache_t *bc, int flags);
int ext4_vnode_finalize_unlinked(vnode_t *vn);
/* Refuse mount options that would change journaling semantics (see ext4.c). */
int ext4_validate_mount_options(const char *opts);

/* In-inode extended attributes (ext4_xattr.c).  @name is the VFS spelling
 * ("user.foo"); names this driver cannot store durably return -EOPNOTSUPP so
 * the VFS keeps them in its volatile table. */
int ext4_xattr_get(struct vnode *vn, const char *name, void *value, size_t size);
int ext4_xattr_set(struct vnode *vn, const char *name, const void *value,
                   size_t size, int flags);
int ext4_xattr_list(struct vnode *vn, char *list, size_t size);
int ext4_xattr_remove(struct vnode *vn, const char *name);
int ext4_record_status(ext4_sb_info_t *sb, int status);
int      ext4_unmount(vnode_t *root);
/* Persist a clean on-disk state for terminal system shutdown without freeing
 * the mounted instance; the global VFS shutdown gate remains closed after. */
int      ext4_shutdown_clean(vnode_t *root);
void     ext4_vnode_cache_prune_all(void);
/* Scoped fsync: flush only this vnode's data and allocation metadata. */
int      ext4_vn_sync(vnode_t *vn);
int      ext4_vn_sync_data(vnode_t *vn);

#endif
