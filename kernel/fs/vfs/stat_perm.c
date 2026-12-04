#include "fs/vfs/stat_perm.h"
#include "security/dac.h"
#include "core/lock.h"
#include "core/perf.h"
#include "core/string.h"
#include "core/timekeeping.h"

#define VFS_TIME_META_MAX 8192
#define VFS_TIME_META_HASH_SIZE 2048

typedef struct {
    int used;
    int hash_next;
    int free_next;
    void *mnt;
    uint64_t ino;
    uint64_t atime;
    uint64_t atime_nsec;
    uint64_t mtime;
    uint64_t mtime_nsec;
    uint64_t ctime;
    uint64_t ctime_nsec;
} vfs_time_meta_t;

static vfs_time_meta_t g_time_meta[VFS_TIME_META_MAX];
static int g_time_meta_hash[VFS_TIME_META_HASH_SIZE];
static int g_time_meta_free;
static int g_time_meta_initialized;
static spinlock_t g_time_meta_lock = SPINLOCK_INIT;

static unsigned vfs_time_meta_hash(void *mnt, uint64_t ino)
{
    uintptr_t key = (uintptr_t)mnt >> 4;
    key ^= (uintptr_t)ino ^ (uintptr_t)(ino >> 32);
    return (unsigned)key & (VFS_TIME_META_HASH_SIZE - 1);
}

static void vfs_time_meta_init_locked(void)
{
    if (g_time_meta_initialized)
        return;
    for (int i = 0; i < VFS_TIME_META_HASH_SIZE; i++)
        g_time_meta_hash[i] = -1;
    for (int i = 0; i < VFS_TIME_META_MAX; i++) {
        g_time_meta[i].free_next = i + 1;
        g_time_meta[i].hash_next = -1;
    }
    g_time_meta[VFS_TIME_META_MAX - 1].free_next = -1;
    g_time_meta_free = 0;
    g_time_meta_initialized = 1;
}

static int vfs_time_meta_counted(const mount_t *mnt)
{
    return !mnt || mnt->type != FS_TYPE_PROCFS;
}

static int vfs_time_meta_find_locked(void *mnt, uint64_t ino, int counted)
{
    unsigned bucket = vfs_time_meta_hash(mnt, ino);
    uint64_t probes = 0;
    if (counted)
        a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
    for (int i = g_time_meta_hash[bucket]; i >= 0;
         i = g_time_meta[i].hash_next) {
        probes++;
        if (g_time_meta[i].mnt == mnt && g_time_meta[i].ino == ino) {
            if (counted)
                a20_perf_add(A20_PERF_VFS_TIME_META_PROBES, probes);
            return i;
        }
    }
    if (counted)
        a20_perf_add(A20_PERF_VFS_TIME_META_PROBES, probes);
    return -1;
}

static int vfs_time_meta_get_locked(vnode_t *vn)
{
    int slot = vfs_time_meta_find_locked(vn->mnt, vn->ino,
                                         vfs_time_meta_counted(vn->mnt));
    if (slot >= 0)
        return slot;
    if (g_time_meta_free < 0)
        return -1;

    slot = g_time_meta_free;
    g_time_meta_free = g_time_meta[slot].free_next;
    memset(&g_time_meta[slot], 0, sizeof(g_time_meta[slot]));
    g_time_meta[slot].used = 1;
    g_time_meta[slot].mnt = vn->mnt;
    g_time_meta[slot].ino = vn->ino;
    unsigned bucket = vfs_time_meta_hash(vn->mnt, vn->ino);
    g_time_meta[slot].hash_next = g_time_meta_hash[bucket];
    g_time_meta[slot].free_next = -1;
    g_time_meta_hash[bucket] = slot;
    return slot;
}

static void vfs_time_meta_free_locked(int slot, int *link)
{
    *link = g_time_meta[slot].hash_next;
    memset(&g_time_meta[slot], 0, sizeof(g_time_meta[slot]));
    g_time_meta[slot].hash_next = -1;
    g_time_meta[slot].free_next = g_time_meta_free;
    g_time_meta_free = slot;
}

void fill_char_kstat(kstat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR | 0666;
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_nlink = 1;
    st->st_blksize = 4096;
}

void fill_pipe_kstat(kstat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFIFO | 0600;
    task_t *cur = proc_current();
    st->st_uid = cur ? (uint32_t)cur->cred.uid : 0;
    st->st_gid = cur ? (uint32_t)cur->cred.gid : 0;
    st->st_nlink = 1;
    st->st_blksize = 4096;
}

int vfs_task_in_group(task_t *t, uint32_t gid)
{
    if (!t)
        return gid == 0;
    sec_cred_t *sc = task_cred_snapshot(t);
    if (!sc)
        return 0;
    if ((uint32_t)sc->v.fsgid == gid ||
        (uint32_t)sc->v.egid == gid ||
        (uint32_t)sc->v.gid == gid)
        return 1;
    for (int i = 0; i < sc->v.ngroups && i < MAX_GROUPS; i++) {
        if ((uint32_t)sc->v.groups[i] == gid)
            return 1;
    }
    return 0;
}

/* Borrow the caller-selected uid/gid view but always the task's current
 * supplementary group set.  The mode algebra itself is kernel/security/dac.c;
 * this file must not grow another (mode >> shift) copy. */
static void vfs_dac_cred(const task_t *cur, uint32_t uid, uint32_t gid,
                         int bypass, sec_dac_cred_t *cred)
{
    cred->uid = uid;
    cred->gid = gid;
    sec_cred_t *sc = cur ? task_cred_snapshot(cur) : 0;
    cred->groups = sc ? (const int *)sc->v.groups : 0;
    cred->ngroups = sc && sc->v.ngroups > 0 ? (uint32_t)sc->v.ngroups : 0;
    cred->bypass = bypass ? 1 : 0;
}

static uint32_t vfs_dac_need(int mask)
{
    uint32_t need = 0;
    if (mask & R_OK)
        need |= SEC_DAC_READ;
    if (mask & W_OK)
        need |= SEC_DAC_WRITE;
    if (mask & X_OK)
        need |= SEC_DAC_EXEC;
    return need;
}

static int vfs_task_mode_has_perm(const task_t *cur, uint32_t st_mode,
                                  uint32_t file_uid, uint32_t file_gid,
                                  uint32_t uid, uint32_t gid, int mask)
{
    if (mask == F_OK)
        return 0;

    int bypass = proc_has_cap(cur, CAP_DAC_OVERRIDE) ||
                 (!(mask & W_OK) && proc_has_cap(cur, CAP_DAC_READ_SEARCH));
    /* CAP_DAC_OVERRIDE may bypass the permission bits, but never the rule
     * that a regular file needs at least one execute bit to be executed. */
    if (bypass && (mask & X_OK) && ((st_mode & S_IFMT) == S_IFREG) &&
        !(st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
        return -EACCES;

    sec_dac_cred_t cred;
    vfs_dac_cred(cur, uid, gid, bypass, &cred);
    return sec_dac_may(&cred, file_uid, file_uid, file_gid, file_gid,
                       st_mode, vfs_dac_need(mask), 0) ? 0 : -EACCES;
}

int vfs_mode_has_perm_ids(uint32_t st_mode, uint32_t file_uid,
                          uint32_t file_gid, uint32_t uid,
                          uint32_t gid, int mask)
{
    return vfs_task_mode_has_perm(proc_current(), st_mode, file_uid, file_gid,
                                  uid, gid, mask);
}

/* vfs_mode_has_perm_ids_nocap: like vfs_mode_has_perm_ids but
 * does NOT check capabilities. Used by access() / faccessat()
 * without AT_EACCESS flag, where real uid/gid are used without
 * any capability bypass. */
int vfs_mode_has_perm_ids_nocap(uint32_t st_mode, uint32_t file_uid,
                                uint32_t file_gid, uint32_t uid,
                                uint32_t gid, int mask)
{
    if (mask == F_OK)
        return 0;

    /* access(2) without AT_EACCESS uses the real uid/gid already supplied in
     * @uid/@gid and gets no effective capabilities; the supplementary group
     * set still applies.  Real uid 0 keeps the traditional root read/write
     * rule, but execute still requires a real x bit. */
    sec_dac_cred_t cred;
    vfs_dac_cred(proc_current(), uid, gid, uid == 0, &cred);

    if (uid == 0 && (mask & X_OK) &&
        !(st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
        return -EACCES;

    return sec_dac_may(&cred, file_uid, file_uid, file_gid, file_gid,
                       st_mode, vfs_dac_need(mask), 0) ? 0 : -EACCES;
}

static int vfs_mode_has_perm(uint32_t st_mode, uint32_t uid,
                             uint32_t gid, int mask)
{
    task_t *cur = proc_current();
    return vfs_task_mode_has_perm(cur, st_mode, uid, gid,
                                  cur ? (uint32_t)cur->cred.fsuid : 0,
                                  cur ? (uint32_t)cur->cred.fsgid : 0,
                                  mask);
}

int vfs_vnode_stat(vnode_t *vn, kstat_t *st)
{
    if (!vn || !st)
        return -EINVAL;
    int r = 0;
    if (vn->ops && vn->ops->stat) {
        r = vn->ops->stat(vn, st);
        if (r < 0)
            return r;
    } else {
        memset(st, 0, sizeof(*st));
        st->st_ino = vn->ino;
        st->st_mode = vn->mode;
        st->st_uid = vn->uid;
        st->st_gid = vn->gid;
        st->st_size = vn->size;
        st->st_nlink = 1;
    }
    if (!st->st_dev && vn->mnt) {
        /* The mount ID is copied with namespace aliases. Use it as a
         * synthetic Linux device minor for filesystems without a device ID. */
        uint64_t minor = vn->mnt->mnt_id;
        st->st_dev = (minor & 0xff) | ((minor & ~0xffULL) << 12);
    }
    if (vn->ops && vn->ops->set_times)
        return 0;
    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    int slot = vfs_time_meta_find_locked(vn->mnt, vn->ino,
                                         vfs_time_meta_counted(vn->mnt));
    if (slot >= 0) {
        vfs_time_meta_t tm = g_time_meta[slot];
        st->st_atime = tm.atime;
        st->st_atime_nsec = tm.atime_nsec;
        st->st_mtime = tm.mtime;
        st->st_mtime_nsec = tm.mtime_nsec;
        st->st_ctime = tm.ctime;
        st->st_ctime_nsec = tm.ctime_nsec;
    }
    spin_unlock_irqrestore(&g_time_meta_lock, flags);
    if (st->st_atime == 0 && st->st_mtime == 0 && st->st_ctime == 0) {
        uint64_t now[2];
        timekeeping_get_realtime(now);
        st->st_atime = now[0];
        st->st_atime_nsec = now[1];
        st->st_mtime = now[0];
        st->st_mtime_nsec = now[1];
        st->st_ctime = now[0];
        st->st_ctime_nsec = now[1];
    }
    return 0;
}

int vfs_vnode_permission(vnode_t *vn, int mask)
{
    if (!vn)
        return -EINVAL;
    /* I/O on an endpoint does not modify its backing inode. */
    unsigned type = vn->mode & S_IFMT;
    if ((mask & W_OK) && type != S_IFIFO && type != S_IFSOCK && type != S_IFCHR &&
        type != S_IFBLK && (vn->fs_readonly || (vn->mnt && (vn->mnt->flags & VFS_MOUNT_RDONLY))))
        return -EROFS;

    /* Vnode factories load these permission attributes from the backing
     * inode, and chmod/chown update both copies.  Permission checks do not
     * need file size, link count, or timestamps, so avoid the much heavier
     * filesystem stat path.  Keep a conservative fallback for synthetic
     * vnodes which do not publish a mode. */
    if (vn->mode) {
        a20_perf_count(A20_PERF_VFS_PERMISSION_FASTPATHS);
        return vfs_mode_has_perm(vn->mode, vn->uid, vn->gid, mask);
    }

    kstat_t st;
    int r = vfs_vnode_stat(vn, &st);
    if (r < 0)
        return r;
    return vfs_mode_has_perm(st.st_mode, st.st_uid, st.st_gid, mask);
}

int vfs_current_owns(vnode_t *vn)
{
    task_t *cur = proc_current();
    if (proc_has_cap(cur, CAP_FOWNER))
        return 1;
    if (vn && vn->mode)
        return cur && (uint32_t)cur->cred.fsuid == vn->uid;
    kstat_t st;
    if (vfs_vnode_stat(vn, &st) < 0)
        return 0;
    return cur && (uint32_t)cur->cred.fsuid == st.st_uid;
}

int vfs_sticky_may_remove(vnode_t *dir, vnode_t *victim)
{
    task_t *cur = proc_current();
    if (!dir || !victim || proc_has_cap(cur, CAP_FOWNER))
        return 0;

    uint32_t fsuid = cur ? (uint32_t)cur->cred.fsuid : 0;
    if (dir->mode && victim->mode) {
        if (!(dir->mode & S_ISVTX))
            return 0;
        if (fsuid == dir->uid || fsuid == victim->uid)
            return 0;
        return -EPERM;
    }

    kstat_t dst;
    kstat_t vst;
    if (vfs_vnode_stat(dir, &dst) < 0 || !(dst.st_mode & S_ISVTX))
        return 0;
    if (vfs_vnode_stat(victim, &vst) < 0)
        return 0;
    if (fsuid == dst.st_uid || fsuid == vst.st_uid)
        return 0;
    return -EPERM;
}

void vfs_drop_time_meta_identity(mount_t *mnt, uint64_t ino)
{
    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    unsigned bucket = vfs_time_meta_hash(mnt, ino);
    int *link = &g_time_meta_hash[bucket];
    uint64_t probes = 0;
    int counted = vfs_time_meta_counted(mnt);
    if (counted)
        a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
    while (*link >= 0) {
        probes++;
        int slot = *link;
        if (g_time_meta[slot].mnt == mnt &&
            g_time_meta[slot].ino == ino) {
            vfs_time_meta_free_locked(slot, link);
            break;
        }
        link = &g_time_meta[slot].hash_next;
    }
    if (counted)
        a20_perf_add(A20_PERF_VFS_TIME_META_PROBES, probes);
    spin_unlock_irqrestore(&g_time_meta_lock, flags);
}

void vfs_drop_time_meta(vnode_t *vn)
{
    if (vn)
        vfs_drop_time_meta_identity(vn->mnt, vn->ino);
}

void vfs_drop_time_meta_mount(mount_t *mnt)
{
    if (!mnt)
        return;
    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    uint64_t probes = 0;
    int counted = vfs_time_meta_counted(mnt);
    if (counted)
        a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
    for (int bucket = 0; bucket < VFS_TIME_META_HASH_SIZE; bucket++) {
        int *link = &g_time_meta_hash[bucket];
        while (*link >= 0) {
            probes++;
            int slot = *link;
            if (g_time_meta[slot].mnt == mnt)
                vfs_time_meta_free_locked(slot, link);
            else
                link = &g_time_meta[slot].hash_next;
        }
    }
    if (counted)
        a20_perf_add(A20_PERF_VFS_TIME_META_PROBES, probes);
    spin_unlock_irqrestore(&g_time_meta_lock, flags);
}

int vfs_touch_mtime(vnode_t *vn)
{
    if (!vn)
        return 0;
    uint64_t now[2];
    timekeeping_get_realtime(now);
    if (vn->ops && vn->ops->set_times) {
        return vn->ops->set_times(vn, NULL, now, now);
    }
    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    int slot = vfs_time_meta_get_locked(vn);
    if (slot < 0) {
        spin_unlock_irqrestore(&g_time_meta_lock, flags);
        return 0;
    }
    vfs_time_meta_t *tm = &g_time_meta[slot];
    if (tm->atime == 0 && tm->atime_nsec == 0) {
        tm->atime = now[0];
        tm->atime_nsec = now[1];
    }
    tm->mtime = now[0];
    tm->mtime_nsec = now[1];
    tm->ctime = now[0];
    tm->ctime_nsec = now[1];
    spin_unlock_irqrestore(&g_time_meta_lock, flags);
    return 0;
}

int vfs_set_times(vnode_t *vn, const uint64_t times[4])
{
    if (!vn)
        return -EINVAL;

    uint64_t now[2];
    timekeeping_get_realtime(now);
    if (vn->ops && vn->ops->set_times) {
        const uint64_t *atime = now, *mtime = now;
        if (times) {
            if (times[1] == LINUX_UTIME_OMIT) atime = NULL;
            else if (times[1] != LINUX_UTIME_NOW) atime = times;
            if (times[3] == LINUX_UTIME_OMIT) mtime = NULL;
            else if (times[3] != LINUX_UTIME_NOW) mtime = times + 2;
        }
        if ((atime && atime[1] >= 1000000000ULL) ||
            (mtime && mtime[1] >= 1000000000ULL))
            return -EINVAL;
        return vn->ops->set_times(vn, atime, mtime, now);
    }
    uint64_t atime = now[0], atime_nsec = now[1];
    uint64_t mtime = now[0], mtime_nsec = now[1];
    if (times) {
        kstat_t st;
        int have_old = 0;
        if (times[1] == LINUX_UTIME_OMIT || times[3] == LINUX_UTIME_OMIT) {
            if (vfs_vnode_stat(vn, &st) < 0)
                return -EINVAL;
            have_old = 1;
        }

        if (times[1] == LINUX_UTIME_OMIT) {
            atime = st.st_atime;
            atime_nsec = st.st_atime_nsec;
        } else if (times[1] == LINUX_UTIME_NOW) {
            atime = now[0];
            atime_nsec = now[1];
        } else {
            atime = times[0];
            atime_nsec = times[1];
        }

        if (times[3] == LINUX_UTIME_OMIT) {
            if (!have_old && vfs_vnode_stat(vn, &st) < 0)
                return -EINVAL;
            mtime = st.st_mtime;
            mtime_nsec = st.st_mtime_nsec;
        } else if (times[3] == LINUX_UTIME_NOW) {
            mtime = now[0];
            mtime_nsec = now[1];
        } else {
            mtime = times[2];
            mtime_nsec = times[3];
        }
    }
    if (atime_nsec >= 1000000000ULL || mtime_nsec >= 1000000000ULL)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    int slot = vfs_time_meta_get_locked(vn);
    if (slot < 0) {
        spin_unlock_irqrestore(&g_time_meta_lock, flags);
        return -ENOSPC;
    }
    vfs_time_meta_t *tm = &g_time_meta[slot];
    tm->atime = atime;
    tm->atime_nsec = atime_nsec;
    tm->mtime = mtime;
    tm->mtime_nsec = mtime_nsec;
    tm->ctime = now[0];
    tm->ctime_nsec = now[1];
    spin_unlock_irqrestore(&g_time_meta_lock, flags);
    return 0;
}
