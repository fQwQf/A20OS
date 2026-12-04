#ifndef A20_FS_BTRFS_H
#define A20_FS_BTRFS_H
#include "fs/vfs.h"

/* On success the mounted volume owns bc until this device leaves the filesystem or the last vnode is released. */
int btrfs_mount(struct bcache *bc, int flags, const char *opts, const char *source, vnode_t **root);
int btrfs_fallocate(vfile_t *, unsigned mode, uint64_t off, uint64_t len);
int btrfs_unmount(vnode_t *root);
const char *btrfs_mount_source(vnode_t *root, const char *requested);
uint64_t btrfs_subvol_id(vnode_t *root);
struct block_dev;
bool btrfs_device_claimed(struct block_dev *device);
#endif
