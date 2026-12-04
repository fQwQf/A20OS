#ifndef A20_BTRFS_ENGINE_H
#define A20_BTRFS_ENGINE_H
#include "core/types.h"
#include "uapi/linux/btrfs_ioctl.h"

struct bcache;
typedef struct btrfs_volume btrfs_volume_t;
typedef struct {
    uint64_t size, bytes, atime, ctime, mtime;
    uint32_t mode, uid, gid, links, atime_nsec, ctime_nsec, mtime_nsec, readonly, verity, rdev;
    uint64_t tree, ino;
} btrfs_attr_t;

typedef struct {
    uint64_t ino, next, raw_ino;
    uint8_t type, len;
    char name[256];
} btrfs_dirent_t;

typedef struct { struct bcache *bc; uint64_t capacity; } btrfs_member_t;
int a20_btrfs_probe_fsid(const btrfs_member_t *, uint8_t fsid[16]);
size_t a20_btrfs_member_count(const btrfs_volume_t *);
struct bcache *a20_btrfs_member_cache(const btrfs_volume_t *, size_t index);
int a20_btrfs_cancel_suspended(btrfs_volume_t *, uint64_t now);
/* rw is 1 for a writable mount, 0 for read-only with replay, and -1
 * for read-only media on which even mount-time recovery cannot write. */
int a20_btrfs_mount_members(const btrfs_member_t *, size_t count, int rw, const char *opts,
                            size_t opts_len, uint64_t (*clock)(void), btrfs_volume_t **, uint64_t *root_ino);
int a20_btrfs_mount(struct bcache *, uint64_t capacity, int rw, const char *opts, size_t opts_len,
                    btrfs_volume_t **, uint64_t *root_ino);
void a20_btrfs_drop(btrfs_volume_t *);
int a20_btrfs_attr(btrfs_volume_t *, uint64_t ino, btrfs_attr_t *);
void a20_btrfs_space(btrfs_volume_t *, uint64_t *total, uint64_t *used, uint64_t *sector);
int a20_btrfs_lookup(btrfs_volume_t *, uint64_t dir, const char *, size_t, uint64_t *ino);
int a20_btrfs_next(btrfs_volume_t *, uint64_t dir, uint64_t cookie, btrfs_dirent_t *);
int a20_btrfs_read(btrfs_volume_t *, uint64_t ino, uint64_t off, void *, size_t);
int a20_btrfs_verity_enable(btrfs_volume_t *, uint64_t, uint32_t alg, uint32_t block,
                            const uint8_t *salt, size_t salt_len, const uint8_t *sig, size_t sig_len);
int a20_btrfs_verity_measure(btrfs_volume_t *, uint64_t, uint16_t *alg, uint16_t *size, uint8_t digest[64]);
int a20_btrfs_verity_metadata(btrfs_volume_t *, uint64_t, uint64_t kind, uint64_t offset, void *, size_t);
int a20_btrfs_write(btrfs_volume_t *, uint64_t ino, uint64_t off, const void *, size_t, uint64_t now);
int a20_btrfs_clone(btrfs_volume_t *, uint64_t src, uint64_t src_off, uint64_t dst, uint64_t dst_off,
                    uint64_t len, uint64_t now, int drop_privs);
int a20_btrfs_truncate(btrfs_volume_t *, uint64_t ino, uint64_t size, uint64_t now);
int a20_btrfs_create(btrfs_volume_t *, uint64_t dir, const char *, size_t, uint32_t mode,
                     uint32_t uid, uint32_t gid, uint64_t now, uint64_t *ino);
int a20_btrfs_mknod(btrfs_volume_t *, uint64_t dir, const char *, size_t, uint32_t mode,
                    uint32_t rdev, uint32_t uid, uint32_t gid, uint64_t now, uint64_t *ino);
int a20_btrfs_remove(btrfs_volume_t *, uint64_t dir, const char *, size_t,
                     int is_dir, int retain_inode, uint64_t now);
int a20_btrfs_rename(btrfs_volume_t *, uint64_t old_dir, const char *, size_t,
                     uint64_t new_dir, const char *, size_t, uint32_t flags,
                     int retain_target, uint64_t now);
int a20_btrfs_reap(btrfs_volume_t *, uint64_t ino);

int a20_btrfs_link(btrfs_volume_t *, uint64_t dir, const char *, size_t, uint64_t target, uint64_t now);
int a20_btrfs_symlink(btrfs_volume_t *, uint64_t dir, const char *, size_t, const char *, size_t, uint32_t uid, uint32_t gid, uint64_t now);
int a20_btrfs_setattr(btrfs_volume_t *, uint64_t ino, int mode, int uid, int gid, const uint64_t times[6], uint32_t mask);
int a20_btrfs_xattr(btrfs_volume_t *, uint64_t ino, unsigned op, const char *, size_t, void *, size_t size, int flags, uint64_t now);
int a20_btrfs_search(btrfs_volume_t *, uint64_t handle, btrfs_search_key_t *, void *out,
                     size_t capacity, size_t *used, int v2);
struct bcache *a20_btrfs_scrub_cache(const btrfs_volume_t *, uint64_t devid);
int a20_btrfs_scrub_step(btrfs_volume_t *, uint64_t devid, uint64_t cursor, uint64_t end, bool readonly,
                         bool first, int (*read_media)(struct bcache *, uint64_t, void *, size_t),
                         btrfs_scrub_progress_t *);
int a20_btrfs_balance_start(btrfs_volume_t *, const btrfs_balance_args_t *);
int a20_btrfs_balance_step(btrfs_volume_t *, const uint32_t *operation, btrfs_balance_args_t *);
int a20_btrfs_balance_stop(btrfs_volume_t *, bool pause);
int a20_btrfs_balance_status(const btrfs_volume_t *, btrfs_balance_args_t *);
bool a20_btrfs_balance_pending(const btrfs_volume_t *);
int a20_btrfs_space_info(btrfs_volume_t *, btrfs_space_info_t *, size_t slots, uint64_t *count);
int a20_btrfs_fs_info(btrfs_volume_t *, uint64_t flags, void *out);
int a20_btrfs_fallocate(btrfs_volume_t *, uint64_t, uint32_t mode, uint64_t off, uint64_t len, uint64_t now, int drop_privs);
int a20_btrfs_file_flags(btrfs_volume_t *, uint64_t, uint32_t *, int set, int immutable_cap, uint64_t now);
int a20_btrfs_receive_fileattr(btrfs_volume_t *, uint64_t, uint64_t, int immutable_cap, uint64_t now);
int a20_btrfs_encoded_write(btrfs_volume_t *, uint64_t, uint64_t off, uint64_t len, uint64_t ram, uint64_t within,
                            uint32_t compression, const void *data, size_t size, uint64_t now, int drop_privs);
int a20_btrfs_flush(btrfs_volume_t *);
typedef struct { uint32_t progress, write_errors, read_errors; } btrfs_replace_counters_t;
void a20_btrfs_replace_status(const btrfs_volume_t *, btrfs_replace_status_t *);
int a20_btrfs_replace_device(btrfs_volume_t *, uint64_t id, struct bcache *source,
    const btrfs_member_t *target, bool avoid, uint32_t *operation, btrfs_replace_counters_t *,
    uint64_t started, uint64_t (*now)(void), size_t *index, int *keep_both);
int a20_btrfs_remove_device(btrfs_volume_t *, uint64_t id, struct bcache *, size_t *removed, uint32_t *operation);
int a20_btrfs_add_device(btrfs_volume_t *, const btrfs_member_t *, const uint8_t uuid[16], int *keep);
int a20_btrfs_dev_info(btrfs_volume_t *, btrfs_dev_info_t *, size_t *member);
int a20_btrfs_features(btrfs_volume_t *, uint64_t out[3]);
int a20_btrfs_quota(btrfs_volume_t *, uint64_t handle, uint32_t cmd, const uint64_t *args, size_t count);
int a20_btrfs_make_root(btrfs_volume_t *, uint64_t parent, const char *, size_t,
                        uint64_t source, int snapshot, int ro, const uint8_t uuid[16],
                        uint32_t uid, uint32_t gid, uint32_t mode, uint64_t now, const uint64_t *inherit, size_t words);
int a20_btrfs_destroy_root(btrfs_volume_t *, uint64_t parent, const char *, size_t, uint64_t now);
int a20_btrfs_set_default(btrfs_volume_t *, uint64_t handle, uint64_t id);
struct btrfs_sender;
int a20_btrfs_send_begin(btrfs_volume_t *, uint64_t handle, uint64_t parent,
                         const uint64_t *clones, size_t count, uint64_t flags, uint32_t version,
                         struct btrfs_sender **out);
int a20_btrfs_send_next(btrfs_volume_t *, struct btrfs_sender *, const uint8_t **packet);
void a20_btrfs_send_drop(btrfs_volume_t *, struct btrfs_sender *);
int a20_btrfs_receive_info(btrfs_volume_t *, uint64_t handle, btrfs_received_t *, uint64_t sec, uint32_t nsec);
int a20_btrfs_set_root_flags(btrfs_volume_t *, uint64_t handle, uint64_t flags, uint64_t now);
int a20_btrfs_root_info(btrfs_volume_t *, uint64_t handle, btrfs_root_info_t *, int require_root);
#endif
