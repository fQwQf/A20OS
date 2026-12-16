#include "fs/tty_control.h"
/*
 * A20OS — Virtual Filesystem (VFS)
 *
 * Provides a unified fd-based interface over:
 *   - ramfs  (always present, mounted at /)
 *   - fat32  (mounted at /mnt or wherever the block device is)
 *   - devfs  (virtual devices: stdin, stdout, stderr, null, zero)
 *
 * All process file descriptors go through this layer.
 * Inspired by RocketOS fs/ and Linux VFS.
 */

#include "fs/quota.h"
#include "fs/vfs.h"
#include "fs/vfs/dcache.h"
#include "fs/vfs/file.h"
#include "fs/vfs/mount.h"
#include "fs/vfs/mntns.h"
#include "fs/vfs/path.h"
#include "fs/vfs/path_walk_state.h"
#include "fs/vfs/stat_perm.h"
#include "fs/vfs/mutate_state.h"
#include "fs/file.h"
#include "fs/fdtable.h"
#include "ipc/signalfd.h"
#include "fs/locks.h"
#include "fs/page_cache.h"
#include "fs/inotify.h"
#include "security/landlock.h"
#include "ipc/ipc.h"
#include "fs/pipe.h"
#include "fs/memfd.h"
#include "fs/ramfs.h"
#include "fs/devfs.h"
#include "fs/fat32.h"
#include "fs/ext4.h"
#include "mm/mm.h"
#include "proc/proc.h"
#include "proc/signal.h"
#include <limits.h>
#include "core/string.h"
#include "core/stdio.h"
#include "core/panic.h"
#include "core/consts.h"
#include "core/defs.h"
#include "core/klog.h"
#include "core/lock.h"
#include "drivers/block/virtio_blk.h"
#include "fs/block_cache.h"
#include "drivers/block/virtio_blk.h"
#include "fs/block_cache.h"
#include "net/socket.h"


vnode_t *vfs_resolve_no_follow_final(const char *path);

/*
 * VFS_CONCURRENCY_SMOKE_MATRIX:
 * - Static gate covers close/read/write reference helpers, fd dup/close paths,
 *   rename/unlink/open dcache invalidation, symlink loop handling, and
 *   mount/unmount root-reference release rules.
 * - Runtime expansion should add parallel close/read/write, rename/unlink/open,
 *   symlink loop, mount/unmount, and dup/close_range smoke once the harness can
 *   drive filesystem workloads under QEMU deterministically.
 */

static void vfs_release_open_file_locks(vfile_t *vf, int gfd);

/* Per-task lookup error (vfs_lookup_errno/vfs_set_lookup_errno).  Only the
 * pre-task boot path resolves through the static fallback. */
static int g_lookup_errno_boot;

int vfs_lookup_errno(void)
{
    task_t *t = proc_current();
    return t ? t->lookup_errno : g_lookup_errno_boot;
}

void vfs_set_lookup_errno(int err)
{
    task_t *t = proc_current();
    if (t)
        t->lookup_errno = err;
    else
        g_lookup_errno_boot = err;
}

/* Path resolution moved to fs/vfs/path_resolution.c */

/* ============================================================
 * VFS open / close
 * ============================================================ */

static int relative_path_stays_beneath(const char *relpath) {
    int depth = 0;
    const char *p = relpath;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != '/') end++;
        size_t clen = (size_t)(end - p);
        if (clen == 1 && p[0] == '.') {
        } else if (clen == 2 && p[0] == '.' && p[1] == '.') {
            depth--;
            if (depth < 0) return 0;
        } else {
            depth++;
        }
        p = end;
    }
    return 1;
}

int vfs_proc_fd_target(const char *path, task_t **task_out, int *fd_out)
{
    if (!path || path[0] != '/' || path[1] != 'p' || strncmp(path, "/proc/", 6) != 0)
        return 0;

    const char *p = path + 6;
    task_t *task;
    if (strncmp(p, "self/fd/", 8) == 0) {
        task = proc_get(proc_current());
        p += 8;
    } else {
        if (*p < '0' || *p > '9')
            return 0;
        int pid = 0;
        while (*p >= '0' && *p <= '9') {
            if (pid > 4194304 / 10)
                return -ENOENT;
            pid = pid * 10 + (*p - '0');
            if (pid > 4194304)
                return -ENOENT;
            p++;
        }
        if (strncmp(p, "/fd/", 4) != 0)
            return 0;
        task = proc_find_get(pid);
        p += 4;
    }
    if (!task)
        return -ENOENT;
    if (*p < '0' || *p > '9') {
        proc_put(task);
        return -ENOENT;
    }

    int fd = 0;
    while (*p >= '0' && *p <= '9') {
        if (fd > (MAX_FILES - 1) / 10)
            goto invalid;
        fd = fd * 10 + (*p++ - '0');
        if (fd >= MAX_FILES)
            goto invalid;
    }
    if (*p != '\0')
        goto invalid;
    *task_out = task;
    *fd_out = fd;
    return 1;

invalid:
    proc_put(task);
    return -ENOENT;
}

/* Called on the canonical path of the same pinned vnode that open will
 * use, before create/truncate/backend open can have any side effects. */
static uint64_t vfs_landlock_need(int flags, int type)
{
    uint64_t need = 0;
    if (type == VFS_FT_DIR)
        need = LANDLOCK_ACCESS_FS_READ_DIR;
    else {
        if (vfs_should_read(flags)) need |= LANDLOCK_ACCESS_FS_READ_FILE;
        if (vfs_should_write(flags) || (flags & O_TRUNC))
            need |= LANDLOCK_ACCESS_FS_WRITE_FILE;
    }
    return need;
}

static int vfs_landlock_open(const char *path, const vnode_t *vn, int flags,
                             int type)
{
    return landlock_check_object(path, vn, vfs_landlock_need(flags, type));
}

/* A missing final component is checked against the pinned parent directory;
 * the anchor hierarchy is the same one the eventual child would occupy. */
static int vfs_landlock_create(const char *path, const vnode_t *parent,
                               int flags, int type)
{
    return landlock_check_parent(path, parent, vfs_landlock_need(flags, type));
}

static int vfs_install_open_fd(vfile_t *vf, int fd_flags, bool *finish_fifo)
{
    /* Inspect this owned file before the descriptor becomes visible. */
    *finish_fifo = fifo_open_needs_finish(vf);
    return fdtable_install_current_vfile(vf, fd_flags);
}

static bool vfs_exclusive_create(int flags)
{
    return (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);
}

static bool vfs_endpoint_path(const vnode_t *vn, int flags)
{
    if (!(flags & O_PATH) || !vn) return false;
    unsigned type = vn->mode & S_IFMT;
    return type == S_IFCHR || type == S_IFBLK || type == S_IFIFO || type == S_IFSOCK;
}

/* Mount-level device policy, checked before a vnode's own mode.
 *
 * MS_NODEV is a property of the mount, not of the inode: opening a device
 * node through a filesystem mounted with it must fail even when the node's
 * mode allows the caller.  Without this check a user could mount a filesystem
 * image (or reach an attached one) and open nodes by inode number that the
 * mount explicitly marked unusable. */
static int vfs_open_mount_policy(vnode_t *vn, int flags)
{
    if (!vn || !vn->mnt || vfs_endpoint_path(vn, flags))
        return 0;
    if (!(vn->mnt->flags & VFS_MOUNT_NODEV))
        return 0;
    uint32_t mode = vn->mode;
    if (!mode) {
        kstat_t st;
        if (vfs_vnode_stat(vn, &st) == 0)
            mode = st.st_mode;
    }
    uint32_t fmt = mode & S_IFMT;
    if (fmt == S_IFCHR || fmt == S_IFBLK)
        return -EACCES;
    return 0;
}

vfile_t *vfs_open_path(vnode_t *vn, int flags)
{
    static vfile_ops_t path_ops;
    vfile_t *vf = vfile_alloc();
    if (vf) {
        vf->ops = &path_ops;
        vf->flags = flags;
        vf->vnode = vn;
        vnode_get(vn);
        vfile_ref_init(vf, 1);
    }
    return vf;
}

/* A path-only open on devfs must not initialize a driver. Filesystems
 * which manage remote-open lifetimes handle their own path-only opens. */
static vfile_t *vfs_dispatch_open(vnode_t *vn, int flags)
{
    unsigned type = vn->mode & S_IFMT;
    if ((flags & O_PATH) && vn->mnt && vn->mnt->type != FS_TYPE_UXFS &&
        (vn->mnt->type == FS_TYPE_DEVFS || type == S_IFCHR || type == S_IFBLK))
        return vfs_open_path(vn, flags);
    return vn->ops->open(vn, flags);
}

static int vfs_open_flags(int flags)
{
    return (flags & O_PATH) ? flags & (O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : flags;
}

static int vfs_proc_fd_open(const char *path, int flags, bool *finish_fifo)
{
    task_t *task = NULL;
    int fd = -1;
    int match = vfs_proc_fd_target(path, &task, &fd);
    if (match <= 0)
        return match;
    if (!proc_task_may_access(proc_current(), task)) {
        proc_put(task);
        return -EACCES;
    }
    vfile_t *vf = fdtable_get_file_ref(task, fd, NULL);
    if (!vf) {
        proc_put(task);
        return -ENOENT;
    }
    if (vfs_exclusive_create(flags)) {
        vfs_put_file(vf);
        proc_put(task);
        return -EEXIST;
    }

    vnode_t *vn = vf->vnode;
    char target_path[MAX_PATH_LEN];
    if (vn)
        vnode_get(vn);
    strncpy(target_path, vf->path, sizeof(target_path) - 1);
    target_path[sizeof(target_path) - 1] = '\0';
    vfs_put_file(vf);
    proc_put(task);
    if (!vn)
        return -ENXIO;
    int policy = vfs_open_mount_policy(vn, flags);
    if (policy < 0) { vnode_put(vn); return policy; }
    int lr = vfs_landlock_open(target_path, vn, flags, vn->type);
    if (lr < 0) { vnode_put(vn); return lr; }

    if ((flags & O_DIRECTORY) && vn->type != VFS_FT_DIR) {
        vnode_put(vn);
        return -ENOTDIR;
    }
    int mask = 0;
    if (vfs_should_read(flags))
        mask |= R_OK;
    if (vfs_should_write(flags) || (flags & O_TRUNC))
        mask |= W_OK;
    if (mask && !vfs_endpoint_path(vn, flags)) {
        int perm = vfs_vnode_permission(vn, mask);
        if (perm < 0) {
            vnode_put(vn);
            return perm;
        }
    }
    if (vn->type == VFS_FT_DIR && vfs_should_write(flags)) {
        vnode_put(vn);
        return -EISDIR;
    }
    if ((flags & O_TRUNC) && (vn->mode & S_IFMT) == S_IFREG &&
        vn->ops && vn->ops->truncate) {
        int r = vfs_truncate_vnode(vn, 0);
        if (r < 0) {
            vnode_put(vn);
            return r;
        }
    }
    if (!vn->ops || !vn->ops->open) {
        vnode_put(vn);
        return -ENXIO;
    }

    vfile_t *opened = vfs_dispatch_open(vn, flags);
    if (!opened) {
        task_t *cur = proc_current();
        int open_err = cur ? cur->vfs_open_errno : 0;
        if (cur)
            cur->vfs_open_errno = 0;
        vnode_put(vn);
        return open_err ? open_err : -ENOMEM;
    }
    strncpy(opened->path, target_path, MAX_PATH_LEN - 1);
    opened->path[MAX_PATH_LEN - 1] = '\0';
    mount_t *counted_mnt = opened->vnode ? opened->vnode->mnt : NULL;
    if (counted_mnt) {
        vfs_mount_vfile_get(counted_mnt);
        opened->mount_open_counted = 1;
    }
    int opened_fd = vfs_install_open_fd(opened, 0, finish_fifo);
    if (opened_fd < 0) {
        vfs_put_file(opened);
        vnode_put(vn);
        return -EMFILE;
    }
    vnode_put(vn);
    return opened_fd;
}

static int vfs_open_vnode_impl(struct vnode *vn, int flags, bool *finish_fifo)
{
    if (!vn || !vn->ops || !vn->ops->open) {
        if (vn) vnode_put(vn);
        return -ENXIO;
    }
    int policy = vfs_open_mount_policy(vn, flags);
    if (policy < 0) {
        vnode_put(vn);
        return policy;
    }
    vfile_t *opened = vfs_dispatch_open(vn, flags);
    if (!opened) {
        task_t *cur = proc_current();
        int error = cur ? cur->vfs_open_errno : 0;
        if (cur) cur->vfs_open_errno = 0;
        vnode_put(vn);
        return error ? error : -ENOMEM;
    }
    strncpy(opened->path, "handle", MAX_PATH_LEN - 1);
    opened->path[MAX_PATH_LEN - 1] = '\0';
    mount_t *counted_mnt = opened->vnode ? opened->vnode->mnt : NULL;
    if (counted_mnt) {
        vfs_mount_vfile_get(counted_mnt);
        opened->mount_open_counted = 1;
    }
    int ofd = vfs_install_open_fd(opened, 0, finish_fifo);
    if (ofd < 0) {
        vfs_put_file(opened);
        vnode_put(vn);
        return -EMFILE;
    }
    vnode_put(vn);
    return ofd;
}

/* No namespace mutation or filesystem I/O gate may be held across a FIFO
 * peer rendezvous. The descriptor owns the inode; this reference owns the
 * pipe while a signal or concurrent close resolves the pending open. */
static int vfs_finish_open(int fd, bool finish_fifo)
{
    if (fd < 0 || !finish_fifo) return fd;
    vfile_t *vf = fdtable_get_current_file_ref(fd);
    if (!vf) return -EBADF;
    int ret = fifo_finish_open(vf);
    vfs_put_file(vf);
    if (ret < 0) { fdtable_close_current(fd); return ret; }
    return fd;
}

int vfs_open_vnode(struct vnode *vn, int flags)
{
    int ret = mntns_mutation_enter();
    if (ret < 0) {
        vnode_put(vn);
        return ret;
    }
    bool finish_fifo = false;
    ret = vfs_open_vnode_impl(vn, vfs_open_flags(flags), &finish_fifo);
    mntns_mutation_leave();
    return vfs_finish_open(ret, finish_fifo);
}

static int vfs_root_absolute_path(char path[MAX_PATH_LEN], const char *root)
{
    if (strcmp(root, "/") != 0 && !path_is_beneath(root, path)) {
        char rooted[MAX_PATH_LEN];
        int len = snprintf(rooted, sizeof(rooted), "%s%s", root,
                           strcmp(path, "/") == 0 ? "" : path);
        if (len < 0 || len >= (int)sizeof(rooted))
            return -ENAMETOOLONG;
        memcpy(path, rooted, (size_t)len + 1);
    }
    return vfs_path_normalize_absolute_with_root(path, root);
}

static bool vfs_is_simple_abs_path(const char *path)
{
    if (!path || path[0] != '/')
        return false;
    if (path[1] == '\0')
        return true;
    size_t start = 1;
    size_t components = 0;
    for (size_t end = 1; end < MAX_PATH_LEN; end++) {
        char c = path[end];
        if (c != '/' && c != '\0')
            continue;
        size_t len = end - start;
        if (len == 0 || components == 64)
            return false;
        if (len <= 2 && path[start] == '.' &&
            (len == 1 || path[start + 1] == '.'))
            return false;
        if (c == '\0')
            return true;
        components++;
        start = end + 1;
    }
    return false;
}

static int vfs_open_create_missing(task_t *cur, const char *root, mount_t *mnt,
                                   char resolved[MAX_PATH_LEN], int flags,
                                   int mode, int type, vnode_t **vn_out)
{
    if (vfs_lookup_errno() && !(flags & O_CREAT))
        return vfs_lookup_errno();
    if (!(flags & O_CREAT)) {
        klog_event(KLOG_DEBUG, "VFS", "open '%s': not found, no O_CREAT\n", resolved);
        return -ENOENT;
    }
    if (mnt->flags & 1)
        return -EROFS;
    if (!mnt->root || !mnt->root->ops || !mnt->root->ops->create) {
        klog_event(KLOG_DEBUG, "VFS", "open '%s': root has no create ops\n", resolved);
        return -ENOSYS;
    }

    char parent_path[MAX_PATH_LEN];
    char fname[MAX_NAME_LEN];
    int sr = vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path),
                                        fname, sizeof(fname));
    if (sr < 0)
        return sr;

    char parent_resolved[MAX_PATH_LEN];
    int lookup_err = 0;
    vnode_t *parent = vnode_lookup_path_openat2(parent_path, mnt->path, root, 0,
                                                parent_resolved,
                                                sizeof(parent_resolved),
                                                &lookup_err);
    if (!parent)
        return lookup_err ? lookup_err : -ENOENT;
    if (parent->type != VFS_FT_DIR) {
        vnode_put(parent);
        return -ENOTDIR;
    }
    /* Rejoin only when symlink expansion changed the parent's canonical path. */
    if (strcmp(parent_resolved, parent_path) != 0)
        sr = vfs_path_join(parent_resolved, fname, resolved, MAX_PATH_LEN);
    else
        sr = 0;
    if (!sr)
        sr = vfs_landlock_create(resolved, parent, flags, type);
    if (sr < 0) {
        vnode_put(parent);
        return sr;
    }
    mnt = (parent->mnt && !parent->mnt->mnt_child)
              ? parent->mnt
              : vfs_find_mount(resolved);
    if (!mnt || (mnt->flags & 1)) {
        vnode_put(parent);
        return mnt ? -EROFS : -ENOENT;
    }
    if (vfs_vnode_permission(parent, W_OK | X_OK) < 0) {
        vnode_put(parent);
        return -EACCES;
    }
    if (!parent->ops || !parent->ops->create) {
        klog_event(KLOG_DEBUG, "VFS", "open '%s': parent has no create\n", resolved);
        vnode_put(parent);
        return -ENOSYS;
    }
    if (cur && quota_check_inode_mnt(parent->mnt, (uint32_t)cur->cred.euid,
                                     (uint32_t)cur->cred.egid) < 0) {
        vnode_put(parent);
        return -EDQUOT;
    }

    int cmode = (mode & S_IFMT) | ((mode & 07777) & ~(cur ? cur->fs.umask : 022));
    vnode_t *vn = NULL;
    int r = parent->ops->create(parent, fname, cmode, &vn);
    if (r == 0) {
        inotify_vnode_event(parent, fname, IN_CREATE);
        a20_fs_notify(parent, A20_EVENT_FS_CREATE, fname, 0, 0);
        vfs_dcache_set(parent, fname, vn);
        quota_account_inode_create(vn);
    }
    vnode_put(parent);
    if (r < 0) {
        klog_event(KLOG_DEBUG, "VFS", "open '%s': create failed r=%d\n", resolved, r);
        return r;
    }
    vfs_touch_mtime(vn);
    *vn_out = vn;
    return 0;
}

static int vfs_open_check_existing(vnode_t *vn, int flags)
{
    if ((flags & O_DIRECTORY) && vn->type != VFS_FT_DIR)
        return -ENOTDIR;
    int policy = vfs_open_mount_policy(vn, flags);
    if (policy < 0)
        return policy;
    int mask = 0;
    if (vfs_should_read(flags))
        mask |= R_OK;
    if (vfs_should_write(flags) || (flags & O_TRUNC))
        mask |= W_OK;
    if (mask && !vfs_endpoint_path(vn, flags)) {
        int perm = vfs_vnode_permission(vn, mask);
        if (perm < 0)
            return perm;
    }
    if (vn->type == VFS_FT_DIR && vfs_should_write(flags))
        return -EISDIR;
    return 0;
}

static int vfs_open_finish_vfile(task_t *cur, vnode_t *vn, const char *resolved,
                                 int flags, bool *finish_fifo)
{
    if ((flags & O_TRUNC) && (vn->mode & S_IFMT) == S_IFREG &&
        vn->ops && vn->ops->truncate) {
        int r = vfs_truncate_vnode(vn, 0);
        if (r < 0)
            return r;
    }
    if (!vn->ops || !vn->ops->open)
        return -ENOSYS;
    vfile_t *vf = vfs_dispatch_open(vn, flags);
    if (!vf) {
        int open_err = cur ? cur->vfs_open_errno : 0;
        if (cur)
            cur->vfs_open_errno = 0;
        return open_err ? open_err : -ENOMEM;
    }
    memcpy(vf->path, resolved, strlen(resolved) + 1);
    mount_t *counted_mnt = vn->mnt;
    if (counted_mnt) {
        vfs_mount_vfile_get(counted_mnt);
        vf->mount_open_counted = 1;
    }
    int ofd = vfs_install_open_fd(vf, flags & O_CLOEXEC, finish_fifo);
    if (ofd < 0) {
        vfs_put_file(vf);
        return -EMFILE;
    }
    return ofd;
}

static int vfs_open_impl(const char *path, int flags, int mode, bool *finish_fifo) {
    task_t *cur = proc_current();
    if (cur)
        cur->vfs_open_errno = 0;
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";
    char requested_buf[MAX_PATH_LEN];
    const char *requested = path;
    if (!(root[0] == '/' && root[1] == '\0' && vfs_is_simple_abs_path(path))) {
        const char *cwd = cur ? cur->fs.cwd : "/";
        int pr = vfs_path_join(cwd, path, requested_buf, sizeof(requested_buf));
        if (pr < 0)
            return pr;
        pr = vfs_root_absolute_path(requested_buf, root);
        if (pr < 0)
            return pr;
        requested = requested_buf;
    }

    if (requested[1] == 'p' && strncmp(requested, "/proc/", 6) == 0) {
        if (strcmp(requested, "/proc/self/exe") == 0) {
            const char *exe = cur && cur->exec_path[0] ? cur->exec_path : "/bin/sh";
            return vfs_open(exe, flags, mode);
        }
        int proc_fd_match = vfs_proc_fd_open(requested, flags, finish_fifo);
        if (proc_fd_match != 0)
            return proc_fd_match;
    }

    char resolved[MAX_PATH_LEN];
    int lookup_err = 0;
    bool exclusive = vfs_exclusive_create(flags);
    uint64_t walk_flags = exclusive ? VFS_WALK_NOFOLLOW_FINAL : 0;
    vnode_t *vn = vnode_lookup_path_openat2(requested, root, root, walk_flags,
                                            resolved, sizeof(resolved), &lookup_err);
    if (lookup_err)
        vfs_set_lookup_errno(lookup_err);
    mount_t *mnt = vn ? NULL : vfs_find_mount(resolved);
    if (!vn && !mnt)
        return -ENOENT;
    int type = vn ? vn->type :
        ((mode & S_IFMT) == S_IFDIR ? VFS_FT_DIR : VFS_FT_REGULAR);
    if (vn) {
        int lr = vfs_landlock_open(resolved, vn, flags, type);
        if (lr < 0) {
            vnode_put(vn);
            return lr;
        }
        if (exclusive) {
            vnode_put(vn);
            return -EEXIST;
        }
        int chk = vfs_open_check_existing(vn, flags);
        if (chk < 0) {
            vnode_put(vn);
            return chk;
        }
    } else {
        int cr = vfs_open_create_missing(cur, root, mnt, resolved, flags, mode,
                                         type, &vn);
        if (cr < 0)
            return cr;
    }
    int ofd = vfs_open_finish_vfile(cur, vn, resolved, flags, finish_fifo);
    vnode_put(vn);
    return ofd;
}

int vfs_open(const char *path, int flags, int mode)
{
    int ret = mntns_mutation_enter();
    if (ret < 0)
        return ret;
    bool finish_fifo = false;
    ret = vfs_open_impl(path, vfs_open_flags(flags), mode, &finish_fifo);
    mntns_mutation_leave();
    return vfs_finish_open(ret, finish_fifo);
}

int vfs_dirfd_path(int dirfd, char *out, size_t outsz) {
    task_t *cur = proc_current();
    if (dirfd == AT_FDCWD) {
        const char *cwd = cur && cur->fs.cwd[0] ? cur->fs.cwd : "/";
        if (strlen(cwd) >= outsz) return -ENAMETOOLONG;
        strncpy(out, cwd, outsz - 1);
        out[outsz - 1] = '\0';
        return 0;
    }
    vfile_t *vf = fdtable_get_current_file_ref(dirfd);
    if (!vf) return -EBADF;
    if (!vf->vnode || vf->vnode->type != VFS_FT_DIR) {
        vfs_put_file(vf);
        return -ENOTDIR;
    }
    if (!vf->path[0]) {
        vfs_put_file(vf);
        return -EINVAL;
    }
    if (strlen(vf->path) >= outsz) {
        vfs_put_file(vf);
        return -ENAMETOOLONG;
    }
    strncpy(out, vf->path, outsz - 1);
    out[outsz - 1] = '\0';
    vfs_put_file(vf);
    return 0;
}

/* Starting directory spelling for an open.  A NULL reference means the
 * caller's cwd, which is exactly the AT_FDCWD rule. */
static int vfs_start_path(vfile_t *dir, char *out, size_t outsz) {
    task_t *cur = proc_current();
    const char *path;
    if (!dir) {
        path = cur && cur->fs.cwd[0] ? cur->fs.cwd : "/";
    } else {
        if (!dir->vnode || dir->vnode->type != VFS_FT_DIR)
            return -ENOTDIR;
        if (!dir->path[0])
            return -EINVAL;
        path = dir->path;
    }
    size_t len = strlen(path);
    if (len >= outsz)
        return -ENAMETOOLONG;
    memcpy(out, path, len + 1);
    return 0;
}

/* Turn (start, path, resolve) into the canonical spelling used by path
 * lookup.  This is shared by fd-based and reference-based opens so the two
 * entry points cannot drift on absolute paths, chroot and openat2 rules. */
static int vfs_open_logical_path(const char *start, const char *path,
                                 uint64_t resolve, char *logical,
                                 size_t logical_sz) {
    if (!path) return -EFAULT;
    task_t *cur = proc_current();
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";

    if (path[0] == '/') {
        if (resolve & RESOLVE_IN_ROOT) {
            if (strcmp(start, "/") == 0)
                snprintf(logical, logical_sz, "%s", path);
            else
                snprintf(logical, logical_sz, "%s%s", start, path);
        } else {
            snprintf(logical, logical_sz, "%s", path);
        }
    } else {
        size_t slen = strlen(start);
        if (slen > 0 && start[slen - 1] == '/')
            snprintf(logical, logical_sz, "%s%s", start, path);
        else
            snprintf(logical, logical_sz, "%s/%s", start, path);
    }

    if (resolve & RESOLVE_IN_ROOT) {
        if (vfs_path_normalize_absolute_with_root(logical, start) < 0)
            return -ENAMETOOLONG;
    } else {
        if (vfs_path_normalize_absolute(logical) < 0)
            return -ENAMETOOLONG;
    }

    if (strcmp(root, "/") != 0 && !path_is_beneath(root, logical)) {
        char rooted[MAX_PATH_LEN];
        if (strcmp(logical, "/") == 0)
            snprintf(rooted, sizeof(rooted), "%s", root);
        else
            snprintf(rooted, sizeof(rooted), "%s%s", root, logical);
        if (vfs_path_normalize_absolute_with_root(rooted, root) < 0)
            return -ENAMETOOLONG;
        strncpy(logical, rooted, logical_sz - 1);
        logical[logical_sz - 1] = '\0';
    }

    if (resolve & RESOLVE_BENEATH) {
        if (path[0] != '/' && !relative_path_stays_beneath(path))
            return -EXDEV;
    }
    return 0;
}

int vfs_path_at_ref(vfile_t *dir, const char *path, char *out, size_t outsz,
                    bool root_bounded)
{
    if (!path) return -EFAULT;
    if (!out || !outsz) return -EINVAL;
    char start[MAX_PATH_LEN];
    int r = 0;
    /* An absolute spelling ignores the starting directory, including its
     * capability validation, exactly like POSIX openat/mkdirat. */
    if (path[0] != '/') {
        r = vfs_start_path(dir, start, sizeof(start));
        if (r < 0) return r;
        if (root_bounded && dir) {
            task_t *cur = proc_current();
            const char *root =
                cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";
            if (strcmp(root, "/") != 0 && !path_is_beneath(root, start))
                return -EACCES;
        }
    } else {
        start[0] = '/';
        start[1] = '\0';
    }
    char logical[MAX_PATH_LEN];
    r = vfs_open_logical_path(start, path, 0, logical, sizeof(logical));
    if (r < 0) return r;
    size_t len = strlen(logical);
    if (len >= outsz) return -ENAMETOOLONG;
    memcpy(out, logical, len + 1);
    return 0;
}

/* Resolve and open, returning a held vfile reference.  Callers run this under
 * the namespace mutation gate and perform any FIFO rendezvous after leaving
 * it.  Unlike the fd wrapper this never publishes a descriptor, so no
 * descriptor-table lock or quota is involved. */
static int vfs_open_ref_core(const char *start, const char *path, int flags,
                             int mode, uint64_t resolve, vfile_t **out) {
    if (!path || !out) return -EFAULT;
    *out = NULL;
    task_t *cur = proc_current();
    if (cur)
        cur->vfs_open_errno = 0;
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";

    char logical[MAX_PATH_LEN];
    int r = vfs_open_logical_path(start, path, resolve, logical, sizeof(logical));
    if (r < 0) return r;

    char resolved[MAX_PATH_LEN];
    int lookup_err = 0;
    bool exclusive = vfs_exclusive_create(flags);
    uint64_t walk_flags = exclusive ? resolve | VFS_WALK_NOFOLLOW_FINAL : resolve;
    vnode_t *vn = vnode_lookup_path_openat2(logical, start, root, walk_flags,
                                            resolved, sizeof(resolved), &lookup_err);
    int type = vn ? vn->type :
        ((mode & S_IFMT) == S_IFDIR ? VFS_FT_DIR : VFS_FT_REGULAR);
    int lr = vn ? vfs_landlock_open(resolved, vn, flags, type) : 0;
    if (lr < 0) { vnode_put(vn); return lr; }
    if (vn && exclusive) { vnode_put(vn); return -EEXIST; }

    if (!vn) {
        if (lookup_err == -ENOENT && (flags & O_CREAT)) {
            mount_t *mnt = vfs_find_mount(resolved);
            if (!mnt) return -ENOENT;
            if (mnt->flags & 1) return -EROFS;

            char parent_path[MAX_PATH_LEN];
            char fname[MAX_NAME_LEN];
            if (vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path),
                                            fname, sizeof(fname)) < 0)
                return -ENAMETOOLONG;

            char parent_canonical[MAX_PATH_LEN];
            vnode_t *parent = vnode_lookup_path_openat2(parent_path, start, root, resolve,
                                                        parent_canonical, sizeof(parent_canonical), &lookup_err);
            if (!parent || parent->type != VFS_FT_DIR) {
                vnode_put(parent);
                return lookup_err ? lookup_err : -ENOTDIR;
            }
            int cr = vfs_path_join(parent_canonical, fname, resolved, sizeof(resolved));
            if (!cr) cr = vfs_landlock_create(resolved, parent, flags, type);
            if (cr < 0) { vnode_put(parent); return cr; }
            mnt = vfs_find_mount(resolved);
            if (!mnt || (mnt->flags & 1)) {
                vnode_put(parent);
                return mnt ? -EROFS : -ENOENT;
            }
            if (vfs_vnode_permission(parent, W_OK | X_OK) < 0) {
                vnode_put(parent);
                return -EACCES;
            }
            if (!parent->ops || !parent->ops->create) {
                vnode_put(parent);
                return -ENOSYS;
            }
            if (cur && quota_check_inode_mnt(parent->mnt,
                                             (uint32_t)cur->cred.euid,
                                             (uint32_t)cur->cred.egid) < 0) {
                vnode_put(parent);
                return -EDQUOT;
            }

            int cmode = (mode & S_IFMT) | ((mode & 07777) & ~(cur ? cur->fs.umask : 022));
            cr = parent->ops->create(parent, fname, cmode, &vn);
            if (cr < 0) {
                vnode_put(parent);
                return cr;
            }
            quota_account_inode_create(vn);
            inotify_vnode_event(parent, fname, IN_CREATE);
            a20_fs_notify(parent, A20_EVENT_FS_CREATE, fname, 0, 0);
            vfs_dcache_invalidate(parent, fname);
            vfs_dcache_insert(parent, fname, vn);
            /* Keep the vnode returned by create canonical for subsequent
             * opens.  Shared-memory users commonly open the same new inode
             * once read-write and once read-only before unlinking it; making
             * a second vnode would split cached size and mmap page state. */
            vnode_put(parent);
            vfs_touch_mtime(vn);
        } else {
            return lookup_err ? lookup_err : -ENOENT;
        }
    }

    if ((flags & O_DIRECTORY) && vn->type != VFS_FT_DIR) {
        vnode_put(vn);
        return -ENOTDIR;
    }
    int policy = vfs_open_mount_policy(vn, flags);
    if (policy < 0) {
        vnode_put(vn);
        return policy;
    }
    int mask = 0;
    if (vfs_should_read(flags)) mask |= R_OK;
    if (vfs_should_write(flags) || (flags & O_TRUNC)) mask |= W_OK;
    if (mask && !vfs_endpoint_path(vn, flags)) {
        int perm = vfs_vnode_permission(vn, mask);
        if (perm < 0) {
            vnode_put(vn);
            return perm;
        }
    }
    if (vn->type == VFS_FT_DIR && vfs_should_write(flags)) {
        vnode_put(vn);
        return -EISDIR;
    }

    if ((flags & O_TRUNC) && (vn->mode & S_IFMT) == S_IFREG && vn->ops && vn->ops->truncate) {
        int r = vfs_truncate_vnode(vn, 0);
        if (r < 0) { vnode_put(vn); return r; }
    }

    if (!vn->ops || !vn->ops->open) {
        vnode_put(vn);
        return -ENOSYS;
    }
    vfile_t *vf = vfs_dispatch_open(vn, flags);
    if (!vf) {
        int open_err = cur ? cur->vfs_open_errno : 0;
        if (cur)
            cur->vfs_open_errno = 0;
        vnode_put(vn);
        return open_err ? open_err : -ENOMEM;
    }
    memcpy(vf->path, resolved, strlen(resolved) + 1);

    vnode_put(vn);
    *out = vf;
    return 0;
}

int vfs_open_ref(vfile_t *dir, const char *path, int flags, int mode,
                 uint64_t resolve, vfile_t **out)
{
    if (!path) return -EFAULT;
    if (!out) return -EINVAL;
    *out = NULL;

    char start[MAX_PATH_LEN];
    int ret = vfs_start_path(dir, start, sizeof(start));
    if (ret < 0) return ret;

    ret = mntns_mutation_enter();
    if (ret < 0) return ret;
    vfile_t *vf = NULL;
    ret = vfs_open_ref_core(start, path, flags, mode, resolve, &vf);
    mntns_mutation_leave();
    if (ret < 0) return ret;

    /* A blocking FIFO rendezvous sleeps; it must run with neither the
     * namespace gate nor any descriptor-table lock held.  The held vfile is
     * the open transaction until the caller publishes it. */
    if (fifo_open_needs_finish(vf)) {
        ret = fifo_finish_open(vf);
        if (ret < 0) {
            vfs_put_file(vf);
            return ret;
        }
    }
    *out = vf;
    return 0;
}

static int vfs_openat2_impl(int dirfd, const char *path, int flags, int mode,
                            uint64_t resolve) {
    if (!path) return -EFAULT;
    vfile_t *dir = NULL;
    if (dirfd != AT_FDCWD) {
        dir = fdtable_get_current_file_ref(dirfd);
        if (!dir) return -EBADF;
    }
    vfile_t *vf = NULL;
    int ret = vfs_open_ref(dir, path, flags, mode, resolve, &vf);
    if (dir) vfs_put_file(dir);
    if (ret < 0) return ret;

    int ofd = fdtable_install_current_vfile(vf, flags & O_CLOEXEC);
    if (ofd < 0) {
        vfs_put_file(vf);
        return -EMFILE;
    }
    return ofd;
}

int vfs_openat2(int dirfd, const char *path, int flags, int mode, uint64_t resolve)
{
    if (!path) return -EFAULT;
    /* Fail before path traversal, create or truncate when this task has no
     * descriptor number left.  Linux open(2) reports EMFILE without touching
     * the filesystem; doing the same keeps O_CREAT/O_TRUNC side effects out
     * of a call that cannot publish its result. */
    if (!fdtable_current_has_free_slot())
        return -EMFILE;
    return vfs_openat2_impl(dirfd, path, vfs_open_flags(flags), mode, resolve);
}

/* mknod creates directory metadata without opening an endpoint. In
 * particular mkfifo must neither rendezvous nor acquire read/write access. */
int vfs_mknod(const char *path, int mode, uint32_t rdev)
{
    int ret = mntns_mutation_enter();
    if (ret < 0) return ret;
    vnode_t *parent = NULL, *vn = NULL;
    task_t *task = proc_current();
    char resolved[MAX_PATH_LEN], parent_path[MAX_PATH_LEN], name[MAX_NAME_LEN];
    ret = vfs_path_join(task ? task->fs.cwd : "/", path, resolved, sizeof(resolved));
    if (ret < 0) goto out;
    const char *root = task && task->fs.root_path[0] ? task->fs.root_path : "/";
    ret = vfs_root_absolute_path(resolved, root);
    if (ret < 0) goto out;
    ret = vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path), name, sizeof(name));
    if (ret < 0) goto out;
    char canonical[MAX_PATH_LEN];
    int lookup_error = 0;
    parent = vnode_lookup_path_openat2(parent_path, root, root, 0,
                                       canonical, sizeof(canonical), &lookup_error);
    if (!parent) { ret = lookup_error ? lookup_error : -ENOENT; goto out; }
    if (parent->type != VFS_FT_DIR) { ret = -ENOTDIR; goto out; }
    ret = vfs_path_join(canonical, name, resolved, sizeof(resolved));
    if (ret < 0) goto out;
    if (parent->mnt && (parent->mnt->flags & VFS_MOUNT_RDONLY)) { ret = -EROFS; goto out; }
    ret = vfs_vnode_permission(parent, W_OK | X_OK);
    if (ret < 0) goto out;
    uint64_t right = LANDLOCK_ACCESS_FS_MAKE_REG;
    if ((mode & S_IFMT) == S_IFIFO)
        right = LANDLOCK_ACCESS_FS_MAKE_FIFO;
    else if ((mode & S_IFMT) == S_IFSOCK)
        right = LANDLOCK_ACCESS_FS_MAKE_SOCK;
    else if ((mode & S_IFMT) == S_IFCHR) {
        right = LANDLOCK_ACCESS_FS_MAKE_CHAR;
        /* Device nodes are not ordinary files: creating one can expose a
         * kernel driver path, so Linux requires CAP_MKNOD. */
        if (!proc_has_cap(task, CAP_MKNOD)) { ret = -EPERM; goto out; }
    } else if ((mode & S_IFMT) == S_IFBLK) {
        right = LANDLOCK_ACCESS_FS_MAKE_BLOCK;
        if (!proc_has_cap(task, CAP_MKNOD)) { ret = -EPERM; goto out; }
    }
    ret = landlock_check_parent(resolved, parent, right);
    if (ret < 0) goto out;
    if (!parent->ops || !parent->ops->mknod) {
        unsigned type = mode & S_IFMT;
        bool named_pipe = parent->mnt && (parent->mnt->type == FS_TYPE_RAMFS ||
                                          parent->mnt->type == FS_TYPE_EXT4);
        bool socket = named_pipe || (parent->mnt && parent->mnt->type == FS_TYPE_DEVFS);
        if (!parent->ops || !parent->ops->create ||
            (type != S_IFREG && !(type == S_IFIFO && named_pipe) &&
             !(type == S_IFSOCK && socket))) { ret = -EOPNOTSUPP; goto out; }
    }
    if (task && quota_check_inode_mnt(parent->mnt, task->cred.euid, task->cred.egid) < 0) {
        ret = -EDQUOT; goto out;
    }
    mode = (mode & S_IFMT) | ((mode & 07777) & ~(task ? task->fs.umask : 022));
    ret = parent->ops->mknod ? parent->ops->mknod(parent, name, mode, rdev, &vn)
                             : parent->ops->create(parent, name, mode, &vn);
    if (!ret) {
        vfs_dcache_invalidate(parent, name);
        vfs_dcache_insert(parent, name, vn);
        quota_account_inode_create(vn);
        inotify_vnode_event(parent, name, IN_CREATE);
        a20_fs_notify(parent, A20_EVENT_FS_CREATE, name, 0, 0);
    }
out:
    vnode_put(vn);
    vnode_put(parent);
    mntns_mutation_leave();
    return ret;
}

/* Runs when the last reference to an open file goes away: fire EventQ
 * destroy hooks (watches key on the vfile pointer), release file locks,
 * run the close op, free the vfile, drop the vnode. */
int vfs_finalize_closed_vfile(vfile_t *vf)
{
    if (!vf)
        return 0;
#ifdef CONFIG_UFS_CLOSE_TOKEN_SHUTDOWN_TRACE
    kinfo("[UFS-CT-TRACE] finalize_enter vf=%lu refs=%d mounted=%u deferred=%u token_cap=%u\n",
          (unsigned long)vf->identity, vfile_ref_read(vf),
          vf->mount_open_counted, vf->shutdown_deferred_close,
          vf->close_token_capable);
#endif
    vnode_t *vn = vf->vnode;
    unsigned long identity = (unsigned long)vf->identity;
    (void)identity; /* ktrace_vfs compiles away in non-trace builds. */
    int close_error = 0;
    if (!vf->finalize_started) {
        vf->finalize_started = 1;
        a20_eventq_on_vfile_destroy(vf);
        vfs_release_open_file_locks(vf, 0);
    }
    if (!vf->backend_close_done)
        close_error = vfile_backend_close(vf);
    if (close_error < 0 && !vf->backend_close_done) {
        /* fdtable already consumed the descriptor. Retain an internal vfile
         * reference and its mount ownership so system shutdown can retry a
         * known pre-CLOSE flush failure or fail closed on an ambiguous RPC. */
        vf->shutdown_deferred_close = 1;
        vfile_ref_init(vf, 1);
#ifdef CONFIG_UFS_CLOSE_TOKEN_SHUTDOWN_TRACE
        kinfo("[UFS-CT-TRACE] finalize_deferred vf=%lu err=%d refs=%d mounted=%u state=%u\n",
              (unsigned long)vf->identity, close_error,
              vfile_ref_read(vf), vf->mount_open_counted,
              vf->backend_close_state);
#endif
        vfile_finalize_done();
        return close_error;
    }
    /* A backend may retire local state after a proven peer death while
     * returning EIO. Preserve the error and release ownership exactly once. */
    vf->backend_close_done = 1;
    if (vf->backing_open && vfile_put_ref_only(vf->backing_open)) {
        int rc = vfs_finalize_closed_vfile(vf->backing_open);
        if (!close_error) close_error = rc;
    }
    if (vf->mount_open_counted && vn && vn->mnt) {
        vf->mount_open_counted = 0;
        vfs_mount_vfile_put(vn->mnt);
    }
    ktrace_vfs("[VFS] close: file=%p identity=%lu done err=%d\n",
               (void *)vf, identity, close_error);
    vfile_free(vf);
    vnode_put(vn);
    vfile_finalize_done();
    return close_error;
}

/*
 * Release a descriptor slot.
 *
 * Dropping the slot's vfile reference is not enough: files->fd[fd] stays
 * non-NULL, its open_mask bit stays set, and next_fd never rewinds, so
 * fdtable_install_vfile() eventually walks 0..MAX_FILES and returns EMFILE
 * against a table that is entirely empty.  Because install takes place in the
 * *calling task's* table, every internal vfs_open()/vfs_close() pair burned
 * one of that task's slots -- and the stat() shebang probe (see
 * path_is_shebang_script) does exactly such a pair on every stat of a
 * non-executable regular file, which is most of what a desktop session
 * touches.  xfce4-panel exhausted all MAX_FILES slots during its own startup
 * and GLib then hit EMFILE from g_wakeup_new().
 *
 * fdtable_close() releases the slot and does the teardown that used to live
 * here -- the vfile reference, the envelope registry entry, the per-process
 * file locks, and vfs_finalize_closed_vfile() (ops->close, vnode_put, the
 * destroy event).  With no current task the descriptor belongs to the boot
 * table, which has no owning task; fdtable_close_active() reaches that table
 * through fdtable_close_files(), so a descriptor opened before the first task
 * existed is released the same way.  Every boot-time caller in main.c,
 * driver_manager.c and elf.c stops using the descriptor immediately after the
 * close, so none of them depends on the slot staying open.
 */
int vfs_close(int fd) {
    return fdtable_close_active(fd);
}

/* ============================================================
 * Directory / File management
 * ============================================================ */

int vfs_mkdir(const char *path, int mode) {
    char resolved[MAX_PATH_LEN];
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    int pr = vfs_path_join(cwd, path, resolved, sizeof(resolved));
    if (pr < 0)
        return pr;
    vfs_path_trim_trailing_slashes(resolved);
    if (strcmp(resolved, "/") == 0)
        return -EEXIST;

    mount_t *mnt = vfs_find_mount(resolved);
    if (!mnt || !mnt->root) return -ENOENT;
    if (mnt->flags & VFS_MOUNT_RDONLY)
        return -EROFS;

    const char *rel = vfs_strip_mount_prefix(resolved, mnt);
    if (!rel[0])
        return -EEXIST;

    char parent_path[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    int sr = vfs_path_split_parent_name(rel, parent_path, sizeof(parent_path),
                                        name, sizeof(name));
    if (sr < 0)
        return sr;

    vnode_t *parent = vnode_lookup_path(mnt, parent_path);
    if (!parent) return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    if (parent->type != VFS_FT_DIR) {
        vnode_put(parent);
        return -ENOTDIR;
    }
    if (!parent->ops || !parent->ops->mkdir) {
        vnode_put(parent);
        return -ENOTDIR;
    }
    vnode_t *existing = NULL;
    if (parent->ops->lookup) {
        int lookup_r = parent->ops->lookup(parent, name, &existing);
        if (lookup_r == 0 && existing) {
            vnode_put(existing);
            vnode_put(parent);
            return -EEXIST;
        }
    }
    if (vfs_vnode_permission(parent, W_OK | X_OK) < 0) {
        vnode_put(parent);
        return -EACCES;
    }
    int ll = landlock_check_parent(resolved, parent,
                                   LANDLOCK_ACCESS_FS_MAKE_DIR);
    if (ll < 0) {
        vnode_put(parent);
        return ll;
    }
    int cmode = (mode & 07777) & ~(cur ? cur->fs.umask : 022);
    if (cur && quota_check_inode_mnt(mnt, (uint32_t)cur->cred.euid,
                                     (uint32_t)cur->cred.egid) < 0) {
        vnode_put(parent);
        return -EDQUOT;
    }
    int r = parent->ops->mkdir(parent, name, cmode);
    if (r == 0) {
        inotify_vnode_event(parent, name, IN_CREATE | IN_ISDIR);
        a20_fs_notify(parent, A20_EVENT_FS_CREATE, name, 0, 0);
        vfs_dcache_invalidate(parent, name);
        quota_account_inode_ids(mnt, cur ? (uint32_t)cur->cred.euid : 0,
                                cur ? (uint32_t)cur->cred.egid : 0);
    }
    vnode_put(parent);
    return r;
}

/* ---------------------------------------------------------------------------
 * Rust-owned directory-mutation orchestration (VFS_MUTATE_IMPL=rust)
 *
 * The engine owns the decision order of unlink/rmdir/rename; these callbacks
 * are the mechanical half -- the path plumbing (the Rust-owned string layer
 * plus the mount table), the vnode references, the filesystem
 * lookup/unlink/rmdir/rename calls, the permission and sticky checks, and the
 * notification/quota/dcache side effects.
 * ------------------------------------------------------------------------- */

static int mut_join(const char *cwd, const char *path, char *out, size_t outsz)
{
    return vfs_path_join(cwd, path, out, outsz);
}
static int mut_split(const char *path, char *parent, size_t psz, char *name,
                     size_t nsz, size_t max_path_len)
{
    (void)max_path_len; /* path.c bounds with its own MAX_PATH_LEN */
    return vfs_path_split_parent_name(path, parent, psz, name, nsz);
}
static int mut_norm(char *path, const char *root, size_t max_path_len)
{
    (void)max_path_len;
    return vfs_path_normalize_absolute_with_root(path, root);
}
static int mut_beneath(const char *s, const char *r) { return path_is_beneath(s, r); }
static void *mut_find_mount(const char *p) { return vfs_find_mount(p); }
static const char *mut_strip(const char *p, const void *m)
{
    return vfs_strip_mount_prefix(p, (const mount_t *)m);
}
static void *mut_mnt_root(const void *m) { return ((const mount_t *)m)->root; }
static int mut_mnt_type(const void *m) { return ((const mount_t *)m)->type; }
static void *mut_lookup_path(void *m, const char *r)
{
    return vnode_lookup_path((mount_t *)m, r);
}
static int mut_errno(void) { return vfs_lookup_errno(); }
static void mut_put(void *v) { vnode_put((vnode_t *)v); }
static int mut_type(const void *v) { return ((const vnode_t *)v)->type; }
static uint64_t mut_ino(const void *v) { return ((const vnode_t *)v)->ino; }
static size_t mut_size(const void *v) { return ((const vnode_t *)v)->size; }
static void *mut_mnt(const void *v) { return ((const vnode_t *)v)->mnt; }
static int mut_has_lookup(const void *d)
{
    const vnode_t *v = (const vnode_t *)d;
    return v->ops && v->ops->lookup ? 1 : 0;
}
static int mut_lookup(void *d, const char *n, void **o)
{
    vnode_t *dir = (vnode_t *)d;
    vnode_t *v = vfs_dcache_lookup(dir, n);
    if (v) {
        *o = v;
        return 0;
    }
    int r = dir->ops->lookup(dir, n, &v);
    *o = v;
    return r;
}
static int mut_has_unlink(const void *d)
{
    const vnode_t *v = (const vnode_t *)d;
    return v->ops && v->ops->unlink ? 1 : 0;
}
static int mut_has_rmdir(const void *d)
{
    const vnode_t *v = (const vnode_t *)d;
    return v->ops && v->ops->rmdir ? 1 : 0;
}
static int mut_has_rename(const void *d)
{
    const vnode_t *v = (const vnode_t *)d;
    return v->ops && v->ops->rename ? 1 : 0;
}
static int mut_do_unlink(void *d, const char *n)
{
    return ((vnode_t *)d)->ops->unlink((vnode_t *)d, n);
}
static int mut_do_rmdir(void *d, const char *n)
{
    return ((vnode_t *)d)->ops->rmdir((vnode_t *)d, n);
}
static int mut_do_rename(void *od, const char *on, void *nd, const char *nn, uint32_t f)
{
    return ((vnode_t *)od)->ops->rename((vnode_t *)od, on, (vnode_t *)nd, nn, f);
}
static int mut_perm(void *v, int mask) { return vfs_vnode_permission((vnode_t *)v, mask); }
static int mut_landlock_parent(const char *path, void *dir, uint64_t access)
{
    return landlock_check_parent(path, (vnode_t *)dir, access);
}
static int mut_sticky(void *d, void *victim)
{
    return vfs_sticky_may_remove((vnode_t *)d, (vnode_t *)victim);
}
static void mut_notify_delete(void *d, const char *n, int is_dir)
{
    inotify_vnode_event((vnode_t *)d, n, is_dir ? (IN_DELETE | IN_ISDIR) : IN_DELETE);
    a20_fs_notify(d, A20_EVENT_FS_DELETE, n, 0, 0);
}
static void mut_notify_rename(void *od, const char *on, void *nd, const char *nn)
{
    inotify_vnode_event((vnode_t *)od, on, IN_MOVED_FROM);
    a20_fs_notify(od, A20_EVENT_FS_RENAME, on, 0, 0);
    inotify_vnode_event((vnode_t *)nd, nn, IN_MOVED_TO);
    a20_fs_notify(nd, A20_EVENT_FS_RENAME, nn, 0, 0);
}
static void mut_notify_self(void *v) { inotify_vnode_event((vnode_t *)v, NULL, IN_DELETE_SELF); }
static void mut_quota(void *v, size_t sz) { quota_account_inode_remove((vnode_t *)v, sz); }
static void mut_dc_inv(void *d, const char *n) { vfs_dcache_invalidate((vnode_t *)d, n); }
static void mut_dc_inv_all(void) { vfs_dcache_invalidate_all(); }

static const struct vfs_mutate_ops g_mutate_ops = {
    .join = mut_join, .split_parent_name = mut_split, .normalize_with_root = mut_norm,
    .is_beneath = mut_beneath, .find_mount = mut_find_mount, .strip_mount_prefix = mut_strip,
    .mnt_root = mut_mnt_root, .mnt_type = mut_mnt_type, .lookup_path = mut_lookup_path,
    .lookup_errno = mut_errno, .vnode_put = mut_put, .vn_type = mut_type, .vn_ino = mut_ino,
    .vn_size = mut_size, .vn_mnt = mut_mnt, .has_lookup = mut_has_lookup, .lookup = mut_lookup,
    .has_unlink = mut_has_unlink, .has_rmdir = mut_has_rmdir, .has_rename = mut_has_rename,
    .do_unlink = mut_do_unlink, .do_rmdir = mut_do_rmdir, .do_rename = mut_do_rename,
    .permission = mut_perm, .sticky_may_remove = mut_sticky,
    .landlock_parent = mut_landlock_parent, .notify_delete = mut_notify_delete,
    .notify_rename = mut_notify_rename, .notify_self_delete = mut_notify_self,
    .quota_remove = mut_quota, .dcache_invalidate = mut_dc_inv,
    .dcache_invalidate_all = mut_dc_inv_all,
    .max_path_len = MAX_PATH_LEN, .max_name_len = MAX_NAME_LEN,
};


static int mut_has_lookup_rename_same_dir(const void *d)
{
    const vnode_t *v = (const vnode_t *)d;
    if (!v->ops || !v->ops->lookup)
        return 0;
    /* Same-directory flags==0 rename only probes children for the sticky-bit
     * gate; non-sticky directories (or CAP_FOWNER callers) always allow it. */
    if (v->mode && (!(v->mode & S_ISVTX) ||
                    proc_has_cap(proc_current(), CAP_FOWNER)))
        return 0;
    return 1;
}

static const struct vfs_mutate_ops g_mutate_ops_rename_same_dir = {
    .join = mut_join, .split_parent_name = mut_split, .normalize_with_root = mut_norm,
    .is_beneath = mut_beneath, .find_mount = mut_find_mount, .strip_mount_prefix = mut_strip,
    .mnt_root = mut_mnt_root, .mnt_type = mut_mnt_type, .lookup_path = mut_lookup_path,
    .lookup_errno = mut_errno, .vnode_put = mut_put, .vn_type = mut_type, .vn_ino = mut_ino,
    .vn_size = mut_size, .vn_mnt = mut_mnt, .has_lookup = mut_has_lookup_rename_same_dir,
    .lookup = mut_lookup, .has_unlink = mut_has_unlink, .has_rmdir = mut_has_rmdir,
    .has_rename = mut_has_rename, .do_unlink = mut_do_unlink, .do_rmdir = mut_do_rmdir,
    .do_rename = mut_do_rename, .permission = mut_perm, .sticky_may_remove = mut_sticky,
    .landlock_parent = mut_landlock_parent, .notify_delete = mut_notify_delete,
    .notify_rename = mut_notify_rename, .notify_self_delete = mut_notify_self,
    .quota_remove = mut_quota, .dcache_invalidate = mut_dc_inv,
    .dcache_invalidate_all = mut_dc_inv_all,
    .max_path_len = MAX_PATH_LEN, .max_name_len = MAX_NAME_LEN,
};

static bool vfs_paths_same_simple_dir(const char *a, const char *b)
{
    if (!vfs_is_simple_abs_path(a) || !vfs_is_simple_abs_path(b))
        return false;
    const char *sa = strrchr(a, '/');
    const char *sb = strrchr(b, '/');
    if (!sa || !sb || !sa[1] || !sb[1])
        return false;
    size_t pa = (size_t)(sa - a);
    size_t pb = (size_t)(sb - b);
    return pa == pb && (pa == 0 || memcmp(a, b, pa) == 0);
}

int vfs_unlink(const char *path) {
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    return a20_vfs_unlink(&g_mutate_ops, cwd, path);
}

int vfs_rename_flags(const char *old, const char *newpath, unsigned int flags) {
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";
    const struct vfs_mutate_ops *ops =
        (flags == 0 && root[0] == '/' && root[1] == '\0' &&
         vfs_paths_same_simple_dir(old, newpath))
            ? &g_mutate_ops_rename_same_dir
            : &g_mutate_ops;
    return a20_vfs_rename_flags(ops, cwd, root, old, newpath, flags);
}

int vfs_rename(const char *old, const char *newpath) {
    return vfs_rename_flags(old, newpath, 0);
}

int vfs_rmdir(const char *path) {
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    return a20_vfs_rmdir(&g_mutate_ops, cwd, path);
}

vnode_t *vfs_resolve_no_follow_final(const char *path) {
    if (!path || !*path) return NULL;

    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";

    char resolved[MAX_PATH_LEN];
    if (vfs_path_join(cwd, path, resolved, sizeof(resolved)) < 0)
        return NULL;
    if (strcmp(root, "/") != 0 && !path_is_beneath(root, resolved)) {
        char rooted[MAX_PATH_LEN];
        if (strcmp(resolved, "/") == 0)
            snprintf(rooted, sizeof(rooted), "%s", root);
        else
            snprintf(rooted, sizeof(rooted), "%s%s", root, resolved);
        strncpy(resolved, rooted, sizeof(resolved) - 1);
        resolved[sizeof(resolved) - 1] = '\0';
    }
    if (vfs_path_normalize_absolute_with_root(resolved, root) < 0)
        return NULL;
    vfs_path_trim_trailing_slashes(resolved);

    if (strcmp(resolved, "/") == 0)
        return vfs_resolve(resolved);

    char parent_path[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    if (vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path),
                                   name, sizeof(name)) < 0)
        return NULL;

    vnode_t *parent = vfs_resolve_at(parent_path, "/");
    if (!parent || parent->type != VFS_FT_DIR) {
        vnode_put(parent);
        return NULL;
    }

    vnode_t *vn = NULL;
    if (!parent->ops || !parent->ops->lookup) {
        vnode_put(parent);
        return NULL;
    }
    vn = vfs_dcache_lookup(parent, name);
    int r = 0;
    if (!vn) {
        r = parent->ops->lookup(parent, name, &vn);
        if (r == 0 && vn)
            vfs_dcache_insert(parent, name, vn);
    }
    vnode_put(parent);
    if (r < 0 || !vn)
        return NULL;
    return vn;
}


static int vfs_readlink_copy_target(const char *target, char *buf, size_t sz) {
    size_t len = strlen(target);
    if (len > sz) len = sz;
    memcpy(buf, target, len);
    return (int)len;
}

/*
 * Paths kept by vfiles and exec are global VFS paths.  A task's cwd and
 * procfs symlink results, however, are paths in that task's chroot-visible
 * namespace.  Translate only on the visibility boundary; callers doing VFS
 * lookup continue to use the physical path.
 */
const char *vfs_chroot_visible_path(task_t *task, const char *physical,
                                           char *visible, size_t visible_sz) {
    const char *root =
        task && task->fs.root_path[0] ? task->fs.root_path : "/";
    if (!physical || !visible || visible_sz == 0)
        return NULL;
    if (strcmp(root, "/") == 0 || !path_is_beneath(root, physical))
        return physical;
    const char *relative = physical + strlen(root);
    if (*relative == '\0')
        relative = "/";
    if (strlen(relative) >= visible_sz)
        return NULL;
    strcpy(visible, relative);
    return visible;
}

int vfs_readlinkat(int dirfd, const char *path, char *buf, size_t sz) {
    (void)dirfd;
    if (!path || !buf || sz == 0) return -EINVAL;
    char resolved[MAX_PATH_LEN];
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    int pr = vfs_path_join(cwd, path, resolved, sizeof(resolved));
    if (pr < 0)
        return pr;

    char visible_path[MAX_PATH_LEN];
    const char *visible =
        vfs_chroot_visible_path(cur, resolved, visible_path,
                                sizeof(visible_path));
    if (!visible)
        return -ENAMETOOLONG;

    if (strcmp(visible, "/proc/self/exe") == 0) {
        const char *exe = cur && cur->exec_path[0] ? cur->exec_path : "/bin/sh";
        char visible_exe[MAX_PATH_LEN];
        const char *target =
            vfs_chroot_visible_path(cur, exe, visible_exe,
                                    sizeof(visible_exe));
        return target ? vfs_readlink_copy_target(target, buf, sz)
                      : -ENAMETOOLONG;
    }

    if (strcmp(visible, "/proc/self/cwd") == 0) {
        const char *cwd_res = cur ? cur->fs.cwd : "/";
        return vfs_readlink_copy_target(cwd_res, buf, sz);
    }

    task_t *proc_fd_task = NULL;
    int proc_fd = -1;
    int proc_fd_match = vfs_proc_fd_target(resolved, &proc_fd_task, &proc_fd);
    if (proc_fd_match < 0)
        return proc_fd_match;
    if (proc_fd_match > 0) {
        if (!proc_task_may_access(proc_current(), proc_fd_task)) {
            proc_put(proc_fd_task);
            return -EACCES;
        }
        vfile_t *vf = fdtable_get_file_ref(proc_fd_task, proc_fd, NULL);
        if (!vf) {
            proc_put(proc_fd_task);
            return -ENOENT;
        }
        char visible_fd[MAX_PATH_LEN];
        const char *target =
            vf->path[0]
                ? vfs_chroot_visible_path(cur, vf->path, visible_fd,
                                          sizeof(visible_fd))
                : NULL;
        int r = target ? vfs_readlink_copy_target(target, buf, sz) : -ENOENT;
        vfs_put_file(vf);
        proc_put(proc_fd_task);
        return r;
    }

    /* Handle /proc/<pid>/exe and /proc/<pid>/cwd symlinks */
    if (strncmp(visible, "/proc/", 6) == 0) {
        const char *p = visible + 6;
        if (strncmp(p, "self/", 5) == 0) p += 5;
        int pid = 0;
        const char *q = p;
        while (*q >= '0' && *q <= '9') {
            pid = pid * 10 + (*q - '0');
            q++;
        }
        if (pid > 0 && q != p) {
            if (strcmp(q, "/exe") == 0) {
                task_t *t = proc_find_get(pid);
                if (!t)
                    return -ENOENT;
                if (!proc_task_may_access(cur, t)) {
                    proc_put(t);
                    return -EACCES;
                }
                const char *exe = t && t->exec_path[0] ? t->exec_path : "/bin/sh";
                char visible_exe[MAX_PATH_LEN];
                const char *target =
                    vfs_chroot_visible_path(cur, exe, visible_exe,
                                            sizeof(visible_exe));
                int r = target ? vfs_readlink_copy_target(target, buf, sz)
                               : -ENAMETOOLONG;
                proc_put(t);
                return r;
            }
            if (strcmp(q, "/cwd") == 0) {
                task_t *t = proc_find_get(pid);
                if (!t)
                    return -ENOENT;
                if (!proc_task_may_access(cur, t)) {
                    proc_put(t);
                    return -EACCES;
                }
                const char *cwd_res = t ? t->fs.cwd : "/";
                int r = vfs_readlink_copy_target(cwd_res, buf, sz);
                proc_put(t);
                return r;
            }
        }
    }

    char parent_path[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    int sr = vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path),
                                        name, sizeof(name));
    if (sr < 0)
        return sr;

    mount_t *mnt = vfs_find_mount(parent_path);
    if (!mnt) return -ENOENT;
    const char *rel = vfs_strip_mount_prefix(parent_path, mnt);
    vnode_t *parent = vnode_lookup_path(mnt, rel);
    if (!parent)
        return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    if (parent->type != VFS_FT_DIR) {
        vnode_put(parent);
        return -ENOTDIR;
    }
    if (vfs_vnode_permission(parent, X_OK) < 0) {
        vnode_put(parent);
        return -EACCES;
    }

    vnode_t *vn = NULL;
    if (parent->ops && parent->ops->lookup) {
        vn = vfs_dcache_lookup(parent, name);
        int r = 0;
        if (!vn) {
            r = parent->ops->lookup(parent, name, &vn);
            if (r == 0 && vn)
                vfs_dcache_insert(parent, name, vn);
        }
        if (r < 0 || !vn) {
            vnode_put(parent);
            return r < 0 ? r : -ENOENT;
        }
    } else {
        vnode_put(parent);
        return -ENOTDIR;
    }
    vnode_put(parent);

    /* Allow readlink() on a vnode whose ops implement it even when the
     * vnode is a directory: A20OS sysfs exposes /sys/dev/char/<maj>:<min>
     * as a real directory (libdrm walks device/drm beneath it) that also
     * answers readlink() with the class-device path.  On Linux the two are
     * symlinks to the same /sys/devices path; this keeps both views
     * consistent so libudev's udev_device_new_from_devnum() and an
     * enumerate from /sys/class produce the same syspath. */
    if (!vn->ops || !vn->ops->readlink) {
        vnode_put(vn);
        return -EINVAL;
    }
    int r = vn->ops->readlink(vn, buf, sz);
    vnode_put(vn);
    return r;
}

int vfs_link(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) return -EINVAL;
    vnode_t *target = vfs_resolve(oldpath);
    if (!target) return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    if (target->type == VFS_FT_DIR) {
        vnode_put(target);
        return -EPERM;
    }

    char resolved[MAX_PATH_LEN];
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    int pr = vfs_path_join(cwd, newpath, resolved, sizeof(resolved));
    if (pr < 0) {
        vnode_put(target);
        return pr;
    }

    char parent_path[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    int sr = vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path),
                                        name, sizeof(name));
    if (sr < 0) {
        vnode_put(target);
        return sr;
    }

    mount_t *mnt = vfs_find_mount(parent_path);
    if (!mnt) { vnode_put(target); return -ENOENT; }
    if (target->mnt != mnt) { vnode_put(target); return -EXDEV; }
    if (mnt->flags & VFS_MOUNT_RDONLY) {
        vnode_put(target);
        return -EROFS;
    }

    /* Protected hardlinks: a user that does not own the source may not create
     * another name for a set-id file, and otherwise needs write permission.
     * Without this a user could hardlink someone else's setuid binary into a
     * directory they control, then replace or exploit it. */
    if (!vfs_current_owns(target)) {
        uint32_t tmode = target->mode;
        if (!tmode) {
            kstat_t tst;
            if (vfs_vnode_stat(target, &tst) == 0)
                tmode = tst.st_mode;
        }
        if ((tmode & (S_ISUID | S_ISGID)) ||
            vfs_vnode_permission(target, W_OK) < 0) {
            vnode_put(target);
            return -EPERM;
        }
    }

    vnode_t *parent = vnode_lookup_path(mnt, vfs_strip_mount_prefix(parent_path, mnt));
    if (!parent || parent->type != VFS_FT_DIR) {
        vnode_put(parent);
        vnode_put(target);
        return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    }
    if (vfs_vnode_permission(parent, W_OK | X_OK) < 0) {
        vnode_put(parent);
        vnode_put(target);
        return -EACCES;
    }
    /* Creating a hard link moves a name between directories; Landlock treats
     * that as REFER for both the source and the new path. */
    if (landlock_check_object(oldpath, target, LANDLOCK_ACCESS_FS_REFER) < 0 ||
        landlock_check_parent(resolved, parent,
                              LANDLOCK_ACCESS_FS_REFER) < 0) {
        vnode_put(parent);
        vnode_put(target);
        return -EACCES;
    }
    if (!parent->ops || !parent->ops->link) {
        vnode_put(parent);
        vnode_put(target);
        return -ENOSYS;
    }
    int r = parent->ops->link(parent, name, target);
    if (r == 0) {
        inotify_vnode_event(parent, name, IN_CREATE);
        a20_fs_notify(parent, A20_EVENT_FS_CREATE, name, 0, 0);
        vfs_dcache_invalidate(parent, name);
    }
    vnode_put(parent);
    vnode_put(target);
    return r;
}

int vfs_symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath) return -EINVAL;

    char resolved[MAX_PATH_LEN];
    task_t *cur = proc_current();
    const char *cwd = cur ? cur->fs.cwd : "/";
    int pr = vfs_path_join(cwd, linkpath, resolved, sizeof(resolved));
    if (pr < 0)
        return pr;

    char parent_path[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    int sr = vfs_path_split_parent_name(resolved, parent_path, sizeof(parent_path),
                                        name, sizeof(name));
    if (sr < 0)
        return sr;

    mount_t *mnt = vfs_find_mount(parent_path);
    if (!mnt) return -ENOENT;
    if (mnt->flags & VFS_MOUNT_RDONLY)
        return -EROFS;
    const char *rel = vfs_strip_mount_prefix(parent_path, mnt);
    vnode_t *parent = vnode_lookup_path(mnt, rel);
    if (!parent || parent->type != VFS_FT_DIR) {
        vnode_put(parent);
        return -ENOENT;
    }

    /* Creating a symlink writes a new directory entry: it needs W_OK|X_OK on
     * the parent and must honour both the read-only mount and Landlock's
     * MAKE_SYM right.  The old body called the backend directly, which made
     * symlink(2) the one create path with no DAC at all. */
    if (vfs_vnode_permission(parent, W_OK | X_OK) < 0) {
        vnode_put(parent);
        return -EACCES;
    }
    int ll = landlock_check_parent(resolved, parent,
                                   LANDLOCK_ACCESS_FS_MAKE_SYM);
    if (ll < 0) {
        vnode_put(parent);
        return ll;
    }
    if (!parent->ops || !parent->ops->symlink) {
        vnode_put(parent);
        return -ENOSYS;
    }
    int r = parent->ops->symlink(parent, name, target);
    if (r == 0) {
        inotify_vnode_event(parent, name, IN_CREATE);
        a20_fs_notify(parent, A20_EVENT_FS_CREATE, name, 0, 0);
        vfs_dcache_invalidate(parent, name);
        quota_account_inode_ids(mnt, cur ? (uint32_t)cur->cred.euid : 0,
                                cur ? (uint32_t)cur->cred.egid : 0);
    }
    vnode_put(parent);
    return r;
}

/* ---- per-process root and cwd references -----------------------------
 *
 * The strings in proc_fs_context_t are the flattened spellings; these four
 * helpers are the only places that move the object references they are
 * derived from, so the pair cannot drift apart.  Every transition takes the
 * new reference before releasing the old one, which matters for chdir(".")
 * and for re-pivoting onto the same directory. */

/* Move @t's root to the (mount, vnode) pair, @root_path being the global
 * path that spells it.  Called by chroot(2), pivot_root(2) and the
 * namespace-apply path. */
void vfs_task_root_set(task_t *t, mount_t *mnt, vnode_t *vn,
                       const char *root_path) {
    if (!t) return;
    if (vn) vnode_get(vn);
    vfs_mount_root_get(mnt);
    if (t->fs.root_vn) vnode_put(t->fs.root_vn);
    if (t->fs.root_mnt) vfs_mount_root_put(t->fs.root_mnt);
    t->fs.root_vn = vn;
    t->fs.root_mnt = mnt;
    if (root_path) {
        /* Match procfs's cross-task root-path snapshot. No vnode puts or
         * mount-table operations may run under this short string lock. */
        uint64_t flags = spin_lock_irqsave(&t->park_lock);
        strncpy(t->fs.root_path, root_path, MAX_PATH_LEN - 1);
        t->fs.root_path[MAX_PATH_LEN - 1] = '\0';
        spin_unlock_irqrestore(&t->park_lock, flags);
    }
    /* Linux resets the cwd to the new root on chroot; pivot_root sets it
     * explicitly afterwards.  Keeping cwd root-relative, "/" is correct for
     * both. */
    strncpy(t->fs.cwd, "/", MAX_PATH_LEN - 1);
    t->fs.cwd[MAX_PATH_LEN - 1] = '\0';
    if (t->fs.cwd_vn) vnode_put(t->fs.cwd_vn);
    t->fs.cwd_vn = vn;
    if (vn) vnode_get(vn);
    if (mnt) vfs_mount_cwd_get(mnt);
}

/* Move @t's cwd to @vn, @visible being its root-relative spelling. */
void vfs_task_cwd_set(task_t *t, vnode_t *vn, const char *visible) {
    if (!t) return;
    if (vn) vnode_get(vn);
    mount_t *new_mnt = vn ? vn->mnt : NULL;
    if (new_mnt) vfs_mount_cwd_get(new_mnt);
    mount_t *old_mnt = t->fs.cwd_vn ? t->fs.cwd_vn->mnt : NULL;
    if (t->fs.cwd_vn) vnode_put(t->fs.cwd_vn);
    if (old_mnt) vfs_mount_cwd_put(old_mnt);
    t->fs.cwd_vn = vn;
    if (visible) {
        strncpy(t->fs.cwd, visible, MAX_PATH_LEN - 1);
        t->fs.cwd[MAX_PATH_LEN - 1] = '\0';
    }
}

/* Copy @src's root/cwd references into @dst, taking @dst's own references.
 * Used by fork/clone, where the strings are copied field by field next to
 * this call. */
void vfs_task_fs_pins_copy(task_t *dst, const task_t *src) {
    if (!dst || !src)
        return;
    dst->fs.cwd_vn = NULL;
    dst->fs.root_vn = NULL;
    dst->fs.root_mnt = NULL;
    if (src->fs.cwd_vn) {
        dst->fs.cwd_vn = src->fs.cwd_vn;
        vnode_get(dst->fs.cwd_vn);
        if (dst->fs.cwd_vn->mnt)
            vfs_mount_cwd_get(dst->fs.cwd_vn->mnt);
    }
    dst->fs.root_vn = src->fs.root_vn;
    if (dst->fs.root_vn)
        vnode_get(dst->fs.root_vn);
    dst->fs.root_mnt = src->fs.root_mnt;
    if (dst->fs.root_mnt)
        vfs_mount_root_get(dst->fs.root_mnt);
}

/* Drop the per-task references.  fdtable_close_all() calls this on every
 * exit path; it must be safe to call twice (exec re-enters teardown). */
void vfs_task_fs_pins_release(task_t *t) {
    if (!t) return;
    if (t->fs.cwd_vn) {
        if (t->fs.cwd_vn->mnt)
            vfs_mount_cwd_put(t->fs.cwd_vn->mnt);
        vnode_put(t->fs.cwd_vn);
        t->fs.cwd_vn = NULL;
    }
    if (t->fs.root_vn) {
        vnode_put(t->fs.root_vn);
        t->fs.root_vn = NULL;
    }
    if (t->fs.root_mnt) {
        vfs_mount_root_put(t->fs.root_mnt);
        t->fs.root_mnt = NULL;
    }
}

/* The mount @t is rooted in, resolving the implicit "/" root on first use
 * without taking a reference (nothing can drop the namespace root while any
 * process exists). */
mount_t *vfs_task_root_mount(task_t *t) {
    if (!t) return NULL;
    if (t->fs.root_mnt) return t->fs.root_mnt;
    return vfs_find_mount("/");
}

int vfs_chdir(const char *path) {
    task_t *cur = proc_current();
    if (!cur) return -EINVAL;

    char canon[MAX_PATH_LEN];
    const char *cwd = cur->fs.cwd[0] ? cur->fs.cwd : "/";
    int pr = vfs_path_join(cwd, path, canon, sizeof(canon));
    if (pr < 0)
        return pr;
    pr = vfs_path_normalize_absolute(canon);
    if (pr < 0)
        return pr;

    const char *root = cur->fs.root_path[0] ? cur->fs.root_path : "/";
    if (strcmp(root, "/") != 0 && !path_is_beneath(root, canon))
        return -EACCES;

    vnode_t *vn = vfs_resolve(canon);
    if (!vn) return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    if (vn->type != VFS_FT_DIR) { vnode_put(vn); return -ENOTDIR; }
    if (vfs_vnode_permission(vn, X_OK) < 0) { vnode_put(vn); return -EACCES; }
    char visible[MAX_PATH_LEN];
    const char *cwd_visible =
        vfs_chroot_visible_path(cur, canon, visible, sizeof(visible));
    if (!cwd_visible) { vnode_put(vn); return -ENAMETOOLONG; }
    /* The reference @vn arrived with is adopted as the cwd pin rather than
     * dropped: it is what makes "somebody is standing in this filesystem"
     * answerable at umount time. */
    vfs_task_cwd_set(cur, vn, cwd_visible);
    vnode_put(vn);
    return 0;
}

int vfs_getcwd(char *buf, size_t size) {
    task_t *cur = proc_current();
    const char *cwd = (cur && cur->fs.cwd[0]) ? cur->fs.cwd : "/";
    size_t len = strlen(cwd) + 1;
    if (size < len) return -ERANGE;
    memcpy(buf, cwd, len);
    return 0;
}

/*
 * Linux file_can_poll() equivalent.  A file may join an epoll set only when
 * its f_op provides ->poll.  Regular, procfs, sysfs and cgroup files have no
 * real ->poll: poll() still reports them always ready (as Linux does), but
 * epoll_ctl() must reject them with EPERM, or an always-ready fd makes
 * epoll_wait() return immediately forever and the event loop spins at 100%.
 * devfs device nodes keep the historical fallback because some of them (fb,
 * kmsg, ...) reach readiness only through the vnode path.
 */
int vfs_file_is_pollable(vfile_t *vf)
{
    if (!vf || !vf->ops)
        return 0;
    if (vf->ops->poll)
        return 1;
    if (signalfd_poll_events(vf, 0) >= 0)
        return 1;
    if (vfs_is_pipe_vfile(vf))
        return 1;
    if (vfs_is_char_device_vfile(vf))
        return 1;
    if (vf->vnode && vf->vnode->mnt && vf->vnode->mnt->type == FS_TYPE_DEVFS)
        return 1;
    return 0;
}

int vfs_poll_file(vfile_t *vf, short events) {
    if (!vf) return POLLNVAL;
    if (tty_control_revoked(vf)) return POLLHUP | POLLERR | (events & (POLLIN | POLLOUT));
    int sr = signalfd_poll_events(vf, events);
    if (sr >= 0)
        return sr;

    if (vf->ops && vf->ops->poll)
        return vf->ops->poll(vf, events);

    short revents = 0;
    if (vfs_is_pipe_vfile(vf))
        return pipe_poll_events(vf, events);

    if (vfs_is_char_device_vfile(vf)) {
        extern int uart_has_input(void);
        if (events & POLLIN) {
            /* fd is a global VFS descriptor, not the process-local stdin fd.
             * TTY readiness must follow the UART receive queue regardless of
             * which global descriptor number was allocated for the stream. */
            if (!devfs_is_tty_vfile(vf) || uart_has_input())
                revents |= POLLIN;
        }
        if (events & POLLOUT)
            revents |= POLLOUT;
        return revents;
    }

    if (vf->vnode) {
        if (events & POLLIN)
            revents |= POLLIN;
        if (events & POLLOUT)
            revents |= POLLOUT;
        return revents;
    }

    return POLLNVAL;
}

int vfs_poll_events(int fd, short events) {
    vfile_t *vf = vfs_get_file_ref(fd);
    if (!vf) return POLLNVAL;
    int revents = vfs_poll_file(vf, events);
    vfs_put_file_ref(fd, vf);
    return revents;
}

int vfs_pipe(int pipefd[2]) {
    return pipe_create(pipefd);
}

/* ============================================================
 * dup / dup3 / fcntl
 * ============================================================ */

typedef struct vfs_fowner {
    int type;
    int pid;
} vfs_fowner_t;

static int vfs_fcntl_getlk(vfile_t *vf, long arg, int owner_kind, uintptr_t owner) {
    if (!arg) return -EFAULT;
    fs_flock_t lk;
    if (copy_from_user(&lk, (void *)arg, sizeof(lk)) < 0) return -EFAULT;
    int r = fs_locks_get(vf, &lk, owner_kind, owner);
    if (r < 0) return r;
    return copy_to_user((void *)arg, &lk, sizeof(lk)) < 0 ? -EFAULT : 0;
}

static int vfs_fcntl_setlk(vfile_t *vf, long arg, int owner_kind, uintptr_t owner, int wait) {
    if (!arg) return -EFAULT;
    fs_flock_t lk;
    if (copy_from_user(&lk, (void *)arg, sizeof(lk)) < 0) return -EFAULT;
    return fs_locks_set(vf, &lk, owner_kind, owner, wait);
}

void vfs_release_process_locks(int pid) {
    fs_locks_release_process(pid);
}

void vfs_release_process_file_locks(vfile_t *vf, int pid) {
    if (!vf) return;
    fs_locks_release_process_file(vf, pid);
}

static void vfs_release_open_file_locks(vfile_t *vf, int gfd __attribute__((unused))) {
    fs_locks_release_file(vf, (uintptr_t)vf);
}

int vfs_flock(int fd, int operation) {
    vfile_t *vf = vfs_get_file_ref(fd);
    if (!vf) return -EBADF;
    int r = fs_flocks_apply(vf, operation);
    vfs_put_file_ref(fd, vf);
    return r;
}

int vfs_fcntl(int fd, int cmd, long arg) {
    vfile_t *vf = vfs_get_file_ref(fd);
    if (!vf) return -EBADF;
    int r;
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
        r = fdtable_dup_current(fd, (int)arg,
                                cmd == F_DUPFD_CLOEXEC ? O_CLOEXEC : 0);
        vfs_put_file(vf);
        return r;
    }
    r = vfs_fcntl_vfile(vf, cmd, arg);
    vfs_put_file(vf);
    return r;
}

/* fcntl on an already-resolved vfile (native ABI file handles).  The caller
 * owns @vf's reference.  F_DUPFD/F_DUPFD_CLOEXEC need an fd to duplicate and
 * are only reachable through the fd-level vfs_fcntl(). */
/* May the caller make async I/O signals for @vf's owner go to (@type,@pid)?
 *
 * F_SETOWN was an arbitrary-pid write: a process could name any task, which
 * turns SIGIO/SIGURG delivery into a signal-injection primitive outside the
 * normal kill(2) permission rules.  Apply the same uid/capability test here,
 * using CAP_KILL in the initial namespace because the signal crosses task
 * boundaries rather than a namespace-owned resource. */
static int vfs_fcntl_owner_allowed(int type, int pid)
{
    task_t *self = proc_current();
    if (!self || pid <= 0)
        return -EINVAL;
    if (proc_has_cap(self, CAP_KILL))
        return 0;
    if (type == F_OWNER_PGRP)
        return pid == self->pgid ? 0 : -EPERM;
    task_t *target = proc_find_get_user(pid);
    if (!target)
        return -ESRCH;
    int same = target->pid == self->pid ||
               (uint64_t)(uint32_t)target->cred.uid == (uint32_t)self->cred.uid ||
               (uint32_t)target->cred.euid == (uint32_t)self->cred.euid ||
               (uint32_t)target->cred.suid == (uint32_t)self->cred.euid;
    proc_put(target);
    return same ? 0 : -EPERM;
}

static int vfs_fcntl_set_owner(vfile_t *vf, int type, int pid)
{
    int allowed = vfs_fcntl_owner_allowed(type, pid);
    if (allowed < 0)
        return allowed;
    int handled = net_socket_set_async_owner(vf, type, pid);
    if (handled != 0)
        return handled < 0 ? handled : 0;
    vf->owner_type = type;
    vf->owner_pid = pid;
    return 0;
}

static int vfs_fcntl_owner_set(vfile_t *vf, int cmd, long arg)
{
    if (cmd == F_SETOWN) {
        if (arg > INT_MAX || arg < -INT_MAX)
            return -EINVAL;
        return vfs_fcntl_set_owner(vf, arg < 0 ? F_OWNER_PGRP : F_OWNER_PID,
                                   arg < 0 ? -(int)arg : (int)arg);
    }
    if (cmd == F_SETOWN_EX) {
        vfs_fowner_t own;
        if (!arg || copy_from_user(&own, (void *)arg, sizeof(own)) < 0)
            return -EFAULT;
        if (own.type < F_OWNER_TID || own.type > F_OWNER_PGRP || own.pid < 0)
            return -EINVAL;
        return vfs_fcntl_set_owner(vf, own.type, own.pid);
    }
    if (arg < 0 || arg >= NSIG)
        return -EINVAL;
    __atomic_store_n(&vf->owner_signal, (int)arg, __ATOMIC_RELAXED);
    return 0;
}

static int vfs_fcntl_owner_cmd(vfile_t *vf, task_t *t, int cmd, long arg)
{
    switch (cmd) {
    case F_SETOWN:
    case F_SETOWN_EX:
    case F_SETSIG:
        return vfs_fcntl_owner_set(vf, cmd, arg);
    case F_GETOWN:
        return vf->owner_type == F_OWNER_PGRP ? -vf->owner_pid : vf->owner_pid;
    case F_GETOWN_EX: {
        vfs_fowner_t own = {
            .type = vf->owner_pid ? vf->owner_type : F_OWNER_PID,
            .pid = vf->owner_pid,
        };
        return (!arg || copy_to_user((void *)arg, &own, sizeof(own)) < 0) ? -EFAULT : 0;
    }
    case F_GETSIG:
        return __atomic_load_n(&vf->owner_signal, __ATOMIC_RELAXED);
    case F_GETOWNER_UIDS: {
        int ids[2] = { t ? t->cred.uid : 0, t ? t->cred.euid : 0 };
        return (!arg || copy_to_user((void *)arg, ids, sizeof(ids)) < 0) ? -EFAULT : 0;
    }
    default:
        return -EINVAL;
    }
}

static int vfs_fcntl_add_seals(vfile_t *vf, long arg)
{
    if (!vfs_should_write(vf->flags))
        return -EPERM;
    int sealable = vfile_is_memfd(vf) ||
        (vf->vnode && vf->vnode->mnt && vf->vnode->mnt->type == FS_TYPE_RAMFS);
    if (!sealable)
        return -EINVAL;
    int seal_mask = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW |
                    F_SEAL_WRITE | F_SEAL_FUTURE_WRITE;
    if (arg & ~seal_mask)
        return -EINVAL;
    vnode_t *vn = vf->vnode;
    if (!vn) {
        if (__atomic_load_n(&vf->seals, __ATOMIC_ACQUIRE) & F_SEAL_SEAL)
            return -EPERM;
        __atomic_fetch_or(&vf->seals, (int)arg & seal_mask, __ATOMIC_RELEASE);
        return 0;
    }
    mutex_lock(&vn->write_lock);
    uint64_t sf = spin_lock_irqsave(&vn->seal_lock);
    int cur = vn->seals | vf->seals;
    int rc = 0;
    if (cur & F_SEAL_SEAL) {
        rc = -EPERM;
    } else if ((arg & F_SEAL_WRITE) && !(cur & F_SEAL_WRITE) &&
               vn->shared_write_maps > 0) {
        rc = -EBUSY;
    } else {
        int next = cur | ((int)arg & seal_mask);
        __atomic_store_n(&vn->seals, next, __ATOMIC_RELEASE);
        __atomic_store_n(&vf->seals, next, __ATOMIC_RELEASE);
        if (vn->mnt && vn->mnt->type == FS_TYPE_RAMFS)
            ramfs_inode_set_seals(vn, next);
    }
    spin_unlock_irqrestore(&vn->seal_lock, sf);
    mutex_unlock(&vn->write_lock);
    return rc;
}

static int vfs_fcntl_pipe_seal_cmd(vfile_t *vf, int cmd, long arg)
{
    if (cmd == F_GETPIPE_SZ)
        return vfs_is_pipe_vfile(vf) ? pipe_get_size(vf) : -EINVAL;
    if (cmd == F_SETPIPE_SZ) {
        if (!vfs_is_pipe_vfile(vf) || arg <= 0)
            return -EINVAL;
        if (!proc_has_cap(proc_current(), CAP_SYS_RESOURCE) && (size_t)arg > 1048576)
            return -EPERM;
        return pipe_set_size(vf, (size_t)arg);
    }
    if (cmd == F_GET_SEALS) {
        int sealable = vfile_is_memfd(vf) ||
            (vf->vnode && vf->vnode->mnt && vf->vnode->mnt->type == FS_TYPE_RAMFS);
        return sealable ? vfile_get_seals(vf) : -EINVAL;
    }
    return vfs_fcntl_add_seals(vf, arg);
}

static int vfs_fcntl_misc_cmd(vfile_t *vf, int cmd, long arg)
{
    switch (cmd) {
    case F_GETPIPE_SZ:
    case F_SETPIPE_SZ:
    case F_GET_SEALS:
    case F_ADD_SEALS:
        return vfs_fcntl_pipe_seal_cmd(vf, cmd, arg);
    case F_GET_RW_HINT:
    case F_GET_FILE_RW_HINT:
        return (!arg || copy_to_user((void *)arg, &vf->rw_hint, sizeof(vf->rw_hint)) < 0)
                   ? -EFAULT : 0;
    case F_SET_RW_HINT:
    case F_SET_FILE_RW_HINT: {
        uint64_t hint;
        if (!arg || copy_from_user(&hint, (void *)arg, sizeof(hint)) < 0)
            return -EFAULT;
        vf->rw_hint = hint;
        return 0;
    }
    case F_SETLEASE: {
        int ltype = (int)arg, acc = vf->flags & 3;
        if (ltype != F_RDLCK && ltype != F_WRLCK)
            return -EINVAL;
        if ((ltype == F_RDLCK && acc == O_WRONLY) ||
            (ltype == F_WRLCK && acc == O_RDONLY))
            return -EAGAIN;
        vf->lease = ltype;
        return 0;
    }
    case F_GETLEASE: return vf->lease;
    case F_NOTIFY:
    case F_CANCELLK: return 0;
    default:         return -EINVAL;
    }
}

int vfs_fcntl_vfile(vfile_t *vf, int cmd, long arg) {
    if (!vf) return -EBADF;
    task_t *t = proc_current();
    int owner = t ? proc_task_tgid(t) : 0;

    switch (cmd) {
    case F_GETFL:
        return __atomic_load_n(&vf->flags, __ATOMIC_RELAXED);
    case F_SETFL: {
        int fixed = __atomic_load_n(&vf->flags, __ATOMIC_RELAXED) & (O_ACCMODE | O_SYNC);
        __atomic_store_n(&vf->flags,
            fixed | ((int)arg & ~(O_ACCMODE | O_SYNC | O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC)),
            __ATOMIC_RELAXED);
        return 0;
    }
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: return -EINVAL;
    case F_GETFD:
    case F_SETFD:         return 0;
    case F_GETLK:         return vfs_fcntl_getlk(vf, arg, FS_LOCK_OWNER_PID, owner);
    case F_SETLK:         return vfs_fcntl_setlk(vf, arg, FS_LOCK_OWNER_PID, owner, 0);
    case F_SETLKW:        return vfs_fcntl_setlk(vf, arg, FS_LOCK_OWNER_PID, owner, 1);
    case F_OFD_GETLK:     return vfs_fcntl_getlk(vf, arg, FS_LOCK_OWNER_OFD, (uintptr_t)vf);
    case F_OFD_SETLK:     return vfs_fcntl_setlk(vf, arg, FS_LOCK_OWNER_OFD, (uintptr_t)vf, 0);
    case F_OFD_SETLKW:    return vfs_fcntl_setlk(vf, arg, FS_LOCK_OWNER_OFD, (uintptr_t)vf, 1);
    case F_SETOWN:
    case F_GETOWN:
    case F_SETOWN_EX:
    case F_GETOWN_EX:
    case F_SETSIG:
    case F_GETSIG:
    case F_GETOWNER_UIDS: return vfs_fcntl_owner_cmd(vf, t, cmd, arg);
    default:              return vfs_fcntl_misc_cmd(vf, cmd, arg);
    }
}

/* Mount operations moved to fs/vfs/mount_ops.c */

/* ============================================================
 * VFS init — set up std streams, root ramfs mount
 * ============================================================ */

void vfs_init(void) {
    file_table_init();
    vfs_mount_table_init();
    if (page_cache_init() < 0)
        klog_event(KLOG_DEBUG, "VFS", "page cache init failed; continuing without it\n");
    quota_init();

    {
        mount_t *mnt = vfs_mount_alloc();
        strcpy(mnt->path, "/");
        mnt->type = FS_TYPE_RAMFS;
        strcpy(mnt->dev, "none");
        strcpy(mnt->fstype, "rootfs");
        strcpy(mnt->opts, "rw");
        mnt->root = ramfs_mount(mnt);
        vfs_mount_link_tree(mnt);
        klog_event(KLOG_DEBUG, "VFS", "Initialized (root=ramfs)\n");
    }

    vfs_mkdir("/dev", 0755);
    {
        mount_t *mnt = vfs_mount_alloc();
        strcpy(mnt->path, "/dev");
        mnt->type = FS_TYPE_DEVFS;
        strcpy(mnt->dev, "none");
        strcpy(mnt->fstype, "devtmpfs");
        strcpy(mnt->opts, "rw");
        mnt->root = devfs_mount();
        if (mnt->root) mnt->root->mnt = mnt;
        vfs_mount_link_tree(mnt);
    }

    {
        mount_t *shm_mnt = vfs_mount_alloc();
        strcpy(shm_mnt->path, "/dev/shm");
        shm_mnt->type = FS_TYPE_RAMFS;
        strcpy(shm_mnt->dev, "none");
        strcpy(shm_mnt->fstype, "tmpfs");
        strcpy(shm_mnt->opts, "rw,nosuid,nodev");
        shm_mnt->root = ramfs_mount_empty(shm_mnt);
        if (shm_mnt->root) {
            shm_mnt->root->mnt = shm_mnt;
            klog_event(KLOG_DEBUG, "VFS", "Mounted ramfs at /dev/shm\n");
        }
        vfs_mount_link_tree(shm_mnt);
    }

    /* std streams: no global table any more.  Boot-context fd operations
     * lazily wire stdio into the pinned boot table on first use (fs/fdtable.c
     * fdtable_boot()), and every task gets its own via fdtable_init_stdio(). */

    vfs_mkdir("/tmp", 0755);
    int overlay_err = ramfs_populate_overlay();
    if (overlay_err < 0)
        klog_event(KLOG_ERR, "VFS", "rootfs overlay population failed: %d\n", overlay_err);

    /* Mount procfs at /proc */
    {
        extern vnode_t *procfs_mount(void);
        vfs_mkdir("/proc", 0755);
        vnode_t *procfs_root = procfs_mount();
        if (procfs_root) {
            mount_t *mnt = vfs_mount_alloc();
            strcpy(mnt->path, "/proc");
            mnt->type = FS_TYPE_PROCFS;
            strcpy(mnt->dev, "proc");
            strcpy(mnt->fstype, "proc");
            strcpy(mnt->opts, "rw");
            mnt->root = procfs_root;
            procfs_root->mnt = mnt;
            vfs_mount_link_tree(mnt);
            klog_event(KLOG_DEBUG, "VFS", "Mounted procfs at /proc\n");
        }
    }

    /* Mount sysfs at /sys */
    {
        extern vnode_t *sysfs_mount(void);
        vfs_mkdir("/sys", 0755);
        vnode_t *sysfs_root = sysfs_mount();
        if (sysfs_root) {
            mount_t *mnt = vfs_mount_alloc();
            strcpy(mnt->path, "/sys");
            mnt->type = FS_TYPE_SYSFS;
            strcpy(mnt->dev, "sysfs");
            strcpy(mnt->fstype, "sysfs");
            strcpy(mnt->opts, "rw");
            mnt->root = sysfs_root;
            sysfs_root->mnt = mnt;
            vfs_mount_link_tree(mnt);
            klog_event(KLOG_DEBUG, "VFS", "Mounted sysfs at /sys\n");
        }
    }
}
