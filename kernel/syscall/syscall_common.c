#include "syscall_internal.h"
#include "fs/vfs/mount.h"
#include "fs/vfs/path.h"
#include "sys/usercopy.h"

int syscall_sig_diag_count = 0;
int syscall_sleep_diag_count = 0;

/*
 * Build `base` + `rel` into `dst`, inserting one '/' between them when `sep`
 * is set and `base` does not already end in one. Returns the length written
 * or -ENAMETOOLONG.
 *
 * Path resolution runs this on every path-taking syscall, so it moves exactly
 * the bytes involved instead of walking a "%s" format; the no-op cases (empty
 * rel, no separator wanted) degrade to a single strcpy of `base`.
 */
static int path_build(char *dst, size_t dstsz, const char *base,
                      const char *rel, size_t rlen, bool sep)
{
    size_t blen = strlen(base);
    sep = sep && rlen > 0 && blen > 0 && base[blen - 1] != '/';
    size_t total = blen + (size_t)sep + rlen;
    if (total >= dstsz)
        return -ENAMETOOLONG;
    memcpy(dst, base, blen);
    if (sep)
        dst[blen] = '/';
    memcpy(dst + blen + sep, rel, rlen);
    dst[total] = '\0';
    return (int)total;
}

int syscall_path_at(int dirfd, const char *path, char *out, size_t outsz) {
    if (!path || !out || outsz == 0) return -EFAULT;
    task_t *t = proc_current();
    if (!t) return -ESRCH;
    size_t path_len = strlen(path);
    if (path_len >= outsz - 1)
        return -ENAMETOOLONG;

    const char *root = t->fs.root_path[0] ? t->fs.root_path : "/";
    bool rooted = strcmp(root, "/") != 0;
    size_t relative_limit = MIN(outsz, (size_t)MAX_PATH_LEN);
    int n;
    if (path[0] == '/') {
        if (!rooted) {
            memcpy(out, path, path_len + 1);
            return 0;
        }
        n = path_build(out, outsz, root, path, path_len > 1 ? path_len : 0, false);
    } else if (dirfd != AT_FDCWD) {
        vfile_t *vf = fdtable_get_file_ref(t, dirfd, NULL);
        if (!vf)
            return -EBADF;
        if (!vf->vnode)
            n = -EBADF;
        else if (vf->vnode->type != VFS_FT_DIR)
            n = -ENOTDIR;
        else if (!vf->path[0])
            n = -EINVAL;
        else {
            /* An open directory already records its global path. Borrow it
             * while its file is pinned and check the caller's root boundary. */
            n = path_build(out, relative_limit, vf->path, path, path_len, true);
            if (n >= 0 && rooted && !path_is_beneath(root, vf->path))
                n = -EACCES;
        }
        vfs_put_file(vf);
    } else {
        const char *cwd = t->fs.cwd[0] ? t->fs.cwd : "/";
        if (!rooted)
            n = path_build(out, relative_limit, cwd, path, path_len, true);
        else {
            char joined[MAX_PATH_LEN];
            n = path_build(joined, sizeof(joined), cwd, path, path_len, true);
            if (n >= 0) {
                size_t rlen = n == 1 && joined[0] == '/' ? 0 : (size_t)n;
                n = path_build(out, outsz, root, joined, rlen, false);
            }
        }
    }
    if (n < 0)
        return n;
    if (rooted)
        vfs_path_normalize_absolute_with_root(out, root);
    return 0;
}

int syscall_user_path_at(int dirfd, const char *upath, char *out, size_t outsz,
                         bool allow_empty)
{
    if (!upath || !out || outsz == 0)
        return -EFAULT;
    long n = user_path_strncpy(out, upath, outsz);
    if (n < 0)
        return (int)n;
    if (out[0] == '\0')
        return allow_empty ? 0 : -ENOENT;
    task_t *t = proc_current();
    if (!t)
        return -ESRCH;
    if (out[0] == '/' &&
        (!t->fs.root_path[0] ||
         (t->fs.root_path[0] == '/' && t->fs.root_path[1] == '\0')))
        return 0;
    char kpath[MAX_PATH_LEN];
    size_t len = (size_t)n;
    if (len >= sizeof(kpath))
        return -ENAMETOOLONG;
    memcpy(kpath, out, len + 1);
    return syscall_path_at(dirfd, kpath, out, outsz);
}
