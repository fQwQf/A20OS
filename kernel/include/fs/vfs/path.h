#ifndef _FS_VFS_PATH_H
#define _FS_VFS_PATH_H

#include "core/types.h"

struct vnode;
struct vnode *vfs_resolve_stat_nofollow(const char *path);
int path_is_beneath(const char *start, const char *resolved);
int vfs_path_join(const char *cwd, const char *path, char *out, size_t outsz);
void vfs_path_trim_trailing_slashes(char *path);
int vfs_path_split_parent_name(const char *path, char *parent, size_t parent_sz,
                               char *name, size_t name_sz);
int vfs_path_normalize_absolute(char *path);
int vfs_path_normalize_absolute_with_root(char *path, const char *root);

#endif
