#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"

/* LINUX_ABI_NAMESPACE_BOUNDARY: namespace membership lives on the task;
 * clone/unshare/setns and procfs handles share the namespace object model. */

int64_t sys_execveat(int dirfd, const char *path, char **argv, char **envp, int flags)
{
    if (!path) return -EFAULT;
    if (flags & ~1) return -EINVAL;

    char kpath[MAX_PATH_LEN];
    long pr0 = user_path_strncpy(kpath, path, MAX_PATH_LEN);
    if (pr0 < 0) return pr0;

    if (dirfd != AT_FDCWD && kpath[0] != '/') {
        char full[MAX_PATH_LEN];
        int pr = syscall_path_at(dirfd, kpath, full, sizeof(full));
        if (pr < 0) return pr;
        return abi_core_proc_exec(full, argv, envp);
    }

    return abi_core_proc_exec(kpath, argv, envp);
}

int64_t sys_chroot(const char *path)
{
    if (!path) return -EFAULT;
    task_t *cur = proc_current();
    char kpath[MAX_PATH_LEN];
    long copied = user_strncpy(kpath, path, MAX_PATH_LEN);
    if (copied < 0) return -EFAULT;
    if (copied >= MAX_PATH_LEN - 1) return -ENAMETOOLONG;
    if (kpath[0] == '\0') return -ENOENT;
    char full[MAX_PATH_LEN];
    int pr = syscall_path_at(AT_FDCWD, kpath, full, sizeof(full));
    if (pr < 0) return pr;
    kstat_t st;
    int sr = vfs_fstatat(AT_FDCWD, full, &st, 0);
    if (sr < 0) return sr;
    if ((st.st_mode & S_IFMT) != S_IFDIR) return -ENOTDIR;
    /* Check search (execute) permission on the target directory */
    if (vfs_faccessat2(AT_FDCWD, full, X_OK, 0) < 0) return -EACCES;
    if (!proc_has_cap(cur, CAP_SYS_CHROOT)) return -EPERM;

    /* Take the root as objects, not as a string: the directory the process
     * will be confined to and the mount that backs it.  vfs_task_root_set()
     * owns both references and resets the cwd to the new root, which is
     * what Linux does. */
    vnode_t *vn = vfs_resolve(full);
    if (!vn) return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    char root[MAX_PATH_LEN];
    strncpy(root, full, sizeof(root) - 1);
    root[sizeof(root) - 1] = '\0';
    size_t len = strlen(root);
    while (len > 1 && root[len - 1] == '/')
        root[--len] = '\0';
    vfs_task_root_set(cur, vn->mnt, vn, root);
    vnode_put(vn);
    /* The native-ABI shadow follows the Linux root so setns-style namespace
     * handles describe the same tree. */
    strncpy(cur->ns_ctx.fs_root, root, MAX_PATH_LEN - 1);
    cur->ns_ctx.fs_root[MAX_PATH_LEN - 1] = '\0';
    return 0;
}

int64_t sys_mknod(const char *path, int mode, unsigned dev)
{
    return sys_mknodat(AT_FDCWD, path, mode, dev);
}

int64_t sys_mknodat(int dirfd, const char *path, int mode, unsigned dev)
{
    unsigned type = mode & S_IFMT;
    if (!type) mode |= S_IFREG;
    else if (type == S_IFDIR) return -EPERM;
    else if (type != S_IFREG && type != S_IFIFO && type != S_IFSOCK &&
             type != S_IFCHR && type != S_IFBLK) return -EINVAL;
    char kpath[MAX_PATH_LEN], full[MAX_PATH_LEN];
    long copied = user_path_strncpy(kpath, path, sizeof(kpath));
    if (copied < 0) return copied;
    if (!kpath[0]) return -ENOENT;
    int ret = syscall_path_at(dirfd, kpath, full, sizeof(full));
    return ret < 0 ? ret : vfs_mknod(full, mode, dev);
}
