#include "fs/xattr.h"

#include "core/consts.h"
#include "core/lock.h"
#include "core/string.h"
#include "fs/vfs/stat_perm.h"
#include "proc/proc.h"

#define XATTR_TABLE_MAX 1024
#define XATTR_BUCKETS 64

typedef struct {
    int used;
    int next;                 /* index+1 of the next entry in this vnode chain,
                               * 0 = end of chain */
    void *mnt;
    uint64_t ino;
    char name[XATTR_NAME_MAX_LOCAL];
    size_t size;
    uint8_t value[XATTR_VALUE_MAX_LOCAL];
} xattr_store_t;

static xattr_store_t g_xattrs[XATTR_TABLE_MAX];
/* Bucket heads hold index+1 so that the zero-initialised table needs no
 * run-time setup and 0 unambiguously means "empty chain". */
static int g_xattr_heads[XATTR_BUCKETS];

/*
 * The table is shared by every task, and xattr_cleanup_vnode() runs from
 * vnode_put() on the last reference of a vnode while another CPU may be
 * inside xattr_get_vnode() copying that entry's value out.  g_xattr_lock is
 * a leaf: every critical section below is pure memory work (no allocation, no
 * VFS call, no copy_to_user), so it sits at the innermost end of the order in
 * core/lock.h and is never acquired while holding another lock.  Entries are
 * chained per (mnt, ino) instead of scanned, so lookup, listing and vnode
 * teardown are proportional to the number of attributes the inode actually
 * carries rather than to the table size.
 */
static spinlock_t g_xattr_lock = SPINLOCK_INIT;
static size_t g_xattr_count;

static int xattr_vnode_key(vnode_t *vn, void **mnt, uint64_t *ino)
{
    if (!vn || !mnt || !ino) return -ENOENT;
    *mnt = vn->mnt;
    *ino = vn->ino;
    return 0;
}

static unsigned xattr_bucket(void *mnt, uint64_t ino)
{
    uint64_t h = (uint64_t)(uintptr_t)mnt;
    h ^= ino * 0x9E3779B97F4A7C15ULL;
    h ^= h >> 29;
    return (unsigned)(h & (XATTR_BUCKETS - 1));
}

static int xattr_store_find(void *mnt, uint64_t ino, const char *name)
{
    for (int link = g_xattr_heads[xattr_bucket(mnt, ino)]; link > 0;
         link = g_xattrs[link - 1].next) {
        int i = link - 1;
        if (g_xattrs[i].mnt == mnt && g_xattrs[i].ino == ino &&
            strcmp(g_xattrs[i].name, name) == 0)
            return i;
    }
    return -1;
}

static void xattr_store_link(int idx, void *mnt, uint64_t ino)
{
    unsigned b = xattr_bucket(mnt, ino);
    g_xattrs[idx].next = g_xattr_heads[b];
    g_xattr_heads[b] = idx + 1;
    __atomic_store_n(&g_xattr_count, g_xattr_count + 1, __ATOMIC_RELEASE);
}

static void xattr_store_unlink(int idx)
{
    unsigned b = xattr_bucket(g_xattrs[idx].mnt, g_xattrs[idx].ino);
    int *pp = &g_xattr_heads[b];
    while (*pp > 0) {
        if (*pp - 1 == idx) {
            *pp = g_xattrs[idx].next;
            if (g_xattr_count)
                __atomic_store_n(&g_xattr_count, g_xattr_count - 1, __ATOMIC_RELEASE);
            return;
        }
        pp = &g_xattrs[*pp - 1].next;
    }
}

static int xattr_store_slot(void)
{
    for (int i = 0; i < XATTR_TABLE_MAX; i++)
        if (!g_xattrs[i].used) return i;
    return -ENOSPC;
}

static int xattr_check_name(const char *name)
{
    if (!name || !name[0]) return -EINVAL;
    if (strlen(name) >= XATTR_NAME_MAX_LOCAL) return -ERANGE;
    return 0;
}

int xattr_check_namespace(const char *name, int *needs_cap)
{
    int r = xattr_check_name(name);
    if (r < 0) return r;
    if (needs_cap) *needs_cap = 0;
    if (strncmp(name, XATTR_USER_PREFIX, strlen(XATTR_USER_PREFIX)) == 0) return 0;
    if (strncmp(name, XATTR_SYSTEM_PREFIX, strlen(XATTR_SYSTEM_PREFIX)) == 0) return 0;
    if (strncmp(name, XATTR_TRUSTED_PREFIX, strlen(XATTR_TRUSTED_PREFIX)) == 0) {
        if (needs_cap) *needs_cap = 1;
        return 0;
    }
    if (strncmp(name, XATTR_SECURITY_PREFIX, strlen(XATTR_SECURITY_PREFIX)) == 0) {
        if (needs_cap) *needs_cap = 1;
        return 0;
    }
    return -EINVAL;
}

static int xattr_vnode_namespace(vnode_t *vn, const char *name, int *needs_cap)
{
    if (name && vn->mnt && vn->mnt->type == FS_TYPE_BTRFS && !strcmp(name, "btrfs.compression")) {
        if (needs_cap) *needs_cap = 0;
        return 0;
    }
    return xattr_check_namespace(name, needs_cap);
}

/* A filesystem that persists attributes answers for the names it can store
 * durably and returns -EOPNOTSUPP for the rest; anything it refuses stays in
 * the volatile table below, so the two layers never hold the same name. */
static int xattr_backend_available(vnode_t *vn)
{
    return vn->ops && vn->ops->xattr_get && vn->ops->xattr_set &&
           vn->ops->xattr_list && vn->ops->xattr_remove;
}

/* Namespace policy for an xattr operation on @vn.
 *
 * `user.*` attributes are ordinary file data and follow the inode's read or
 * write permission.  `system.*`, `trusted.*` and `security.*` are kernel or
 * security-module namespaces and are never writable by an unprivileged
 * process.  Without this, any user could attach `security.capability` or
 * `system.*` state to a file they could not even write, and the attribute
 * store would become a privilege-confusion channel. */
static int xattr_perm_check(vnode_t *vn, const char *name, int write)
{
    if (!vn)
        return -ENOENT;
    if (write && (vn->fs_readonly || (vn->mnt && (vn->mnt->flags & VFS_MOUNT_RDONLY))))
        return -EROFS;
    if (!strcmp(name, "btrfs.compression")) {
        if (write && !vfs_current_owns(vn)) return -EPERM;
        return vfs_vnode_permission(vn, write ? W_OK : R_OK);
    }
    if (strncmp(name, XATTR_USER_PREFIX, strlen(XATTR_USER_PREFIX)) == 0) {
        /* user.* is only meaningful on regular files and directories. */
        if (vn->type != VFS_FT_REGULAR && vn->type != VFS_FT_DIR)
            return -EPERM;
        return vfs_vnode_permission(vn, write ? W_OK : R_OK);
    }
    if (strncmp(name, XATTR_SYSTEM_PREFIX, strlen(XATTR_SYSTEM_PREFIX)) == 0)
        return proc_has_cap(proc_current(), CAP_SYS_ADMIN) ? 0 : -EPERM;
    return 0;   /* trusted and security namespaces are gated by needs_cap */
}

int64_t xattr_set_vnode(vnode_t *vn, const char *name,
                        const void *value, size_t size, int flags)
{
    if (!vn) return -ENOENT;
    if (flags & ~(XATTR_CREATE | XATTR_REPLACE)) return -EINVAL;
    int needs_cap = 0;
    int nr = xattr_vnode_namespace(vn, name, &needs_cap);
    if (nr < 0) return nr;
    if (needs_cap && (!proc_current() || !proc_has_cap(proc_current(), CAP_SYS_ADMIN)))
        return -EPERM;
    int pr = xattr_perm_check(vn, name, 1);
    if (pr < 0) return pr;
    if (size > XATTR_VALUE_MAX_LOCAL) return -ENOSPC;
    if (size && !value) return -EINVAL;

    if (xattr_backend_available(vn)) {
        int r = vn->ops->xattr_set(vn, name, value, size, flags);
        if (r != -EOPNOTSUPP)
            return r;
    }

    void *mnt;
    uint64_t ino;
    xattr_vnode_key(vn, &mnt, &ino);
    spin_lock(&g_xattr_lock);
    int idx = xattr_store_find(mnt, ino, name);
    if ((flags & XATTR_CREATE) && idx >= 0) { spin_unlock(&g_xattr_lock); return -EEXIST; }
    if ((flags & XATTR_REPLACE) && idx < 0) { spin_unlock(&g_xattr_lock); return -ENODATA; }
    if (idx < 0) {
        idx = xattr_store_slot();
        if (idx < 0) { spin_unlock(&g_xattr_lock); return idx; }
        memset(&g_xattrs[idx], 0, sizeof(g_xattrs[idx]));
        g_xattrs[idx].used = 1;
        g_xattrs[idx].mnt = mnt;
        g_xattrs[idx].ino = ino;
        strncpy(g_xattrs[idx].name, name, XATTR_NAME_MAX_LOCAL - 1);
        xattr_store_link(idx, mnt, ino);
    }
    if (size)
        memcpy(g_xattrs[idx].value, value, size);
    g_xattrs[idx].size = size;
    spin_unlock(&g_xattr_lock);
    return 0;
}

int64_t xattr_get_vnode(vnode_t *vn, const char *name,
                        void *value, size_t size)
{
    if (!vn) return -ENOENT;
    int nr = xattr_vnode_namespace(vn, name, NULL);
    if (nr < 0) return nr;
    if (strncmp(name, XATTR_TRUSTED_PREFIX, strlen(XATTR_TRUSTED_PREFIX)) == 0 &&
        (!proc_current() || !proc_has_cap(proc_current(), CAP_SYS_ADMIN)))
        return -EPERM;
    int pr = xattr_perm_check(vn, name, 0);
    if (pr < 0) return pr;
    if (xattr_backend_available(vn)) {
        int r = vn->ops->xattr_get(vn, name, value, size);
        if (r != -EOPNOTSUPP)
            return r;
    }
    if (!__atomic_load_n(&g_xattr_count, __ATOMIC_ACQUIRE))
        return -ENODATA;
    void *mnt;
    uint64_t ino;
    xattr_vnode_key(vn, &mnt, &ino);
    spin_lock(&g_xattr_lock);
    int idx = xattr_store_find(mnt, ino, name);
    if (idx < 0) { spin_unlock(&g_xattr_lock); return -ENODATA; }
    int64_t have = (int64_t)g_xattrs[idx].size;
    if (value && size > 0) {
        if (size < g_xattrs[idx].size) have = -ERANGE;
        else memcpy(value, g_xattrs[idx].value, g_xattrs[idx].size);
    }
    spin_unlock(&g_xattr_lock);
    return have;
}

int64_t xattr_list_vnode(vnode_t *vn, char *list, size_t size)
{
    if (!vn) return -ENOENT;
    /* Listing exposes names that may describe security state, and Linux
     * requires read permission on the inode for it. */
    int pr = vfs_vnode_permission(vn, R_OK);
    if (pr < 0) return pr;

    /* The filesystem's durable names come first, then whatever stayed in the
     * volatile table.  A name only ever lives in one of the two layers. */
    int64_t be = -EOPNOTSUPP;
    if (xattr_backend_available(vn))
        be = vn->ops->xattr_list(vn, NULL, 0);

    void *mnt;
    uint64_t ino;
    xattr_vnode_key(vn, &mnt, &ino);
    spin_lock(&g_xattr_lock);
    size_t ram_total = 0;
    for (int link = g_xattr_heads[xattr_bucket(mnt, ino)]; link > 0;
         link = g_xattrs[link - 1].next)
        ram_total += strlen(g_xattrs[link - 1].name) + 1;

    size_t be_total = be > 0 ? (size_t)be : 0;
    if (!list || size == 0) {
        spin_unlock(&g_xattr_lock);
        return (int64_t)(be_total + ram_total);
    }
    if (size < be_total + ram_total) {
        spin_unlock(&g_xattr_lock);
        return -ERANGE;
    }
    spin_unlock(&g_xattr_lock);

    if (be_total) {
        int r = vn->ops->xattr_list(vn, list, be_total);
        if (r < 0)
            return r;
        if ((size_t)r != be_total)
            return -EIO;
    }

    spin_lock(&g_xattr_lock);
    size_t off = be_total;
    for (int link = g_xattr_heads[xattr_bucket(mnt, ino)]; link > 0;
         link = g_xattrs[link - 1].next) {
        size_t len = strlen(g_xattrs[link - 1].name) + 1;
        memcpy(list + off, g_xattrs[link - 1].name, len);
        off += len;
    }
    spin_unlock(&g_xattr_lock);
    return (int64_t)off;
}

int64_t xattr_remove_vnode(vnode_t *vn, const char *name)
{
    if (!vn) return -ENOENT;
    int needs_cap = 0;
    int nr = xattr_vnode_namespace(vn, name, &needs_cap);
    if (nr < 0) return nr;
    if (needs_cap && (!proc_current() || !proc_has_cap(proc_current(), CAP_SYS_ADMIN)))
        return -EPERM;
    int pr = xattr_perm_check(vn, name, 1);
    if (pr < 0) return pr;
    if (xattr_backend_available(vn)) {
        int r = vn->ops->xattr_remove(vn, name);
        if (r != -EOPNOTSUPP)
            return r;
    }
    void *mnt;
    uint64_t ino;
    xattr_vnode_key(vn, &mnt, &ino);
    spin_lock(&g_xattr_lock);
    int idx = xattr_store_find(mnt, ino, name);
    if (idx < 0) { spin_unlock(&g_xattr_lock); return -ENODATA; }
    xattr_store_unlink(idx);
    memset(&g_xattrs[idx], 0, sizeof(g_xattrs[idx]));
    spin_unlock(&g_xattr_lock);
    return 0;
}

void xattr_cleanup_vnode(vnode_t *vn)
{
    if (!vn || !__atomic_load_n(&g_xattr_count, __ATOMIC_ACQUIRE)) return;
    void *mnt = vn->mnt;
    uint64_t ino = vn->ino;
    spin_lock(&g_xattr_lock);
    int *pp = &g_xattr_heads[xattr_bucket(mnt, ino)];
    while (*pp > 0) {
        int idx = *pp - 1;
        if (g_xattrs[idx].mnt == mnt && g_xattrs[idx].ino == ino) {
            *pp = g_xattrs[idx].next;
            memset(&g_xattrs[idx], 0, sizeof(g_xattrs[idx]));
            if (g_xattr_count)
                __atomic_store_n(&g_xattr_count, g_xattr_count - 1, __ATOMIC_RELEASE);
            continue;
        }
        pp = &g_xattrs[idx].next;
    }
    spin_unlock(&g_xattr_lock);
}
