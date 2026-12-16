#include "fs/vfs/stat_perm.h"
#include "security/dac.h"
#include "core/lock.h"
#include "core/perf.h"
#include "core/string.h"
#include "core/timekeeping.h"

#define VFS_TIME_META_MAX 8192
#define VFS_TIME_META_HASH_BITS 11
#define VFS_TIME_META_HASH_SIZE (1U << VFS_TIME_META_HASH_BITS)
#define VFS_TIME_META_MNT_BITS 6
#define VFS_TIME_META_MNT_SIZE (1U << VFS_TIME_META_MNT_BITS)

typedef struct {
    int used;
    int hash_next;
    int hash_prev;
    int mnt_next;
    int mnt_prev;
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
static int g_time_meta_mnt_hash[VFS_TIME_META_MNT_SIZE];
static int g_time_meta_free;
static int g_time_meta_initialized;
static volatile uint32_t g_time_meta_seq;
static spinlock_t g_time_meta_lock = SPINLOCK_INIT;

static inline void vfs_time_meta_seq_begin(void)
{
    __atomic_add_fetch(&g_time_meta_seq, 1u, __ATOMIC_ACQUIRE);
}

static inline void vfs_time_meta_seq_end(void)
{
    __atomic_add_fetch(&g_time_meta_seq, 1u, __ATOMIC_RELEASE);
}

static unsigned vfs_time_meta_mix(uint64_t key, unsigned bits)
{
    key ^= key >> 30;
    return (unsigned)((key * 0x94d049bb133111ebULL) >> (64 - bits));
}

static unsigned vfs_time_meta_hash(void *mnt, uint64_t ino)
{
    uint64_t key = ((uint64_t)(uintptr_t)mnt * 0x9e3779b97f4a7c15ULL) ^
                   (ino * 0xbf58476d1ce4e5b9ULL);
    return vfs_time_meta_mix(key, VFS_TIME_META_HASH_BITS);
}

static unsigned vfs_time_meta_mnt_bucket(void *mnt)
{
    return vfs_time_meta_mix((uint64_t)(uintptr_t)mnt * 0x9e3779b97f4a7c15ULL,
                             VFS_TIME_META_MNT_BITS);
}

static void vfs_time_meta_init_locked(void)
{
    if (__atomic_load_n(&g_time_meta_initialized, __ATOMIC_RELAXED))
        return;
    for (unsigned i = 0; i < VFS_TIME_META_HASH_SIZE; i++)
        g_time_meta_hash[i] = -1;
    for (unsigned i = 0; i < VFS_TIME_META_MNT_SIZE; i++)
        g_time_meta_mnt_hash[i] = -1;
    for (int i = 0; i < VFS_TIME_META_MAX; i++) {
        g_time_meta[i].free_next = i + 1;
        g_time_meta[i].hash_next = -1;
        g_time_meta[i].hash_prev = -1;
        g_time_meta[i].mnt_next = -1;
        g_time_meta[i].mnt_prev = -1;
    }
    g_time_meta[VFS_TIME_META_MAX - 1].free_next = -1;
    g_time_meta_free = 0;
    __atomic_store_n(&g_time_meta_initialized, 1, __ATOMIC_RELEASE);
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
    vfs_time_meta_t *e = &g_time_meta[slot];
    memset(e, 0, sizeof(*e));
    e->used = 1;
    e->mnt = vn->mnt;
    e->ino = vn->ino;
    e->free_next = -1;

    unsigned bucket = vfs_time_meta_hash(vn->mnt, vn->ino);
    int head = g_time_meta_hash[bucket];
    e->hash_prev = -1;
    e->hash_next = head;
    if (head >= 0)
        g_time_meta[head].hash_prev = slot;
    __atomic_store_n(&g_time_meta_hash[bucket], slot, __ATOMIC_RELEASE);

    unsigned mb = vfs_time_meta_mnt_bucket(vn->mnt);
    int mhead = g_time_meta_mnt_hash[mb];
    e->mnt_prev = -1;
    e->mnt_next = mhead;
    if (mhead >= 0)
        g_time_meta[mhead].mnt_prev = slot;
    __atomic_store_n(&g_time_meta_mnt_hash[mb], slot, __ATOMIC_RELEASE);
    return slot;
}

static void vfs_time_meta_free_locked(int slot)
{
    vfs_time_meta_t *e = &g_time_meta[slot];
    unsigned bucket = vfs_time_meta_hash(e->mnt, e->ino);
    int hprev = e->hash_prev;
    int hnext = e->hash_next;
    if (hprev >= 0)
        g_time_meta[hprev].hash_next = hnext;
    else
        __atomic_store_n(&g_time_meta_hash[bucket], hnext, __ATOMIC_RELEASE);
    if (hnext >= 0)
        g_time_meta[hnext].hash_prev = hprev;

    unsigned mb = vfs_time_meta_mnt_bucket(e->mnt);
    int mprev = e->mnt_prev;
    int mnext = e->mnt_next;
    if (mprev >= 0)
        g_time_meta[mprev].mnt_next = mnext;
    else
        __atomic_store_n(&g_time_meta_mnt_hash[mb], mnext, __ATOMIC_RELEASE);
    if (mnext >= 0)
        g_time_meta[mnext].mnt_prev = mprev;

    e->used = 0;
    e->mnt = NULL;
    e->ino = 0;
    e->hash_next = e->hash_prev = e->mnt_next = e->mnt_prev = -1;
    e->free_next = g_time_meta_free;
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
    uint32_t need = vfs_dac_need(mask);
    if (!need)
        return 0;
    /* When all three POSIX classes (owner/group/other) grant every requested
     * bit, DAC allows the access regardless of uid/gid/groups/capabilities,
     * and regular-file execute already has all x bits set. */
    uint32_t all_classes = need | (need << 3) | (need << 6);
    if ((st_mode & all_classes) == all_classes)
        return 0;

    int bypass = proc_has_cap(cur, CAP_DAC_OVERRIDE) ||
                 (!(mask & W_OK) && proc_has_cap(cur, CAP_DAC_READ_SEARCH));
    /* CAP_DAC_OVERRIDE may bypass the permission bits, but never the rule
     * that a regular file needs at least one execute bit to be executed. */
    if (bypass) {
        if ((mask & X_OK) && ((st_mode & S_IFMT) == S_IFREG) &&
            !(st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
            return -EACCES;
        return 0;
    }

    sec_dac_cred_t cred;
    vfs_dac_cred(cur, uid, gid, 0, &cred);
    return sec_dac_may(&cred, file_uid, file_uid, file_gid, file_gid,
                       st_mode, need, 0) ? 0 : -EACCES;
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

static bool vfs_time_meta_read_lockless(vnode_t *vn, unsigned bucket,
                                        int counted, kstat_t *st)
{
    if (!__atomic_load_n(&g_time_meta_initialized, __ATOMIC_ACQUIRE))
        return false;
    int head = __atomic_load_n(&g_time_meta_hash[bucket], __ATOMIC_ACQUIRE);
    if (head < 0) {
        if (counted)
            a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
        return true;
    }
    uint32_t seq1 = __atomic_load_n(&g_time_meta_seq, __ATOMIC_ACQUIRE);
    if (seq1 & 1u)
        return false;
    uint64_t probes = 0;
    int found = -1;
    vfs_time_meta_t snap = {0};
    int slot = __atomic_load_n(&g_time_meta_hash[bucket], __ATOMIC_ACQUIRE);
    for (int steps = 0; slot >= 0 && slot < VFS_TIME_META_MAX && steps < 16; steps++) {
        probes++;
        if (__atomic_load_n(&g_time_meta[slot].mnt, __ATOMIC_RELAXED) == vn->mnt &&
            __atomic_load_n(&g_time_meta[slot].ino, __ATOMIC_RELAXED) == vn->ino) {
            snap.atime = __atomic_load_n(&g_time_meta[slot].atime, __ATOMIC_RELAXED);
            snap.atime_nsec = __atomic_load_n(&g_time_meta[slot].atime_nsec, __ATOMIC_RELAXED);
            snap.mtime = __atomic_load_n(&g_time_meta[slot].mtime, __ATOMIC_RELAXED);
            snap.mtime_nsec = __atomic_load_n(&g_time_meta[slot].mtime_nsec, __ATOMIC_RELAXED);
            snap.ctime = __atomic_load_n(&g_time_meta[slot].ctime, __ATOMIC_RELAXED);
            snap.ctime_nsec = __atomic_load_n(&g_time_meta[slot].ctime_nsec, __ATOMIC_RELAXED);
            found = slot;
            break;
        }
        slot = __atomic_load_n(&g_time_meta[slot].hash_next, __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if ((slot >= 0 && found < 0) ||
        seq1 != __atomic_load_n(&g_time_meta_seq, __ATOMIC_RELAXED))
        return false;
    if (counted) {
        a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
        a20_perf_add(A20_PERF_VFS_TIME_META_PROBES, probes);
    }
    if (found >= 0) {
        st->st_atime = snap.atime;
        st->st_atime_nsec = snap.atime_nsec;
        st->st_mtime = snap.mtime;
        st->st_mtime_nsec = snap.mtime_nsec;
        st->st_ctime = snap.ctime;
        st->st_ctime_nsec = snap.ctime_nsec;
    }
    return true;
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
    int counted = vfs_time_meta_counted(vn->mnt);
    unsigned bucket = vfs_time_meta_hash(vn->mnt, vn->ino);
    if (!vfs_time_meta_read_lockless(vn, bucket, counted, st)) {
        uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
        vfs_time_meta_init_locked();
        int slot = vfs_time_meta_find_locked(vn->mnt, vn->ino, counted);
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
    }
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
    int counted = vfs_time_meta_counted(mnt);
    unsigned bucket = vfs_time_meta_hash(mnt, ino);
    if (!__atomic_load_n(&g_time_meta_initialized, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_time_meta_hash[bucket], __ATOMIC_ACQUIRE) < 0) {
        if (counted)
            a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    int slot = vfs_time_meta_find_locked(mnt, ino, counted);
    if (slot >= 0) {
        vfs_time_meta_seq_begin();
        vfs_time_meta_free_locked(slot);
        vfs_time_meta_seq_end();
    }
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
    int counted = vfs_time_meta_counted(mnt);
    unsigned mb = vfs_time_meta_mnt_bucket(mnt);
    if (!__atomic_load_n(&g_time_meta_initialized, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_time_meta_mnt_hash[mb], __ATOMIC_ACQUIRE) < 0) {
        if (counted)
            a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    uint64_t probes = 0;
    if (counted)
        a20_perf_count(A20_PERF_VFS_TIME_META_CALLS);
    int slot = g_time_meta_mnt_hash[mb];
    bool seq_started = false;
    while (slot >= 0) {
        int next = g_time_meta[slot].mnt_next;
        probes++;
        if (g_time_meta[slot].mnt == mnt) {
            if (!seq_started) {
                vfs_time_meta_seq_begin();
                seq_started = true;
            }
            vfs_time_meta_free_locked(slot);
        }
        slot = next;
    }
    if (seq_started)
        vfs_time_meta_seq_end();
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
    vfs_time_meta_seq_begin();
    int slot = vfs_time_meta_get_locked(vn);
    if (slot < 0) {
        vfs_time_meta_seq_end();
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
    vfs_time_meta_seq_end();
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
        if ((times[1] == LINUX_UTIME_OMIT || times[3] == LINUX_UTIME_OMIT) &&
            vfs_vnode_stat(vn, &st) < 0)
            return -EINVAL;
        if (times[1] == LINUX_UTIME_OMIT) {
            atime = st.st_atime;
            atime_nsec = st.st_atime_nsec;
        } else if (times[1] != LINUX_UTIME_NOW) {
            atime = times[0];
            atime_nsec = times[1];
        }
        if (times[3] == LINUX_UTIME_OMIT) {
            mtime = st.st_mtime;
            mtime_nsec = st.st_mtime_nsec;
        } else if (times[3] != LINUX_UTIME_NOW) {
            mtime = times[2];
            mtime_nsec = times[3];
        }
    }
    if (atime_nsec >= 1000000000ULL || mtime_nsec >= 1000000000ULL)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&g_time_meta_lock);
    vfs_time_meta_init_locked();
    vfs_time_meta_seq_begin();
    int slot = vfs_time_meta_get_locked(vn);
    if (slot < 0) {
        vfs_time_meta_seq_end();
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
    vfs_time_meta_seq_end();
    spin_unlock_irqrestore(&g_time_meta_lock, flags);
    return 0;
}
