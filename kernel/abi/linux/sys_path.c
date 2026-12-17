#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"
#include "fs/vfs/mount.h"
#include "fs/vfs/path.h"
#include "abi/linux/fcntl.h"
#include "abi/linux/stat.h"
#include "abi/linux/stat_abi.h"
#include "fs/devfs.h"
#include "proc/proc_internal.h"
#include "security/audit.h"

static uint32_t user_visible_mode(uint32_t mode) {
    return mode;
}

int64_t sys_mkdirat(int dirfd, const char *path, int mode) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full), false);
    if (pr < 0) return pr;
    return vfs_mkdir(full, mode);
}

int64_t sys_unlinkat(int dirfd, const char *path, int flags) {
    if (flags & ~(AT_REMOVEDIR)) return -EINVAL;
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full), false);
    if (pr < 0) return pr;
    return (flags & AT_REMOVEDIR) ? vfs_rmdir(full) : vfs_unlink(full);
}

int64_t sys_renameat(int olddir, const char *oldpath,
                     int newdir, const char *newpath) {
    /* renameat(2) is renameat2(2) with flags == 0.  Keep a separate entry so
     * the ABI is complete for glibc, which calls renameat directly. */
    return sys_renameat2(olddir, oldpath, newdir, newpath, 0);
}

int64_t sys_renameat2(int olddir, const char *oldpath,
                       int newdir, const char *newpath, int flags) {
    if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
        return -EINVAL;
    if ((flags & RENAME_NOREPLACE) && (flags & RENAME_EXCHANGE))
        return -EINVAL;
    char fold[MAX_PATH_LEN], fnew[MAX_PATH_LEN];
    int pr = syscall_user_path_at(olddir, oldpath, fold, sizeof(fold), false);
    if (pr < 0) return pr;
    pr = syscall_user_path_at(newdir, newpath, fnew, sizeof(fnew), false);
    if (pr < 0) return pr;
    return vfs_rename_flags(fold, fnew, (unsigned int)flags);
}

int64_t sys_chdir(const char *path) {
    if (!path) return -EFAULT;
    char kpath[MAX_PATH_LEN];
    long copied = user_strncpy(kpath, path, MAX_PATH_LEN);
    if (copied < 0) return -EFAULT;
    if (copied >= MAX_PATH_LEN - 1 && kpath[MAX_PATH_LEN - 1] == '\0')
        return -ENAMETOOLONG;
    if (kpath[0] == '\0') return -ENOENT;
    char full[MAX_PATH_LEN];
    int pr = syscall_path_at(AT_FDCWD, kpath, full, sizeof(full));
    if (pr < 0) return pr;
    return vfs_chdir(full);
}

int64_t sys_fchdir(int fd) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    vfile_t *vf = vfs_get_file_ref((int)gfd);
    if (!vf) return -EBADF;
    if (!vf->vnode) {
        vfs_put_file_ref((int)gfd, vf);
        return -EBADF;
    }
    int r = 0;
    char path[MAX_PATH_LEN];
    if (vf->vnode->type != VFS_FT_DIR) {
        r = -ENOTDIR;
    } else if (vf->path[0] == '\0') {
        r = -ENOENT;
    } else {
        strncpy(path, vf->path, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
    }
    vfs_put_file_ref((int)gfd, vf);
    return r < 0 ? r : vfs_chdir(path);
}

int64_t sys_getcwd(char *buf, size_t size) {
    if (!buf || size == 0) return -EFAULT;
    task_t *t = proc_current();
    if (!t) return -EFAULT;
    size_t len = strlen(t->fs.cwd) + 1;
    if (size < len) return -ERANGE;
    if (copy_to_user(buf, t->fs.cwd, len) < 0) return -EFAULT;
    return (int64_t)len;
}

int64_t sys_fstat(int fd, void *st) {
    kstat_t kst;
    int r = vfs_fstat(fd, &kst);
    if (r < 0) return r;
    if (!st) return -EFAULT;
    arch_copy_kstat_to_user(st, &kst);
    return 0;
}

int64_t sys_fstatat(int dirfd, const char *path, void *st, int flags) {
    if (!path || !st) return -EFAULT;
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full), true);
    if (pr < 0) return pr;
    kstat_t kst;
    int r = ((flags & AT_EMPTY_PATH) && full[0] == '\0')
                ? vfs_fstat(dirfd, &kst)
                : vfs_fstatat(AT_FDCWD, full, &kst, flags);
    if (r < 0) return r;
    arch_copy_kstat_to_user(st, &kst);
    return 0;
}

__attribute__((noinline)) int64_t sys_readlinkat(int dirfd, const char *path, char *buf, size_t sz) {
    if (!path) return -EFAULT;
    char kpath[MAX_PATH_LEN];
    long prp6 = user_path_strncpy(kpath, path, MAX_PATH_LEN);
    if (prp6 < 0) return prp6;
    char full[MAX_PATH_LEN];
    if (kpath[0] == '\0') {
        if (dirfd == AT_FDCWD) return -ENOENT;
        int gfd = fdtable_get_current(dirfd);
        if (gfd < 0) return gfd;
        vfile_t *vf = vfs_get_file_ref(gfd);
        if (!vf) return -EBADF;
        if (!vf->path[0]) {
            vfs_put_file_ref(gfd, vf);
            return -ENOENT;
        }
        strncpy(full, vf->path, sizeof(full) - 1);
        full[sizeof(full) - 1] = '\0';
        vfs_put_file_ref(gfd, vf);
    } else {
        int pr = syscall_path_at(dirfd, kpath, full, sizeof(full));
        if (pr < 0) return pr;
    }
    if (sz > LINUX_IO_CHUNK_SIZE) sz = LINUX_IO_CHUNK_SIZE;
    char *kbuf = proc_scratch_buffer(LINUX_IO_CHUNK_SIZE);
    if (!kbuf) return -ENOMEM;
    int64_t r = vfs_readlinkat(AT_FDCWD, full, kbuf, sz);
    if (r > 0) {
        if (copy_to_user(buf, kbuf, (size_t)r) < 0) return -EFAULT;
    }
    return r;
}

int64_t sys_faccessat(int dirfd, const char *path, int mode) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full), false);
    if (pr < 0) return pr;
    return vfs_faccessat(AT_FDCWD, full, mode);
}

int64_t sys_faccessat2(int dirfd, const char *path, int mode, int flags) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full),
                                  (flags & AT_EMPTY_PATH) != 0);
    if (pr < 0) return pr;
    return vfs_faccessat2(AT_FDCWD, full, mode, flags);
}

int64_t sys_chmod(const char *path, int mode) {
    return sys_fchmodat(AT_FDCWD, path, mode, 0);
}

int64_t sys_fchmod(int fd, int mode) {
    int64_t gfd = fdtable_get_current(fd);
    return gfd < 0 ? gfd : vfs_fchmod((int)gfd, mode);
}

int64_t sys_fchmodat(int dirfd, const char *path, int mode, int flags) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full),
                                  (flags & AT_EMPTY_PATH) != 0);
    if (pr < 0) return pr;
    if ((flags & AT_EMPTY_PATH) && full[0] == '\0') {
        int64_t gfd = fdtable_get_current(dirfd);
        if (gfd < 0) return gfd;
        return vfs_fchmod((int)gfd, mode);
    }
    return vfs_chmodat(AT_FDCWD, full, mode, flags);
}

int64_t sys_chown(const char *path, int uid, int gid) {
    return sys_fchownat(AT_FDCWD, path, uid, gid, 0);
}

int64_t sys_lchown(const char *path, int uid, int gid) {
    return sys_fchownat(AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW);
}

int64_t sys_fchown(int fd, int uid, int gid) {
    int64_t gfd = fdtable_get_current(fd);
    return gfd < 0 ? gfd : vfs_fchown((int)gfd, uid, gid);
}

int64_t sys_fchownat(int dirfd, const char *path, int uid, int gid, int flags) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full),
                                  (flags & AT_EMPTY_PATH) != 0);
    if (pr < 0) return pr;
    if ((flags & AT_EMPTY_PATH) && full[0] == '\0') {
        int64_t gfd = fdtable_get_current(dirfd);
        if (gfd < 0) return gfd;
        vfile_t *vf = vfs_get_file_ref((int)gfd);
        if (!vf)
            return -EBADF;
        int has_vnode = vf->vnode != NULL;
        vfs_put_file_ref((int)gfd, vf);
        return has_vnode ? vfs_fchown((int)gfd, uid, gid) : -ENOENT;
    }
    return vfs_chownat(AT_FDCWD, full, uid, gid, flags);
}

int64_t sys_statx(int dirfd, const char *path, int flags, unsigned mask, void *buf) {
    if (!path || !buf) return -EFAULT;
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_SYNC_TYPE))
        return -EINVAL;
    if (mask == 0) mask = STATX_BASIC_STATS;
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full), true);
    if (pr < 0) return pr;
    kstat_t kst;
    vfs_stat_attrs_t attrs;
    int r;

    /* LoongArch libc converts fstat(fd) → statx(fd,"",AT_EMPTY_PATH,…). */
    if ((flags & AT_EMPTY_PATH) && full[0] == '\0') {
        int64_t gfd = fdtable_get_current(dirfd);
        if (gfd < 0) return gfd;
        r = vfs_fd_stat_attrs((int)gfd, &kst, &attrs);
    } else {
        r = vfs_path_stat_attrs(full, &kst, flags, &attrs);
    }
    if (r < 0) return r;

    /* struct statx layout (256 bytes total):
     *   0:  stx_mask          u32
     *   4:  stx_blksize       u32
     *   8:  stx_attributes    u64
     *  16:  stx_nlink         u32
     *  20:  stx_uid           u32
     *  24:  stx_gid           u32
     *  28:  stx_mode          u16 + pad u16
     *  32:  stx_ino           u64
     *  40:  stx_size          u64
     *  48:  stx_blocks        u64
     *  56:  stx_attributes_mask u64
     *  64:  stx_atime {sec:i64, nsec:u32, pad:i32}  = 16 bytes
     *  80:  stx_btime {sec:i64, nsec:u32, pad:i32}  = 16 bytes
     *  96:  stx_ctime {sec:i64, nsec:u32, pad:i32}  = 16 bytes
     * 112:  stx_mtime {sec:i64, nsec:u32, pad:i32}  = 16 bytes
     * 128:  stx_rdev_major    u32
     * 132:  stx_rdev_minor    u32
     * 136:  stx_dev_major     u32
     * 140:  stx_dev_minor     u32
     * 144:  spare[14]         u64 × 14
     */
    uint64_t stx_buf64[256 / 8];
    memset(stx_buf64, 0, sizeof(stx_buf64));
    uint8_t *stx = (uint8_t *)stx_buf64;
    uint32_t *u32 = (uint32_t *)stx;
    uint64_t *u64 = (uint64_t *)stx;
    uint16_t *u16 = (uint16_t *)stx;

    uint32_t provided = (mask & STATX_ALL) | STATX_BASIC_STATS;
    u32[0]  = provided;
    u32[1]  = (uint32_t)kst.st_blksize;
    u64[1]  = attrs.value;
    u64[7]  = attrs.mask;
    u32[4]  = kst.st_nlink;
    u32[5]  = kst.st_uid;
    u32[6]  = kst.st_gid;
    u16[14] = (uint16_t)user_visible_mode(kst.st_mode);
    u16[15] = 0;
    u64[4]  = kst.st_ino;
    u64[5]  = kst.st_size;
    u64[6]  = kst.st_blocks;

    if (mask & STATX_ATIME) {
        *(int64_t *)(stx + 64)  = (int64_t)kst.st_atime;
        *(uint32_t *)(stx + 72) = (uint32_t)kst.st_atime_nsec;
    }
    if (mask & STATX_CTIME) {
        *(int64_t *)(stx + 96)  = (int64_t)kst.st_ctime;
        *(uint32_t *)(stx + 104) = (uint32_t)kst.st_ctime_nsec;
    }
    if (mask & STATX_BTIME) {
        *(int64_t *)(stx + 80)  = (int64_t)kst.st_ctime;
        *(uint32_t *)(stx + 88) = (uint32_t)kst.st_ctime_nsec;
    }
    if (mask & STATX_MTIME) {
        *(int64_t *)(stx + 112)  = (int64_t)kst.st_mtime;
        *(uint32_t *)(stx + 120) = (uint32_t)kst.st_mtime_nsec;
    }

    u32[32] = (uint32_t)((kst.st_rdev >> 8) & 0xfff) |
              (uint32_t)((kst.st_rdev >> 32) & 0xfffff000);
    u32[33] = (uint32_t)(kst.st_rdev & 0xff) | (uint32_t)((kst.st_rdev >> 12) & 0xffffff00);
    u32[34] = (uint32_t)((kst.st_dev >> 8) & 0xfff) |
              (uint32_t)((kst.st_dev >> 32) & 0xfffff000);
    u32[35] = (uint32_t)(kst.st_dev & 0xff) | (uint32_t)((kst.st_dev >> 12) & 0xffffff00);

    if (copy_to_user(buf, stx, 256) < 0) return -EFAULT;
    return 0;
}

int64_t sys_getdents64(int fd, void *dirp, size_t count) {
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    if (count > LINUX_IO_CHUNK_SIZE) count = LINUX_IO_CHUNK_SIZE;
    char *kbuf = proc_scratch_buffer(LINUX_IO_CHUNK_SIZE);
    if (!kbuf) return -ENOMEM;
    int64_t n = vfs_getdents64(gfd, kbuf, count);
    if (n > 0) {
        if (copy_to_user(dirp, kbuf, (size_t)n) < 0) return -EFAULT;
    }
    return n;
}

int64_t sys_linkat(int olddirfd, const char *oldpath,
                    int newdirfd, const char *newpath, int flags) {
    if (flags & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    char fold[MAX_PATH_LEN], fnew[MAX_PATH_LEN];
    int pr = syscall_user_path_at(olddirfd, oldpath, fold, sizeof(fold), true);
    if (pr < 0) return pr;
    pr = syscall_user_path_at(newdirfd, newpath, fnew, sizeof(fnew), true);
    if (pr < 0) return pr;
    return vfs_link(fold, fnew);
}

int64_t sys_symlinkat(const char *target, int newdirfd, const char *linkpath) {
    if (!target || !linkpath) return -EFAULT;
    char ktarget[MAX_PATH_LEN], flink[MAX_PATH_LEN];
    long prp11 = user_path_strncpy(ktarget, target, MAX_PATH_LEN);
    if (prp11 < 0) return prp11;
    int pr = syscall_user_path_at(newdirfd, linkpath, flink, sizeof(flink), false);
    if (pr < 0) return pr;
    return vfs_symlink(ktarget, flink);
}

int64_t sys_statfs(const char *path, void *buf) {
    if (!path || !buf) return -EFAULT;
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(AT_FDCWD, path, full, sizeof(full), false);
    if (pr < 0) return pr;
    vnode_t *vn = vfs_resolve(full);
    if (!vn) return vfs_lookup_errno() ? vfs_lookup_errno() : -ENOENT;
    kstatfs_t st;
    int r = vfs_statfs(vn, &st);
    vnode_put(vn);
    if (r < 0) return r;
    return arch_copy_statfs64_to_user(buf, &st) < 0 ? -EFAULT : 0;
}

int64_t sys_fstatfs(int fd, void *buf) {
    if (!buf) return -EFAULT;
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) return gfd;
    vfile_t *vf = vfs_get_file_ref((int)gfd);
    if (!vf) return -EBADF;
    if (!vf->vnode) {
        vfs_put_file_ref((int)gfd, vf);
        return -EINVAL;
    }
    kstatfs_t st;
    int r = vfs_statfs(vf->vnode, &st);
    vfs_put_file_ref((int)gfd, vf);
    if (r < 0) return r;
    return arch_copy_statfs64_to_user(buf, &st) < 0 ? -EFAULT : 0;
}

static int64_t audit_mount_result(int64_t r, const char *target,
                                  const char *fstype)
{
    sec_audit_log(SEC_AUDIT_MOUNT, r < 0 ? (int32_t)r : 0,
                  sec_audit_hash(target), sec_audit_hash(fstype));
    return r;
}

static int64_t audit_umount_result(int64_t r, const char *target,
                                   uint64_t flags)
{
    sec_audit_log(SEC_AUDIT_UMOUNT, r < 0 ? (int32_t)r : 0,
                  sec_audit_hash(target), flags);
    return r;
}

static int sys_mount_target_path(const char *utarget, char out[MAX_PATH_LEN])
{
    int pr = syscall_user_path_at(AT_FDCWD, utarget, out, MAX_PATH_LEN, true);
    if (pr < 0)
        return pr;
    task_t *t = proc_current();
    const char *root = t && t->fs.root_path[0] ? t->fs.root_path : "/";
    vfs_path_normalize_absolute_with_root(out, root);
    return 0;
}

int64_t sys_mount(const char *src, const char *target,
                   const char *fstype, int flags, const char *data) {
    task_t *mt = proc_current();
    if (!mt || !proc_has_cap(mt, CAP_SYS_ADMIN)) {
        sec_audit_log(SEC_AUDIT_MOUNT, -EPERM, 0, 0);
        return -EPERM;
    }
    if (!target || !fstype) {
        sec_audit_log(SEC_AUDIT_MOUNT, -EFAULT, 0, 0);
        return -EFAULT;
    }
    flags &= VFS_MOUNT_ATTR_MASK;
    char ksrc[MAX_PATH_LEN] = {0}, ktarget[MAX_PATH_LEN] = {0}, kfstype[32] = {0};
    char kdata[256] = {0};
    if (src) {
        long prp13 = user_path_strncpy(ksrc, src, MAX_PATH_LEN);
        if (prp13 < 0) return audit_mount_result(prp13, ktarget, kfstype);
    }
    int tpr = sys_mount_target_path(target, ktarget);
    if (tpr < 0) return audit_mount_result(tpr, ktarget, kfstype);
    if (user_strncpy(kfstype, fstype, 32) < 0)
        return audit_mount_result(-EFAULT, ktarget, kfstype);
    if (data && user_strncpy(kdata, data, sizeof(kdata)) < 0)
        return audit_mount_result(-EFAULT, ktarget, kfstype);
    return audit_mount_result(
        vfs_mount(ksrc, ktarget, kfstype, flags, kdata), ktarget, kfstype);
}

int64_t sys_umount2(const char *target, int flags) {
    task_t *ut = proc_current();
    if (!ut || !proc_has_cap(ut, CAP_SYS_ADMIN)) {
        sec_audit_log(SEC_AUDIT_UMOUNT, -EPERM, 0, 0);
        return -EPERM;
    }
    if (flags & ~(VFS_UMOUNT_FORCE | VFS_UMOUNT_DETACH | VFS_UMOUNT_EXPIRE)) {
        sec_audit_log(SEC_AUDIT_UMOUNT, -EINVAL, 0, (uint64_t)(uint32_t)flags);
        return -EINVAL;
    }
    if (!target) {
        sec_audit_log(SEC_AUDIT_UMOUNT, -EFAULT, 0, (uint64_t)(uint32_t)flags);
        return -EFAULT;
    }
    char ktarget[MAX_PATH_LEN] = {0};
    int tpr = sys_mount_target_path(target, ktarget);
    if (tpr < 0) return audit_umount_result(tpr, ktarget, flags);
    return audit_umount_result(vfs_umount_flags(ktarget, flags),
                                ktarget, flags);
}

int64_t sys_utimensat(int dirfd, const char *path, void *times, int flags) {
    uint64_t ktimes[4];
    uint64_t *ptimes = NULL;
    if (times) {
        if (copy_from_user(ktimes, times, sizeof(ktimes)) < 0) return -EFAULT;
        ptimes = ktimes;
    }
    if (!path) {
        if (flags) return -EINVAL;
        int64_t gfd = fdtable_get_current(dirfd);
        return gfd < 0 ? gfd : vfs_futimens((int)gfd, ptimes);
    }
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(dirfd, path, full, sizeof(full), true);
    if (pr < 0) return pr;
    return vfs_utimensat(AT_FDCWD, full, ptimes, flags);
}

/* utime(2): legacy struct utimbuf { time_t actime; time_t modtime; }. */
int64_t sys_utime(const char *path, const void *times) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(AT_FDCWD, path, full, sizeof(full), true);
    if (pr < 0) return pr;

    uint64_t ktimes[4];
    uint64_t *ptimes = NULL;
    if (times) {
        long tb[2];
        if (copy_from_user(tb, times, sizeof(tb)) < 0) return -EFAULT;
        ktimes[0] = (uint64_t)tb[0];       /* atime sec */
        ktimes[1] = 0;                     /* atime nsec */
        ktimes[2] = (uint64_t)tb[1];       /* mtime sec */
        ktimes[3] = 0;                     /* mtime nsec */
        ptimes = ktimes;
    }
    return vfs_utimensat(AT_FDCWD, full, ptimes, 0);
}

/* utimes(2): legacy struct timeval times[2]. */
int64_t sys_utimes(const char *path, const void *times) {
    char full[MAX_PATH_LEN];
    int pr = syscall_user_path_at(AT_FDCWD, path, full, sizeof(full), true);
    if (pr < 0) return pr;

    uint64_t ktimes[4];
    uint64_t *ptimes = NULL;
    if (times) {
        long tv[4];
        if (copy_from_user(tv, times, sizeof(tv)) < 0) return -EFAULT;
        ktimes[0] = (uint64_t)tv[0];              /* atime sec */
        ktimes[1] = (uint64_t)tv[1] * 1000;       /* atime usec -> nsec */
        ktimes[2] = (uint64_t)tv[2];              /* mtime sec */
        ktimes[3] = (uint64_t)tv[3] * 1000;       /* mtime usec -> nsec */
        ptimes = ktimes;
    }
    return vfs_utimensat(AT_FDCWD, full, ptimes, 0);
}
