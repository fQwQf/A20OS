#ifndef A20_UAPI_LINUX_BTRFS_IOCTL_H
#define A20_UAPI_LINUX_BTRFS_IOCTL_H

/* Linux Btrfs subvolume ioctl wire formats. */
typedef struct {
    __UINT64_TYPE__ id;
    char name[256];
    __UINT64_TYPE__ parent, dir, generation, flags;
    __UINT8_TYPE__ uuids[48];
    __UINT64_TYPE__ transids[4];
    struct { __UINT64_TYPE__ sec; __UINT32_TYPE__ nsec; } times[4];
    __UINT64_TYPE__ reserved[8];
} btrfs_root_info_t;

typedef struct {
    __INT64_TYPE__ fd;
    __UINT64_TYPE__ transid, flags;
    union {
        __UINT64_TYPE__ unused[4];
        struct { __UINT64_TYPE__ inherit_size, inherit_ptr; };
    };
    union { char name[4040]; __UINT64_TYPE__ devid; };
} btrfs_vol_args_v2_t;
_Static_assert(sizeof(btrfs_vol_args_v2_t) == 4096, "Btrfs ioctl ABI");
typedef struct {
    __UINT64_TYPE__ flags, count, ref_copies, excl_copies, limits[5], groups[];
} btrfs_qgroup_inherit_t;
#define BT_QGROUP_INHERIT 4u

typedef struct {
    __INT64_TYPE__ fd;
    __UINT64_TYPE__ src_offset, length, dest_offset;
} btrfs_clone_range_t;
_Static_assert(sizeof(btrfs_clone_range_t) == 32, "Btrfs range clone ABI");
#define BT_CLONE         0x40049409u
#define BT_CLONE_RANGE   0x4020940du
#define BT_SNAP_CREATE   0x50009401u
#define BT_VOL_CREATE    0x5000940eu
#define BT_SNAP_DESTROY  0x5000940fu
#define BT_DEFAULT       0x40089413u
#define BT_SNAP_CREATE2  0x50009417u
#define BT_VOL_CREATE2   0x50009418u
typedef struct {
    __INT64_TYPE__ fd;
    __UINT64_TYPE__ count, clones, parent, flags;
    __UINT32_TYPE__ version;
    __UINT8_TYPE__ reserved[28];
} btrfs_send_args_t;
typedef struct { __UINT64_TYPE__ sec; __UINT32_TYPE__ nsec, pad; } btrfs_stream_time_t;
typedef struct {
    __UINT8_TYPE__ uuid[16];
    __UINT64_TYPE__ stransid, rtransid;
    btrfs_stream_time_t stime, rtime;
    __UINT64_TYPE__ flags, reserved[16];
} btrfs_received_t;
_Static_assert(sizeof(btrfs_send_args_t) == 72, "Btrfs send ABI");
_Static_assert(sizeof(btrfs_received_t) == 200, "Btrfs received root ABI");
typedef struct {
    __UINTPTR_TYPE__ iov, count;
    __INT64_TYPE__ offset;
    __UINT64_TYPE__ flags, length, ram, within;
    __UINT32_TYPE__ compression, encryption;
    __UINT8_TYPE__ reserved[64];
} btrfs_encoded_io_t;
#define BT_ENCODED_WRITE (0x40009440u | (sizeof(btrfs_encoded_io_t) << 16))
#define BT_FS_GETFLAGS (0x80006601u | (sizeof(long) << 16))
#define BT_FS_SETFLAGS (0x40006602u | (sizeof(long) << 16))
/* A20 receive extension. Argument is the stream's 64-bit FILEATTR word. */
#define A20_BTRFS_RECEIVE_FILEATTR 0x4008a201u
#define BT_SEND          0x40489426u
#define BT_SET_RECEIVED  0xc0c89425u
#define BT_SETFLAGS      0x4008941au
#define BT_GETFLAGS      0x80089419u
typedef struct {
    __UINT64_TYPE__ tree, min_object, max_object, min_offset, max_offset, min_gen, max_gen;
    __UINT32_TYPE__ min_type, max_type, count, padding;
    __UINT64_TYPE__ reserved[4];
} btrfs_search_key_t;
_Static_assert(sizeof(btrfs_search_key_t) == 104, "Btrfs tree search ABI");
#define BT_TREE_SEARCH   0xd0009411u
#define BT_TREE_SEARCH2  0xc0709411u
typedef struct {
    __UINT64_TYPE__ id;
    __UINT8_TYPE__ uuid[16];
    __UINT64_TYPE__ used, total;
    __UINT8_TYPE__ fsid[16];
    __UINT64_TYPE__ reserved[377];
    char path[1024];
} btrfs_dev_info_t;
_Static_assert(sizeof(btrfs_dev_info_t) == 4096, "Btrfs device info ABI");
typedef struct {
    __INT64_TYPE__ fd;
    char name[4088];
} btrfs_vol_args_t;
_Static_assert(sizeof(btrfs_vol_args_t) == 4096, "Btrfs volume ioctl ABI");
typedef struct {
    __UINT64_TYPE__ state, progress, started, stopped, write_errors, read_errors;
} btrfs_replace_status_t;
typedef struct {
    __UINT64_TYPE__ cmd, result;
    union {
        struct { __UINT64_TYPE__ id, avoid; char source[1025], target[1025]; } start;
        btrfs_replace_status_t status;
    };
    __UINT64_TYPE__ spare[64];
} btrfs_replace_args_t;
_Static_assert(sizeof(btrfs_replace_args_t) == 2600, "Btrfs replace ABI");
enum { BT_REPLACE_START, BT_REPLACE_STATUS, BT_REPLACE_CANCEL };
enum { BT_REPLACE_OK, BT_REPLACE_NOT_STARTED, BT_REPLACE_ALREADY_STARTED, BT_REPLACE_SCRUB_IN_PROGRESS };
typedef struct {
    __UINT64_TYPE__ data_extents, tree_extents, data_bytes, tree_bytes;
    __UINT64_TYPE__ read_errors, csum_errors, verify_errors, no_csum, csum_discards, super_errors;
    __UINT64_TYPE__ malloc_errors, uncorrectable, corrected, last_physical, unverified;
} btrfs_scrub_progress_t;
typedef struct {
    __UINT64_TYPE__ devid, start, end, flags;
    btrfs_scrub_progress_t progress;
    __UINT64_TYPE__ state, reserved[108]; /* state is only used by the A20 history ioctl */
} btrfs_scrub_args_t;
_Static_assert(sizeof(btrfs_scrub_args_t) == 1024, "Btrfs scrub ABI");
#define BT_SCRUB 0xc400941bu
#define BT_SCRUB_CANCEL 0x941cu
#define BT_SCRUB_PROGRESS 0xc400941du
#define BT_SCRUB_READONLY 1u
#define A20_SCRUB_STATUS 0xc400a202u
#define A20_SCRUB_RESUME 0xc400a203u
enum { BT_SCRUB_RUNNING = 1, BT_SCRUB_FINISHED, BT_SCRUB_CANCELED, BT_SCRUB_FAILED };
#define BT_DEV_REPLACE (0xc0009435u | (sizeof(btrfs_replace_args_t) << 16))
#define BT_DEVICE_SPEC_BY_ID 8u
#define BT_RM_DEV        0x5000940bu
#define BT_RM_DEV_V2     0x5000943au
#define BT_ADD_DEV       0x5000940au
typedef struct { __UINT64_TYPE__ flags, total, used; } btrfs_space_info_t;
typedef struct { __UINT64_TYPE__ slots, count; btrfs_space_info_t spaces[]; } btrfs_space_args_t;
_Static_assert(sizeof(btrfs_space_info_t) == 24 && sizeof(btrfs_space_args_t) == 16, "Btrfs space info ABI");
#define BT_SPACE_GLOBAL_RSV (1ULL << 49)
typedef struct {
    __UINT64_TYPE__ profiles, usage, devid, pstart, pend, vstart, vend, target, flags, limit;
    __UINT32_TYPE__ stripes_min, stripes_max;
    __UINT64_TYPE__ reserved[6];
} btrfs_balance_filter_t;
typedef struct {
    __UINT64_TYPE__ flags, state;
    btrfs_balance_filter_t filters[3]; /* data, metadata, system */
    __UINT64_TYPE__ expected, considered, completed, reserved[72];
} btrfs_balance_args_t;
_Static_assert(sizeof(btrfs_balance_args_t) == 1024 && sizeof(btrfs_balance_filter_t) == 136, "Btrfs balance ABI");
#define BT_BALANCE        0x5000940cu
#define BT_BALANCE_V2     0xc4009420u
#define BT_BALANCE_CTL    0x40049421u
#define BT_BALANCE_STATUS 0x84009422u
#define BT_SPACE_INFO    0xc0109414u
#define BT_DEV_INFO      0xd000941eu
#define BT_FS_INFO       0x8400941fu
#define BT_GET_FEATURES  0x80189439u
#define BT_QUOTA_CTL     0xc0109428u
#define BT_QGROUP_ASSIGN 0x40189429u
#define BT_QGROUP_CREATE 0x4010942au
#define BT_QGROUP_LIMIT  0x8030942bu
#define BT_QUOTA_RESCAN  0x4040942cu
#define BT_RESCAN_STATUS 0x8040942du
#define BT_RESCAN_WAIT   0x0000942eu
#define BT_GETINFO       (0x8000943cu | (sizeof(btrfs_root_info_t) << 16))
#define BT_SNAP_DESTROY2 0x5000943fu

#endif
