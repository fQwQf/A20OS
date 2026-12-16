/* Btrfs VFS adapter. One mutex protects the Rust volume/transaction and
 * canonical vnode map. Each non-root vnode holds its parent alive. */
#include "fs/btrfs.h"
#include "engine.h"
#include "uapi/linux/fsverity.h"
#include "fs/block_cache.h"
#ifdef A20_KERNEL_BUILD
#include "core/stdio.h"
#include "fs/page_cache.h"
#include "fs/vfs/file.h"
#include "fs/quota.h"
#include "fs/vfs/dcache.h"
#include "fs/vfs/mntns.h"
#include "fs/vfs/stat_perm.h"
#include "fs/fdtable.h"
#include "fs/devfs.h"
#include "fs/pipe.h"
#include "core/random.h"
#include "sys/usercopy.h"
#include "mm/vm.h"
#include "fs/mount_setup.h"
#include "fs/uxfs.h"
#endif
#include "core/defs.h"
#include "core/string.h"
#include "core/timekeeping.h"
#include "mm/slab.h"
#include "proc/proc.h"
#ifdef A20_KERNEL_BUILD
#include "proc/userns.h"
#include "mm/swap.h"
#endif

#ifdef A20_KERNEL_BUILD
/* Translate driver sectors to the byte addresses used by the disk engine. */
int a20_btrfs_report_zone(bcache_t *bc, uint64_t offset, block_zone_t *zone)
{
    if (!bc || !bc->dev || !bc->dev->sector_size) return -EINVAL;
    uint32_t sector = bc->dev->sector_size;
    int rc = mount_setup_report_zone(bc->dev, offset / sector, zone);
    if (rc) return rc;
    if (__builtin_mul_overflow(zone->start, sector, &zone->start) ||
        __builtin_mul_overflow(zone->length, sector, &zone->length) ||
        __builtin_mul_overflow(zone->capacity, sector, &zone->capacity) ||
        __builtin_mul_overflow(zone->write_pointer, sector, &zone->write_pointer))
        return -EOVERFLOW;
    return 0;
}

/* Filesystem transactions serialize access to the member cache. Sequential
 * media must receive precisely these sectors in order, without page writeback
 * rewriting an earlier sector or rounding the requested length up. */
int a20_btrfs_zone_write(bcache_t *bc, uint64_t offset, const void *data, size_t bytes)
{
    if (!bc || !bc->dev || !bc->dev->write_sector ||
        offset % BCACHE_BLOCK_SIZE || bytes % BCACHE_BLOCK_SIZE || !bytes)
        return -EINVAL;
    int rc = bc->dev->write_sector(bc->dev, offset / BCACHE_BLOCK_SIZE, data,
                                   bytes / BCACHE_BLOCK_SIZE);
    for (uint64_t at = offset; at < offset + bytes; ) {
        bcache_invalidate_page(bc, at / PCACHE_PAGE_SIZE);
        at = (at / PCACHE_PAGE_SIZE + 1) * PCACHE_PAGE_SIZE;
    }
    return rc;
}

int a20_btrfs_zone_reset(bcache_t *bc, uint64_t offset)
{
    if (!bc || offset % BCACHE_BLOCK_SIZE) return -EINVAL;
    return mount_setup_reset_zone(bc->dev, offset / BCACHE_BLOCK_SIZE);
}
#endif

typedef struct btrfs_node btrfs_node_t;
typedef struct btrfs_tree_dev {
    uint64_t tree, dev;
    struct btrfs_tree_dev *next;
} btrfs_tree_dev_t;

typedef struct { block_dev_t *dev; char path[13]; } btrfs_device_t;

/* EVACUATING and PUBLISHING are shared with the Rust relocation engine. */
enum { DEVICE_IDLE, DEVICE_EVACUATING, DEVICE_CANCEL_REQUESTED, DEVICE_PUBLISHING, DEVICE_ADDING, DEVICE_REPLACING,
       DEVICE_BALANCING, DEVICE_BALANCE_PAUSED, DEVICE_REPLACE_SUSPENDED, DEVICE_SCRUBBING };

typedef struct btrfs_scrub_job {
    struct btrfs_scrub_job *next;
    bcache_t *bc;
    uint64_t id, start, end, flags;
    btrfs_scrub_progress_t progress;
    unsigned state;
} btrfs_scrub_job_t;

typedef struct btrfs_sb {
    btrfs_member_t *members;
    btrfs_device_t *devices;
    size_t num_devices;
    char mount_fallback[13];
    block_dev_t *pending_device;
    btrfs_volume_t *volume;
    uint8_t fsid[16];
    bool fsid_claimed;
    mutex_t lock;
#ifdef A20_KERNEL_BUILD
    btrfs_scrub_job_t *scrubs;
    unsigned active_scrubs;
    uint32_t scrub_previous_operation;
    bool cancel_scrubs;
    uint64_t freezing_tree;
    uint32_t device_operation;
    bool replacing;
    uint64_t balance_epoch;
    uint64_t replace_start;
    btrfs_replace_status_t replace_status;
    btrfs_replace_counters_t replace_counters;
#endif
    btrfs_node_t *nodes;
    btrfs_tree_dev_t *tree_devs;
    struct btrfs_sb *next;
} btrfs_sb_t;

struct btrfs_node {
    vnode_t vn;
    btrfs_sb_t *sb;
    btrfs_node_t *next;
    uint64_t tree, dev;
    uint32_t rdev;
    bool orphan;
#ifdef A20_KERNEL_BUILD
    unsigned writers;
    bool enabling_verity;
#endif
};

static vnode_ops_t vnode_ops;
static spinlock_t volumes_lock = SPINLOCK_INIT;
static btrfs_sb_t *volumes;

static bool device_claimed_locked(block_dev_t *device)
{
    for (btrfs_sb_t *sb = volumes; sb; sb = sb->next) {
#ifdef A20_KERNEL_BUILD
        if (sb->pending_device && mount_setup_devices_overlap(sb->pending_device, device)) return true;
#endif
        for (size_t i = 0; i < sb->num_devices; i++) {
#ifdef A20_KERNEL_BUILD
            if (mount_setup_devices_overlap(sb->devices[i].dev, device)) return true;
#else
            if (sb->devices[i].dev == device) return true;
#endif
        }
    }
    return false;
}

#ifdef A20_KERNEL_BUILD
bool btrfs_device_claimed(block_dev_t *device)
{
    uint64_t irq = spin_lock_irqsave(&volumes_lock);
    bool owned = device_claimed_locked(device);
    spin_unlock_irqrestore(&volumes_lock, irq);
    return owned;
}
#endif

static uint64_t now_seconds(void)
{
    uint64_t ts[2];
    timekeeping_get_realtime(ts);
    return ts[0];
}

static btrfs_sb_t *volume_of(vnode_t *vn)
{
    return ((btrfs_node_t *)vn)->sb;
}

static btrfs_node_t *find_node(btrfs_sb_t *sb, uint64_t ino)
{
    for (btrfs_node_t *n = sb->nodes; n; n = n->next)
        if (n->vn.ino == ino && vnode_ref_read(&n->vn) > 0)
            return n;
    return NULL;
}

/* A subvolume has its own inode number space. stat(2) distinguishes the
 * namespaces by device, while the VFS and UXFS keep mount-wide vnode keys. */
static int tree_device(btrfs_sb_t *sb, uint64_t tree, uint64_t *dev)
{
    for (btrfs_tree_dev_t *p = sb->tree_devs; p; p = p->next) {
        if (p->tree == tree) {
            *dev = p->dev;
            return 0;
        }
    }
    btrfs_tree_dev_t *p = kmalloc(sizeof(*p));
    if (!p) return -ENOMEM;
    static uint32_t next_minor;
    uint32_t minor = __atomic_add_fetch(&next_minor, 1, __ATOMIC_RELAXED);
    p->tree = tree;
    p->dev = (0xf0u << 8) | (minor & 255) | ((uint64_t)(minor & ~255u) << 12);
    p->next = sb->tree_devs;
    sb->tree_devs = p;
    *dev = p->dev;
    return 0;
}

static void free_super(btrfs_sb_t *sb)
{
#ifdef A20_KERNEL_BUILD
    while (sb->scrubs) {
        btrfs_scrub_job_t *job = sb->scrubs;
        sb->scrubs = job->next;
        kfree(job);
    }
#endif
    while (sb->tree_devs) {
        btrfs_tree_dev_t *p = sb->tree_devs;
        sb->tree_devs = p->next;
        kfree(p);
    }
    kfree(sb->members);
    kfree(sb->devices);
    kfree(sb);
}

static int publish_node(btrfs_sb_t *sb, uint64_t ino, vnode_t *parent,
                        btrfs_node_t *node, vnode_t **out)
{
    vnode_t *vn = &node->vn;
    btrfs_attr_t a;
    int rc = a20_btrfs_attr(sb->volume, ino, &a);
    if (rc < 0) return rc;
    if (a.size > (size_t)-1) return -EOVERFLOW;
    switch (a.mode & S_IFMT) {
    case S_IFREG: vn->type = VFS_FT_REGULAR; break;
    case S_IFDIR: vn->type = VFS_FT_DIR; break;
    case S_IFLNK: vn->type = VFS_FT_SYMLINK; break;
    case S_IFIFO: vn->type = VFS_FT_FIFO; break;
    case S_IFCHR: case S_IFBLK: case S_IFSOCK: vn->type = VFS_FT_SPECIAL; break;
    default: return -EOPNOTSUPP;
    }
    rc = tree_device(sb, a.tree, &node->dev);
    if (rc) return rc;
    vn->ops = &vnode_ops;
    vn->ino = ino;
    vn->fs_readonly = a.readonly;
    vn->fs_verity = a.verity;
    node->tree = a.tree;
    node->rdev = a.rdev;
    vn->uid = a.uid;
    vn->gid = a.gid;
    vn->mode = a.mode;
    vn->size = (size_t)a.size;
    vn->parent = parent ? parent : vn;
    if (parent) {
        vnode_get(parent);
        vn->mnt = parent->mnt;
    }
    vnode_ref_init(vn, 1);
    node->sb = sb;
    node->next = sb->nodes;
    sb->nodes = node;
    *out = vn;
    return 0;
}

static void unclaim_device(btrfs_sb_t *sb)
{
    uint64_t flags = spin_lock_irqsave(&volumes_lock);
    btrfs_sb_t **p = &volumes;
    while (*p != sb) p = &(*p)->next;
    *p = sb->next;
    spin_unlock_irqrestore(&volumes_lock, flags);
}

static void release_node(vnode_t *vn)
{
    btrfs_node_t *node = (btrfs_node_t *)vn;
    btrfs_sb_t *sb = node->sb;
    vnode_t *parent = vn->parent;
    mutex_lock(&sb->lock);
    btrfs_node_t **p = &sb->nodes;
    while (*p != node) p = &(*p)->next;
    *p = node->next;
    /* On I/O failure the on-disk orphan item survives for mount recovery. */
    if (node->orphan) a20_btrfs_reap(sb->volume, vn->ino);
    mutex_unlock(&sb->lock);
    if (vn == parent) {
        a20_btrfs_drop(sb->volume);
        for (size_t i = 0; i < sb->num_devices; i++) bcache_destroy(sb->members[i].bc);
        unclaim_device(sb);
        free_super(sb);
    } else {
        vnode_put(parent);
    }
    kfree(node);
}

static int lookup(vnode_t *dir, const char *name, vnode_t **out)
{
    btrfs_sb_t *sb = volume_of(dir);
    uint64_t ino;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_lookup(sb->volume, dir->ino, name, strlen(name), &ino);
    if (rc == 0) {
        btrfs_node_t *node = find_node(sb, ino);
        if (node && vnode_get_unless_zero(&node->vn)) {
            *out = &node->vn;
        } else {
            node = kcalloc(1, sizeof(*node));
            rc = node ? publish_node(sb, ino, dir, node, out) : -ENOMEM;
            if (rc < 0) kfree(node);
        }
    }
    mutex_unlock(&sb->lock);
    return rc;
}

static int create_node(vnode_t *dir, const char *name, int mode, uint32_t rdev, vnode_t **out)
{
    btrfs_sb_t *sb = volume_of(dir);
    btrfs_node_t *node = out ? kcalloc(1, sizeof(*node)) : NULL;
    if (out && !node) return -ENOMEM;
    task_t *task = proc_current();
    uint64_t ino;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_mknod(sb->volume, dir->ino, name, strlen(name), mode, rdev,
                              task ? task->cred.fsuid : 0, task ? task->cred.fsgid : 0,
                              now_seconds(), &ino);
    if (!rc) {
        dir->size += 2 * strlen(name);
        if (out) rc = publish_node(sb, ino, dir, node, out);
    }
    mutex_unlock(&sb->lock);
    if (rc < 0) kfree(node);
    return rc;
}

static int create(vnode_t *dir, const char *name, int mode, vnode_t **out)
{
    return create_node(dir, name, S_IFREG | (mode & 07777), 0, out);
}

static int make_dir(vnode_t *dir, const char *name, int mode)
{
    return create_node(dir, name, S_IFDIR | (mode & 07777), 0, NULL);
}

static int remove_name(vnode_t *dir, const char *name, int is_dir)
{
    btrfs_sb_t *sb = volume_of(dir);
    uint64_t ino;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_lookup(sb->volume, dir->ino, name, strlen(name), &ino);
    if (!rc) {
        btrfs_node_t *node = find_node(sb, ino);
        rc = a20_btrfs_remove(sb->volume, dir->ino, name, strlen(name), is_dir,
                              node != NULL, now_seconds());
        if (!rc) {
            dir->size -= 2 * strlen(name);
            if (node) node->orphan = true;
        }
    }
    mutex_unlock(&sb->lock);
    return rc;
}

static int unlink_node(vnode_t *dir, const char *name) { return remove_name(dir, name, 0); }
static int remove_dir(vnode_t *dir, const char *name) { return remove_name(dir, name, 1); }

static int rename_node(vnode_t *old_dir, const char *old, vnode_t *new_dir,
                       const char *new, unsigned flags)
{
    btrfs_sb_t *sb = volume_of(old_dir);
    if (volume_of(new_dir) != sb) return -EXDEV;
    size_t olen = strlen(old), nlen = strlen(new);
    uint64_t ino, target;
    vnode_t *put = NULL;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_lookup(sb->volume, old_dir->ino, old, olen, &ino);
    if (!rc) {
        int exists = !a20_btrfs_lookup(sb->volume, new_dir->ino, new, nlen, &target);
        btrfs_node_t *dst = exists ? find_node(sb, target) : NULL;
        rc = a20_btrfs_rename(sb->volume, old_dir->ino, old, olen, new_dir->ino,
                              new, nlen, flags, dst != NULL, now_seconds());
        if (!rc && (!exists || target != ino)) {
            old_dir->size -= 2 * olen;
            if (!exists) new_dir->size += 2 * nlen;
            if (dst) dst->orphan = true;
            btrfs_node_t *src = find_node(sb, ino);
            if (src && old_dir != new_dir) {
                put = src->vn.parent;
                src->vn.parent = new_dir;
                vnode_get(new_dir);
            }
        }
    }
    mutex_unlock(&sb->lock);
    if (put) vnode_put(put);
    return rc;
}

static int stat_node(vnode_t *vn, kstat_t *st)
{
    btrfs_sb_t *sb = volume_of(vn);
    btrfs_attr_t a;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_attr(sb->volume, vn->ino, &a);
    mutex_unlock(&sb->lock);
    if (rc < 0) return rc;
    *st = (kstat_t){.st_dev = ((btrfs_node_t *)vn)->dev, .st_ino = a.ino, .st_mode = a.mode, .st_uid = a.uid, .st_gid = a.gid,
        .st_rdev = a.rdev, .st_nlink = a.links, .st_size = a.size, .st_blksize = PAGE_SIZE,
        .st_blocks = (a.bytes + 511) / 512, .st_atime = a.atime, .st_ctime = a.ctime,
        .st_mtime = a.mtime, .st_atime_nsec = a.atime_nsec, .st_ctime_nsec = a.ctime_nsec,
        .st_mtime_nsec = a.mtime_nsec};
    return 0;
}

static int sync_node(vnode_t *vn)
{
    btrfs_sb_t *sb = volume_of(vn);
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_flush(sb->volume);
    mutex_unlock(&sb->lock);
    return rc;
}

static int stat_fs(vnode_t *vn, kstatfs_t *st)
{
    btrfs_sb_t *sb = volume_of(vn);
    uint64_t total, used, block;
    mutex_lock(&sb->lock);
    a20_btrfs_space(sb->volume, &total, &used, &block);
    unsigned flags = vn->mnt ? (unsigned)vn->mnt->flags : 0;
    mutex_unlock(&sb->lock);
    *st = (kstatfs_t){.f_type = 0x9123683e, .f_bsize = block, .f_frsize = block,
        .f_blocks = total / block, .f_bfree = (total - used) / block,
        .f_bavail = (total - used) / block, .f_namelen = 255,
        .f_flags = flags};
    return 0;
}

static int read_at(vnode_t *vn, uint64_t off, void *data, size_t len)
{
    btrfs_sb_t *sb = volume_of(vn);
    mutex_lock(&sb->lock);
    int n = a20_btrfs_read(sb->volume, vn->ino, off, data, len);
    mutex_unlock(&sb->lock);
    return n;
}

static int write_at(vnode_t *vn, uint64_t off, const void *data, size_t len)
{
    btrfs_sb_t *sb = volume_of(vn);
    if (off > (size_t)-1 || len > (size_t)-1 - off) return -EFBIG;
    mutex_lock(&sb->lock);
    int n = a20_btrfs_write(sb->volume, vn->ino, off, data, len, now_seconds());
    if (n > 0 && off + (unsigned)n > vn->size) vn->size = off + (unsigned)n;
    mutex_unlock(&sb->lock);
    return n;
}

static int readpage(vnode_t *vn, uint64_t page, void *data, size_t len)
{
    if (page > (~0ULL / PAGE_SIZE)) return -EOVERFLOW;
    return read_at(vn, page * PAGE_SIZE, data, len);
}

static int writepage(vnode_t *vn, uint64_t page, const void *data, size_t len)
{
    if (page > (~0ULL / PAGE_SIZE)) return -EOVERFLOW;
    uint64_t off = page * PAGE_SIZE;
    if (off >= vn->size) return 0;
    if (len > vn->size - off) len = vn->size - off;
    return write_at(vn, off, data, len);
}

static int truncate_node(vnode_t *vn, size_t size)
{
    btrfs_sb_t *sb = volume_of(vn);
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_truncate(sb->volume, vn->ino, size, now_seconds());
    if (!rc) vn->size = size;
    mutex_unlock(&sb->lock);
    return rc;
}

static int link_node(vnode_t *dir, const char *name, vnode_t *target)
{
    if (target->ops != &vnode_ops || volume_of(dir) != volume_of(target)) return -EXDEV;
    btrfs_sb_t *sb = volume_of(dir);
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_link(sb->volume, dir->ino, name, strlen(name), target->ino, now_seconds());
    if (!rc) dir->size += strlen(name) * 2;
    mutex_unlock(&sb->lock);
    return rc;
}

static int symlink_node(vnode_t *dir, const char *name, const char *target)
{
    btrfs_sb_t *sb = volume_of(dir);
    task_t *task = proc_current();
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_symlink(sb->volume, dir->ino, name, strlen(name), target, strlen(target),
        task ? task->cred.fsuid : 0, task ? task->cred.fsgid : 0, now_seconds());
    if (!rc) dir->size += strlen(name) * 2;
    mutex_unlock(&sb->lock);
    return rc;
}

static int setattr_node(vnode_t *vn, int mode, int uid, int gid,
                        const uint64_t *atime, const uint64_t *mtime, const uint64_t *ctime)
{
    btrfs_sb_t *sb = volume_of(vn);
    uint64_t times[6] = {0};
    if (ctime) memcpy(times + 4, ctime, 2 * sizeof(uint64_t));
    else timekeeping_get_realtime(times + 4);
    if (atime) memcpy(times, atime, 2 * sizeof(uint64_t));
    if (mtime) memcpy(times + 2, mtime, 2 * sizeof(uint64_t));
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_setattr(sb->volume, vn->ino, mode, uid, gid, times,
                               4u | (atime ? 1u : 0) | (mtime ? 2u : 0));
    if (!rc) {
        if (mode >= 0) vn->mode = (vn->mode & ~07777u) | (mode & 07777);
        if (uid >= 0) vn->uid = uid;
        if (gid >= 0) vn->gid = gid;
        if ((uid >= 0 || gid >= 0) && vn->type != VFS_FT_DIR) vn->mode &= ~06000u;
    }
    mutex_unlock(&sb->lock);
    return rc;
}

static int chmod_node(vnode_t *vn, int mode) { return setattr_node(vn,mode,-1,-1,NULL,NULL,NULL); }
static int chown_node(vnode_t *vn, int uid, int gid) { return setattr_node(vn,-1,uid,gid,NULL,NULL,NULL); }
static int times_node(vnode_t *vn,const uint64_t a[2],const uint64_t m[2],const uint64_t c[2])
{ return setattr_node(vn,-1,-1,-1,a,m,c); }

static int xattr_node(vnode_t *vn, unsigned op, const char *name, void *data, size_t size, int flags)
{
    btrfs_sb_t *sb = volume_of(vn);
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_xattr(sb->volume, vn->ino, op, name, name ? strlen(name) : 0,
                             data, size, flags, now_seconds());
    mutex_unlock(&sb->lock);
    return rc;
}
static int get_xattr(vnode_t *vn, const char *n, void *p, size_t size)
{ return xattr_node(vn, 0, n, p, size, 0); }
static int set_xattr(vnode_t *vn, const char *n, const void *p, size_t size, int flags)
{ return xattr_node(vn, 1, n, (void *)p, size, flags); }
static int list_xattr(vnode_t *vn, char *p, size_t size)
{ return xattr_node(vn, 2, NULL, p, size, 0); }
static int remove_xattr(vnode_t *vn, const char *n)
{ return xattr_node(vn, 3, n, NULL, 0, 0); }

static int readlink_node(vnode_t *vn, char *buf, size_t size)
{
    if (vn->type != VFS_FT_SYMLINK || !size) return -EINVAL;
    int n = read_at(vn, 0, buf, size - 1);
    if (n >= 0) buf[n] = 0;
    return n;
}

static int read_file(vfile_t *vf, char *buf, size_t count)
{
    int n = read_at(vf->vnode, vf->offset, buf, count);
    if (n > 0) vf->offset += n;
    return n;
}

static int write_file(vfile_t *vf, const char *buf, size_t count)
{
    int n = write_at(vf->vnode, vf->offset, buf, count);
    if (n > 0) vf->offset += n;
    return n;
}

static long seek_file(vfile_t *vf, long offset, int whence)
{
    long base, result;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (long)vf->offset; break;
    case SEEK_END: base = (long)vf->vnode->size; break;
    default: return -EINVAL;
    }
    if (base < 0 || __builtin_add_overflow(base, offset, &result) || result < 0)
        return -EINVAL;
    vf->offset = result;
    return result;
}

static int read_dir(vfile_t *vf, void *out, size_t size)
{
    if (vf->vnode->type != VFS_FT_DIR) return -ENOTDIR;
    static const uint8_t types[] = { DT_UNKNOWN, DT_REG, DT_DIR, DT_CHR,
                                     DT_BLK, DT_FIFO, DT_SOCK, DT_LNK };
    btrfs_sb_t *sb = volume_of(vf->vnode);
    size_t done = 0;
    int rc;
    mutex_lock(&sb->lock);
    for (;;) {
        btrfs_dirent_t entry;
        rc = a20_btrfs_next(sb->volume, vf->vnode->ino, vf->offset, &entry);
        if (rc <= 0) break;
        size_t len = (offsetof(vfs_dirent64_t, d_name) + entry.len + 1 + 7) & ~(size_t)7;
        if (len > size - done) { rc = -EINVAL; break; }
        if (entry.next > (size_t)-1) { rc = -EOVERFLOW; break; }
        vfs_dirent64_t *de = (void *)((char *)out + done);
        memset(de, 0, len);
#ifdef A20_KERNEL_BUILD
        de->d_ino = entry.raw_ino;
#else
        de->d_ino = entry.ino;
#endif
        de->d_off = entry.next;
        de->d_reclen = (uint16_t)len;
        de->d_type = entry.type < sizeof(types) ? types[entry.type] : DT_UNKNOWN;
        memcpy(de->d_name, entry.name, entry.len);
        done += len;
        vf->offset = (size_t)entry.next;
    }
    mutex_unlock(&sb->lock);
    return done ? (int)done : rc;
}

#ifdef A20_KERNEL_BUILD
static int flush_nodes(btrfs_sb_t *sb, uint64_t tree, bool invalidate)
{
    mutex_lock(&sb->lock);
    size_t count = 0;
    for (btrfs_node_t *p = sb->nodes; p; p = p->next)
        if (!tree || p->tree == tree) count++;
    if (!count) { mutex_unlock(&sb->lock); return 0; }
    vnode_t **nodes = kcalloc(count, sizeof(*nodes));
    if (!nodes) {
        mutex_unlock(&sb->lock);
        return -ENOMEM;
    }
    size_t n = 0;
    for (btrfs_node_t *p = sb->nodes; p; p = p->next)
        if ((!tree || p->tree == tree) && vnode_get_unless_zero(&p->vn)) nodes[n++] = &p->vn;
    mutex_unlock(&sb->lock);
    int rc = 0;
    for (size_t i = 0; i < n; i++) {
        if (!rc) {
            mm_sync_shared_dirty_for_vnode(nodes[i]);
            rc = page_cache_writeback_vnode(nodes[i], NULL, NULL);
            if (!rc && invalidate) page_cache_invalidate(nodes[i]);
        }
        vnode_put(nodes[i]);
    }
    kfree(nodes);
    return rc;
}

static int tree_search(btrfs_sb_t *sb, uint64_t ino, void *arg, bool v2)
{
    struct { btrfs_search_key_t key; uint64_t size; } request;
    size_t header = v2 ? sizeof(request) : sizeof(request.key);
    if (copy_from_user(&request, arg, header) < 0) return -EFAULT;
    /* Partial pages are legal. One maximum-size tree item must always fit. */
    size_t capacity = v2 ? MIN(request.size, 65536ull + 32) : 4096 - header;
    uint8_t *data = kmalloc(capacity ? capacity : 1);
    if (!data) return -ENOMEM;
    size_t used = 0;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_search(sb->volume, ino, &request.key, data, capacity, &used, v2);
    mutex_unlock(&sb->lock);
    if (!rc && (copy_to_user(arg, &request.key, sizeof(request.key)) < 0 ||
                (used && copy_to_user((uint8_t *)arg + header, data, used) < 0)))
        rc = -EFAULT;
    if (rc == -EOVERFLOW && v2) {
        uint64_t needed = used;
        if (copy_to_user((uint8_t *)arg + sizeof(request.key), &needed, sizeof(needed)) < 0)
            rc = -EFAULT;
    }
    kfree(data);
    return rc;
}

static int clone_files_validate(vfile_t *source, vfile_t *dest)
{
    vnode_t *src = source->vnode, *dst = dest->vnode;
    if ((source->flags & O_PATH) || !vfs_should_read(source->flags) ||
        (dest->flags & (O_PATH | O_APPEND)) || !vfs_should_write(dest->flags)) return -EBADF;
    if (!src || src->ops != &vnode_ops || volume_of(src) != volume_of(dst)) return -EXDEV;
    if (src->type == VFS_FT_DIR || dst->type == VFS_FT_DIR) return -EISDIR;
    if (src->type != VFS_FT_REGULAR || dst->type != VFS_FT_REGULAR) return -EINVAL;
    if (dst->fs_readonly || (dst->mnt && (dst->mnt->flags & VFS_MOUNT_RDONLY))) return -EROFS;
    return (dest->seals & F_SEAL_WRITE) ? -EPERM : 0;
}

static int clone_files_commit(vnode_t *src, vnode_t *dst, uint64_t src_off,
                              uint64_t start, uint64_t len, uint64_t old_size,
                              uint64_t end)
{
    int rc = page_cache_writeback_vnode(src, NULL, NULL);
    if (!rc && src != dst) rc = page_cache_writeback_vnode(dst, NULL, NULL);
    if (rc) return rc;
    btrfs_sb_t *sb = volume_of(dst);
    bool drop_privs = !proc_has_cap(proc_current(), CAP_FSETID);
    mutex_lock(&sb->lock);
    rc = a20_btrfs_clone(sb->volume, src->ino, src_off, dst->ino, start,
                         len, now_seconds(), drop_privs);
    if (!rc && len) {
        if (end > old_size) dst->size = end;
        if (drop_privs) dst->mode &= ~(04000u | ((dst->mode & 0010u) ? 02000u : 0u));
    }
    mutex_unlock(&sb->lock);
    if (!rc && len) page_cache_remap_range(dst, MIN(old_size, start), end);
    return rc;
}

static int clone_files(vfile_t *source, vfile_t *dest, const btrfs_clone_range_t *args)
{
    int rc = clone_files_validate(source, dest);
    if (rc < 0) return rc;
    vnode_t *src = source->vnode, *dst = dest->vnode;
    vnode_t *first = (uintptr_t)src < (uintptr_t)dst ? src : dst;
    vnode_t *second = first == src ? dst : src;
    mutex_lock(&first->write_lock);
    if (second != first) mutex_lock(&second->write_lock);
    rc = -EINVAL;
    uint64_t old_size = dst->size;
    if (args->src_offset > src->size) goto out;
    uint64_t available = src->size - args->src_offset;
    uint64_t len = args->length ? args->length : available;
    uint64_t start = args->dest_offset, end;
    if (len > available || __builtin_add_overflow(start, len, &end) || end > __INT64_MAX__)
        goto out;
    if (end > (size_t)-1) { rc = -EFBIG; goto out; }
    if (len && end > old_size) {
        if (dest->seals & F_SEAL_GROW) { rc = -EPERM; goto out; }
        rc = vfs_check_fsize_growth(dst, end);
        if (!rc) rc = quota_check_space(dst, end - old_size);
        if (rc < 0) goto out;
    }
    /* Flush dirty shared mappings before choosing source extent references.
     * Hold faults on both inodes until the replacement range is visible. */
#ifndef CONFIG_NOMMU
    __atomic_fetch_add(&first->file_resize_seq, 1, __ATOMIC_ACQ_REL);
    if (second != first) __atomic_fetch_add(&second->file_resize_seq, 1, __ATOMIC_ACQ_REL);
    if (len) {
        mm_file_remap_range(src, args->src_offset, args->src_offset + len);
        mm_file_remap_range(dst, MIN(old_size, start), end);
    }
#endif
    rc = clone_files_commit(src, dst, args->src_offset, start, len, old_size, end);
#ifndef CONFIG_NOMMU
    __atomic_fetch_add(&first->file_resize_seq, 1, __ATOMIC_RELEASE);
    if (second != first) __atomic_fetch_add(&second->file_resize_seq, 1, __ATOMIC_RELEASE);
#endif
    if (!rc && len) {
        if (end > old_size) quota_account_space(dst, end - old_size);
        vfs_notify_write(dst);
    }
out:
    if (second != first) mutex_unlock(&second->write_lock);
    mutex_unlock(&first->write_lock);
    return rc;
}

static int clone_ioctl(vfile_t *dest, unsigned long req, void *arg)
{
    btrfs_clone_range_t args = {0};
    if (req == BT_CLONE) args.fd = (intptr_t)arg;
    else if (copy_from_user(&args, arg, sizeof(args)) < 0) return -EFAULT;
    if (args.fd < 0 || args.fd > __INT_MAX__) return -EBADF;
    vfile_t *src = fdtable_get_current_file_ref((int)args.fd);
    if (!src) return -EBADF;
    int rc = clone_files(src, dest, &args);
    vfs_put_file(src);
    return rc;
}

static int edit_range(vfile_t *file, uint64_t off, uint64_t len, unsigned mode,
                      const btrfs_encoded_io_t *encoded, const uint8_t *data, size_t size)
{
    vnode_t *vn = file->vnode;
    if (vn->type != VFS_FT_REGULAR) return -EINVAL;
    if (vn->fs_readonly || (vn->mnt && vn->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    if (file->seals & F_SEAL_WRITE) return -EPERM;
    uint64_t end;
    if (__builtin_add_overflow(off, len, &end) || end > __INT64_MAX__ || end > (size_t)-1)
        return -EFBIG;
    mutex_lock(&vn->write_lock);
    uint64_t old = vn->size;
    int rc = 0;
    uint64_t new_size = (mode & 1) ? old : MAX(old, end);
    if (new_size > old) {
        rc = file->seals & F_SEAL_GROW ? -EPERM : vfs_check_fsize_growth(vn, new_size);
        if (!rc) rc = quota_check_space(vn, new_size - old);
    }
    if (rc) goto unlock;
#ifndef CONFIG_NOMMU
    __atomic_fetch_add(&vn->file_resize_seq, 1, __ATOMIC_ACQ_REL);
    mm_file_remap_range(vn, MIN(old, off), end);
#endif
    rc = page_cache_writeback_vnode(vn, NULL, NULL);
    if (!rc) {
        btrfs_sb_t *sb = volume_of(vn);
        bool drop_privs = !proc_has_cap(proc_current(), CAP_FSETID);
        mutex_lock(&sb->lock);
        if (encoded)
            rc = a20_btrfs_encoded_write(sb->volume, vn->ino, off, len, encoded->ram, encoded->within,
                                         encoded->compression, data, size, now_seconds(), drop_privs);
        else
            rc = a20_btrfs_fallocate(sb->volume, vn->ino, mode, off, len, now_seconds(), drop_privs);
        if (!rc) {
            vn->size = new_size;
            if (drop_privs) vn->mode &= ~(04000u | ((vn->mode & 0010u) ? 02000u : 0u));
        }
        mutex_unlock(&sb->lock);
        if (!rc) page_cache_remap_range(vn, MIN(old, off), end);
    }
#ifndef CONFIG_NOMMU
    __atomic_fetch_add(&vn->file_resize_seq, 1, __ATOMIC_RELEASE);
#endif
    if (!rc) {
        if (new_size > old) quota_account_space(vn, new_size - old);
        vfs_notify_write(vn);
        rc = size;
    }
unlock:
    mutex_unlock(&vn->write_lock);
    return rc;
}

int btrfs_fallocate(vfile_t *file, unsigned mode, uint64_t off, uint64_t len)
{
    if (!file->vnode || file->vnode->ops != &vnode_ops) return -EOPNOTSUPP;
    return edit_range(file, off, len, mode, NULL, NULL, 0);
}

static int write_encoded(vfile_t *file, void *arg)
{
    btrfs_encoded_io_t a;
    if (file->flags & (O_PATH | O_APPEND) || !vfs_should_write(file->flags)) return -EBADF;
    if (copy_from_user(&a, arg, sizeof(a)) < 0) return -EFAULT;
    if (!a.count || a.count > 1024 || a.encryption || a.flags || a.offset < 0) return -EINVAL;
    for (size_t i = 0; i < sizeof(a.reserved); i++) if (a.reserved[i]) return -EINVAL;
    struct { uintptr_t base; size_t size; } *vec = kmalloc(a.count * sizeof(*vec));
    if (!vec) return -ENOMEM;
    int rc = -EFAULT;
    uint8_t *data = NULL;
    if (copy_from_user(vec, (void *)a.iov, a.count * sizeof(*vec)) < 0) goto done;
    size_t size = 0;
    for (size_t i = 0; i < a.count; i++) {
        if (vec[i].size > (128u << 10) - size) { rc = -E2BIG; goto done; }
        size += vec[i].size;
    }
    if (!size) { rc = -EINVAL; goto done; }
    if (!(data = kmalloc(size))) { rc = -ENOMEM; goto done; }
    size_t pos = 0;
    for (size_t i = 0; i < a.count; i++) {
        if (vec[i].size && copy_from_user(data + pos, (void *)vec[i].base, vec[i].size) < 0) goto done;
        pos += vec[i].size;
    }
    rc = edit_range(file, a.offset, a.length, 0, &a, data, size);
done:
    kfree(data);
    kfree(vec);
    return rc;
}

static int send_stream(btrfs_sb_t *sb, vnode_t *root, void *arg)
{
    btrfs_send_args_t a;
    if (copy_from_user(&a, arg, sizeof(a)) < 0) return -EFAULT;
    if (a.fd < 0 || a.fd > __INT_MAX__) return -EBADF;
    if (a.count > (size_t)-1 / sizeof(uint64_t)) return -EOVERFLOW;
    vfile_t *file = fdtable_get_current_file_ref(a.fd);
    if (!file) return -EBADF;
    int rc = -EBADF;
    uint64_t *ids = NULL;
    if ((file->flags & O_PATH) || !vfs_should_write(file->flags)) goto done;
    if (a.count) {
        size_t size = a.count * sizeof(*ids);
        ids = kmalloc(size);
        if (!ids) { rc = -ENOMEM; goto done; }
        if (copy_from_user(ids, (void *)(uintptr_t)a.clones, size) < 0) { rc = -EFAULT; goto done; }
    }
    struct btrfs_sender *sender = NULL;
    mutex_lock(&sb->lock);
    rc = a20_btrfs_send_begin(sb->volume, root->ino, a.parent, ids, a.count, a.flags, a.version, &sender);
    mutex_unlock(&sb->lock);
    if (rc < 0) goto done;
    for (;;) {
        const uint8_t *bytes = NULL;
        mutex_lock(&sb->lock);
        int size = a20_btrfs_send_next(sb->volume, sender, &bytes);
        mutex_unlock(&sb->lock);
        if (size <= 0) { rc = size; break; }
        /* The output may be a pipe or a file on this same filesystem. */
        while (size) {
            int n = vfs_kernel_write_file(file, (const char *)bytes, size);
            if (n <= 0 || n > size) { rc = n < 0 ? n : -EIO; goto release; }
            bytes += n;
            size -= n;
        }
    }
release:
    mutex_lock(&sb->lock);
    a20_btrfs_send_drop(sb->volume, sender);
    mutex_unlock(&sb->lock);
done:
    kfree(ids);
    vfs_put_file(file);
    return rc;
}

static block_dev_t *member_path(const char *p, size_t len);

/* The byte cache fills entire pages. Read the final partial page by sector
 * so an odd-sized partition can be checked without reading past its end. */
static int check_partial_tail(block_dev_t *dev)
{
    const uint64_t sectors_per_page = 4096 / BCACHE_BLOCK_SIZE;
    const uint64_t first = dev->capacity - dev->capacity % sectors_per_page;
    static const uint8_t zero[BCACHE_BLOCK_SIZE];
    uint8_t sector[BCACHE_BLOCK_SIZE];
    for (uint64_t lba = first; lba < dev->capacity; lba++) {
        if (dev->read_sector(dev, lba, sector, 1) < 0) return -EIO;
        if (memcmp(sector, zero, sizeof(sector))) return -EEXIST;
    }
    return 0;
}

static void update_mount_device(vnode_t *dir, const char *path)
{
    if (!dir->mnt) return;
    uint64_t irq = mntns_mount_table_lock();
    mount_t *mount = dir->mnt->shared_source ? dir->mnt->shared_source : dir->mnt;
    snprintf(mount->dev, sizeof(mount->dev), "%s", path);
    mntns_mount_table_unlock(irq);
}

static bool is_mount_source(vnode_t *dir, const char *path)
{
    if (!dir->mnt || !*path) return false;
    uint64_t irq = mntns_mount_table_lock();
    mount_t *mount = dir->mnt->shared_source ? dir->mnt->shared_source : dir->mnt;
    bool match = !strcmp(mount->dev, path);
    mntns_mount_table_unlock(irq);
    return match;
}

static bcache_t *source_cache(btrfs_sb_t *sb, const char *path)
{
    block_dev_t *dev = member_path(path, strlen(path));
    for (size_t i = 0; i < sb->num_devices; i++)
        if (sb->devices[i].dev == dev) return sb->members[i].bc;
    return NULL;
}

static void forget_scrub(btrfs_sb_t *sb, const bcache_t *bc)
{
    for (btrfs_scrub_job_t **link = &sb->scrubs; *link; link = &(*link)->next) {
        btrfs_scrub_job_t *job = *link;
        if (job->bc == bc) {
            *link = job->next;
            kfree(job);
            return;
        }
    }
}

/* Caller serializes the engine and the two parallel member arrays. Keep the
 * claim across ambiguous superblock writes until the volume is unmounted. */
static int attach_device(btrfs_sb_t *sb, vnode_t *dir, const char *path,
                         const btrfs_replace_args_t *replace)
{
    size_t len = strlen(path);
    bcache_t *source = NULL;
    if (replace && !replace->start.id) {
        source = source_cache(sb, replace->start.source);
        if (!source) return -ENOENT;
    }
    block_dev_t *dev = member_path(path, len);
    if (!dev) return -ENODEV;
    if (dev->sector_size != BCACHE_BLOCK_SIZE || !dev->write_sector || !dev->flush)
        return -EOPNOTSUPP;
    uint64_t capacity;
    if (__builtin_mul_overflow(dev->capacity, (uint64_t)dev->sector_size, &capacity))
        return -EOVERFLOW;

    uint64_t irq = spin_lock_irqsave(&volumes_lock);
    bool busy = device_claimed_locked(dev);
    if (!busy) sb->pending_device = dev;
    spin_unlock_irqrestore(&volumes_lock, irq);
    if (busy) return -EBUSY;

    size_t count = sb->num_devices, changed = SIZE_MAX;
    btrfs_device_t *devices = kcalloc(count + 1, sizeof(*devices));
    btrfs_member_t *members = kcalloc(count + 1, sizeof(*members));
    bcache_t *bc = NULL;
    bool source_was_primary = false;
    int rc = -ENOMEM, keep = 0;
    if (!devices || !members) goto out;
    if (uxfs_block_device_owned(mount_setup_parent_disk(dev)) || swap_device_owned(dev)) {
        rc = -EBUSY;
        goto out;
    }
    rc = bcache_open(dev, true, &bc);
    if (rc < 0) goto out;
    rc = check_partial_tail(dev);
    if (rc < 0) goto out;
    memcpy(devices, sb->devices, count * sizeof(*devices));
    memcpy(members, sb->members, count * sizeof(*members));
    devices[count].dev = dev;
    memcpy(devices[count].path, path, len + 1);
    members[count] = (btrfs_member_t){.bc = bc, .capacity = capacity};
    if (replace) {
        rc = a20_btrfs_replace_device(sb->volume, replace->start.id, source, &members[count],
            replace->start.avoid != 0, &sb->device_operation, &sb->replace_counters,
            sb->replace_start, now_seconds, &changed, &keep);
        if (changed < count) {
            source_was_primary = is_mount_source(dir, sb->devices[changed].path);
            forget_scrub(sb, sb->members[changed].bc);
            bcache_destroy(sb->members[changed].bc);
            devices[changed] = devices[count];
            members[changed] = members[count];
            keep = 1;
        }
    } else {
        uint8_t uuid[16];
        random_fill(uuid, sizeof(uuid));
        uuid[6] = (uuid[6] & 15) | 0x40;
        uuid[8] = (uuid[8] & 63) | 0x80;
        rc = a20_btrfs_add_device(sb->volume, &members[count], uuid, &keep);
    }
out:
    irq = spin_lock_irqsave(&volumes_lock);
    if (keep) {
        btrfs_device_t *old_devices = sb->devices;
        btrfs_member_t *old_members = sb->members;
        sb->devices = devices;
        sb->members = members;
        sb->num_devices = changed < count ? count : count + 1;
        devices = old_devices;
        members = old_members;
    }
    sb->pending_device = NULL;
    spin_unlock_irqrestore(&volumes_lock, irq);
    if (bc && !keep) bcache_destroy(bc);
    kfree(devices);
    kfree(members);
    // When holes precede the canonical source, filling one does not change
    // the existing mount path. Only update it when replacing that source.
    if (changed < count && source_was_primary) update_mount_device(dir, path);
    return rc;
}

static int remove_device(btrfs_sb_t *sb, vnode_t *dir, uint64_t id, const char *path)
{
    bcache_t *bc = NULL;
    if (!id && strcmp(path, "missing")) {
        bc = source_cache(sb, path);
        if (!bc) return -ENOENT;
    }
    size_t index = SIZE_MAX;
    int rc = a20_btrfs_remove_device(sb->volume, id, bc, &index, &sb->device_operation);
    if (index < sb->num_devices) {
        bool was_primary = is_mount_source(dir, sb->devices[index].path);
        bc = sb->members[index].bc;
        forget_scrub(sb, bc);
        // Stop caching the old device while its claim is still visible.
        bcache_destroy(bc);
        uint64_t irq = spin_lock_irqsave(&volumes_lock);
        size_t tail = sb->num_devices - index - 1;
        memmove(sb->devices + index, sb->devices + index + 1, tail * sizeof(*sb->devices));
        memmove(sb->members + index, sb->members + index + 1, tail * sizeof(*sb->members));
        sb->num_devices--;
        spin_unlock_irqrestore(&volumes_lock, irq);
        if (was_primary) {
            for (size_t i = 0; i < sb->num_devices; i++) {
                if (!sb->devices[i].dev) continue;
                update_mount_device(dir, sb->devices[i].path);
                break;
            }
        }
    }
    return rc;
}

static int replace_ioctl(btrfs_sb_t *sb, vnode_t *dir, void *user)
{
    btrfs_replace_args_t *args = kcalloc(1, sizeof(*args));
    if (!args) return -ENOMEM;
    int rc = -EFAULT;
    if (copy_from_user(args, user, sizeof(*args)) < 0) goto out;
    args->result = BT_REPLACE_OK;
    rc = 0;
    if (args->cmd == BT_REPLACE_START) {
        if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) { rc = -EROFS; goto out; }
        if (args->start.avoid > 1) { rc = -EINVAL; goto out; }
        size_t max = sizeof(sb->devices[0].path);
        if (!memchr(args->start.target, 0, max) ||
            (!args->start.id && !memchr(args->start.source, 0, max))) { rc = -ENAMETOOLONG; goto out; }
        uint64_t start = now_seconds();
        uint64_t irq = spin_lock_irqsave(&volumes_lock);
        uint32_t idle = DEVICE_IDLE;
        if (!__atomic_compare_exchange_n(&sb->device_operation, &idle, DEVICE_REPLACING, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (sb->replacing) args->result = BT_REPLACE_ALREADY_STARTED;
            else if (idle == DEVICE_SCRUBBING) args->result = BT_REPLACE_SCRUB_IN_PROGRESS;
            else rc = 8;
            spin_unlock_irqrestore(&volumes_lock, irq);
            goto reply;
        }
        sb->replacing = true;
        sb->replace_start = start;
        memset(&sb->replace_counters, 0, sizeof(sb->replace_counters));
        spin_unlock_irqrestore(&volumes_lock, irq);
        mutex_lock(&sb->lock);
        rc = attach_device(sb, dir, args->start.target, args);
        irq = spin_lock_irqsave(&volumes_lock);
        a20_btrfs_replace_status(sb->volume, &sb->replace_status);
        sb->replacing = false;
        __atomic_store_n(&sb->device_operation, DEVICE_IDLE, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&volumes_lock, irq);
        mutex_unlock(&sb->lock);
    } else if (args->cmd == BT_REPLACE_STATUS) {
        uint64_t irq = spin_lock_irqsave(&volumes_lock);
        args->status = sb->replace_status;
        if (sb->replacing) {
            args->status = (btrfs_replace_status_t){
                .state = 1, .started = sb->replace_start,
                .progress = __atomic_load_n(&sb->replace_counters.progress, __ATOMIC_RELAXED),
                .read_errors = __atomic_load_n(&sb->replace_counters.read_errors, __ATOMIC_RELAXED),
                .write_errors = __atomic_load_n(&sb->replace_counters.write_errors, __ATOMIC_RELAXED)};
        }
        spin_unlock_irqrestore(&volumes_lock, irq);
    } else if (args->cmd == BT_REPLACE_CANCEL) {
        if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) { rc = -EROFS; goto out; }
        uint32_t active = DEVICE_REPLACING;
        if (!__atomic_compare_exchange_n(&sb->device_operation, &active, DEVICE_CANCEL_REQUESTED, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (active == DEVICE_REPLACE_SUSPENDED &&
                __atomic_compare_exchange_n(&sb->device_operation, &active, DEVICE_PUBLISHING, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                mutex_lock(&sb->lock);
                rc = a20_btrfs_cancel_suspended(sb->volume, now_seconds());
                uint64_t irq = spin_lock_irqsave(&volumes_lock);
                a20_btrfs_replace_status(sb->volume, &sb->replace_status);
                __atomic_store_n(&sb->device_operation, rc ? DEVICE_REPLACE_SUSPENDED : DEVICE_IDLE, __ATOMIC_RELEASE);
                spin_unlock_irqrestore(&volumes_lock, irq);
                mutex_unlock(&sb->lock);
            } else args->result = BT_REPLACE_NOT_STARTED;
        }
    } else { rc = -EINVAL; }
reply:
    if (rc >= 0 && copy_to_user(user, args, sizeof(*args)) < 0) rc = -EFAULT;
out:
    kfree(args);
    return rc;
}

/* A committed extent can still be warm in bcache. Scrub must examine the
 * physical copy, including when looking for a good repair source. */
static int scrub_read_media(bcache_t *bc, uint64_t off, void *data, size_t bytes)
{
    block_dev_t *dev = bc->dev;
    size_t sector = dev->sector_size;
    if (!dev->read_sector || !sector || off % sector || bytes % sector) return -EIO;
    return dev->read_sector(dev, off / sector, data, bytes / sector);
}

static int scrub_cancel_locked(btrfs_sb_t *sb)
{
    if (!sb->active_scrubs || sb->cancel_scrubs) return -ENOTCONN;
    sb->cancel_scrubs = true;
    while (sb->active_scrubs) {
        mutex_unlock(&sb->lock);
        proc_yield();
        mutex_lock(&sb->lock);
    }
    sb->cancel_scrubs = false;
    return 0;
}

static int scrub_prepare_locked(btrfs_sb_t *sb, vnode_t *vn,
                                const btrfs_scrub_args_t *args, bool resume,
                                bcache_t *bc, btrfs_scrub_job_t **job_io,
                                bool *ro_out)
{
    btrfs_scrub_job_t *job = *job_io;
    if ((job && job->state == BT_SCRUB_RUNNING) || sb->cancel_scrubs) return -EINPROGRESS;
    if (resume && (!job || job->state != BT_SCRUB_CANCELED)) return -ENOTCONN;
    bool ro = (resume ? job->flags : args->flags) & BT_SCRUB_READONLY;
    if (!resume) {
        if (args->start > args->end) return -EINVAL;
        if (args->flags & ~((uint64_t)BT_SCRUB_READONLY)) return -EOPNOTSUPP;
    }
    if (!ro && vn->mnt && (vn->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    if (sb->active_scrubs && !ro && sb->scrub_previous_operation != DEVICE_IDLE) return -EBUSY;
    if (!sb->active_scrubs) {
        uint32_t previous = __atomic_load_n(&sb->device_operation, __ATOMIC_ACQUIRE);
        if (previous != DEVICE_IDLE && (!ro || previous != DEVICE_BALANCE_PAUSED)) return -EBUSY;
        if (!__atomic_compare_exchange_n(&sb->device_operation, &previous, DEVICE_SCRUBBING, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return -EBUSY;
        sb->scrub_previous_operation = previous;
    }
    if (!job) {
        job = kcalloc(1, sizeof(*job));
        if (!job) {
            if (!sb->active_scrubs)
                __atomic_store_n(&sb->device_operation, sb->scrub_previous_operation, __ATOMIC_RELEASE);
            return -ENOMEM;
        }
        job->id = args->devid;
        job->bc = bc;
        job->next = sb->scrubs;
        sb->scrubs = job;
        *job_io = job;
    }
    *ro_out = ro;
    return 0;
}

static int scrub_ioctl(btrfs_sb_t *sb, vnode_t *vn, unsigned long req, void *user)
{
    if (req == BT_SCRUB_CANCEL) {
        mutex_lock(&sb->lock);
        int rc = scrub_cancel_locked(sb);
        mutex_unlock(&sb->lock);
        return rc;
    }
    btrfs_scrub_args_t *args = kcalloc(1, sizeof(*args));
    if (!args) return -ENOMEM;
    if (copy_from_user(args, user, offsetof(btrfs_scrub_args_t, progress)) < 0) {
        kfree(args);
        return -EFAULT;
    }
    int rc = 0;
    bool report = false, resume = req == A20_SCRUB_RESUME, ro = false;
    mutex_lock(&sb->lock);
    bcache_t *bc = a20_btrfs_scrub_cache(sb->volume, args->devid);
    btrfs_scrub_job_t *job = sb->scrubs;
    if (!bc) { rc = -ENODEV; goto out; }
    while (job && job->id != args->devid) job = job->next;
    if (req == BT_SCRUB_PROGRESS || req == A20_SCRUB_STATUS) {
        if (!job || (req == BT_SCRUB_PROGRESS && job->state != BT_SCRUB_RUNNING)) rc = -ENOTCONN;
        else report = true;
        goto out;
    }
    rc = scrub_prepare_locked(sb, vn, args, resume, bc, &job, &ro);
    if (rc < 0) goto out;
    if (!resume) {
        memset(&job->progress, 0, sizeof(job->progress));
        job->start = args->start;
        job->end = args->end;
        job->flags = args->flags;
        job->progress.last_physical = job->start;
    }
    job->state = BT_SCRUB_RUNNING;
    sb->active_scrubs++;
    bool first = !resume;
    do {
        rc = a20_btrfs_scrub_step(sb->volume, job->id, job->progress.last_physical, job->end,
                                  ro, first, scrub_read_media, &job->progress);
        first = false;
        if (rc <= 0) break;
        mutex_unlock(&sb->lock);
        proc_yield();
        mutex_lock(&sb->lock);
        if (sb->cancel_scrubs) rc = -ECANCELED;
    } while (rc > 0);
    if (!--sb->active_scrubs)
        __atomic_store_n(&sb->device_operation, sb->scrub_previous_operation, __ATOMIC_RELEASE);
    job->state = rc == -ECANCELED ? BT_SCRUB_CANCELED : rc ? BT_SCRUB_FAILED : BT_SCRUB_FINISHED;
    report = true;
out:
    if (report) {
        args->start = job->start;
        args->end = job->end;
        args->flags = job->flags;
        args->progress = job->progress;
        if (req == A20_SCRUB_STATUS) args->state = job->state;
    }
    mutex_unlock(&sb->lock);
    if (report && copy_to_user(user, args, sizeof(*args)) < 0) rc = -EFAULT;
    kfree(args);
    return rc;
}

/* Foreground balance drops the volume lock after each durable group.
 * An epoch keeps a stopped caller from stepping a later resume request. */
static int balance_ioctl(btrfs_sb_t *sb, vnode_t *dir, unsigned long req, void *user)
{
    if (req != BT_BALANCE_STATUS && dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY))
        return -EROFS;
    if (req == BT_BALANCE_CTL) {
        uintptr_t cmd = (uintptr_t)user;
        if (cmd != 1 && cmd != 2) return -EINVAL;
        mutex_lock(&sb->lock);
        uint32_t op = __atomic_load_n(&sb->device_operation, __ATOMIC_ACQUIRE);
        int rc = -ENOTCONN;
        if (op == DEVICE_BALANCING || op == DEVICE_BALANCE_PAUSED) {
            if (cmd == 1 && op == DEVICE_BALANCE_PAUSED) rc = -ENOTCONN;
            else rc = a20_btrfs_balance_stop(sb->volume, cmd == 1);
            if (!rc) {
                sb->balance_epoch++;
                __atomic_store_n(&sb->device_operation, cmd == 1 ? DEVICE_BALANCE_PAUSED : DEVICE_IDLE, __ATOMIC_RELEASE);
            }
        }
        mutex_unlock(&sb->lock);
        return rc;
    }
    btrfs_balance_args_t *args = kcalloc(1, sizeof(*args));
    if (!args) return -ENOMEM;
    int rc = 0;
    if (req == BT_BALANCE_V2 && copy_from_user(args, user, sizeof(*args)) < 0) {
        rc = -EFAULT;
        goto out;
    }
    if (req == BT_BALANCE) args->flags = 7;
    mutex_lock(&sb->lock);
    if (req == BT_BALANCE_STATUS) {
        rc = a20_btrfs_balance_status(sb->volume, args);
        goto unlock;
    }
    uint32_t previous = a20_btrfs_balance_pending(sb->volume) ? DEVICE_BALANCE_PAUSED : DEVICE_IDLE;
    uint32_t expected = previous;
    if (!__atomic_compare_exchange_n(&sb->device_operation, &expected, DEVICE_BALANCING,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        rc = expected == DEVICE_BALANCING ? -EINPROGRESS : 8;
        goto unlock;
    }
    rc = a20_btrfs_balance_start(sb->volume, args);
    if (rc) {
        __atomic_store_n(&sb->device_operation, previous, __ATOMIC_RELEASE);
        goto unlock;
    }
    uint64_t epoch = ++sb->balance_epoch;
    for (;;) {
        rc = a20_btrfs_balance_step(sb->volume, &sb->device_operation, args);
        if (rc <= 0) break;
        mutex_unlock(&sb->lock);
        proc_yield();
        mutex_lock(&sb->lock);
        if (epoch != sb->balance_epoch) {
            args->state = 0;
            rc = -ECANCELED;
            goto unlock;
        }
    }
    if (a20_btrfs_balance_pending(sb->volume)) {
        a20_btrfs_balance_stop(sb->volume, true);
        __atomic_store_n(&sb->device_operation, DEVICE_BALANCE_PAUSED, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&sb->device_operation, DEVICE_IDLE, __ATOMIC_RELEASE);
    }
unlock:
    mutex_unlock(&sb->lock);
    if ((!rc || rc == -ECANCELED) && req != BT_BALANCE &&
        copy_to_user(user, args, sizeof(*args)) < 0) rc = -EFAULT;
out:
    kfree(args);
    return rc;
}

static int enable_verity(vfile_t *vf, void *arg)
{
    a20_verity_enable_t a;
    if (copy_from_user(&a, arg, sizeof(a)) < 0) return -EFAULT;
    if (a.version != 1 || a.reserved1 || !a.block_size || a.block_size > PAGE_SIZE ||
        (a.block_size & (a.block_size - 1))) return -EINVAL;
    for (size_t i = 0; i < ARRAY_SIZE(a.reserved2); i++) if (a.reserved2[i]) return -EINVAL;
    if (a.salt_size > 32 || a.sig_size > 16128) return -EMSGSIZE;
    vnode_t *vn = vf->vnode;
    if (!vfs_should_read(vf->flags)) return -EBADF;
    if (vn->type == VFS_FT_DIR) return -EISDIR;
    if (vn->type != VFS_FT_REGULAR) return -EINVAL;
    int rc = vfs_vnode_permission(vn, W_OK);
    if (rc) return rc;
    uint8_t salt[32], *sig = a.sig_size ? kmalloc(a.sig_size) : NULL;
    if (a.sig_size && !sig) return -ENOMEM;
    if ((a.salt_size && (a.salt_ptr > (uintptr_t)-1 ||
                         copy_from_user(salt, (void *)(uintptr_t)a.salt_ptr, a.salt_size) < 0)) ||
        (a.sig_size && (a.sig_ptr > (uintptr_t)-1 ||
                        copy_from_user(sig, (void *)(uintptr_t)a.sig_ptr, a.sig_size) < 0))) {
        kfree(sig);
        return -EFAULT;
    }
    btrfs_node_t *node = (btrfs_node_t *)vn;
    btrfs_sb_t *sb = node->sb;
    mutex_lock(&vn->write_lock);
    mutex_lock(&sb->lock);
    if (vn->fs_readonly || sb->freezing_tree == node->tree) rc = -EROFS;
    else if (vn->fs_verity) rc = -EEXIST;
    else if (node->writers) rc = -ETXTBSY;
    else node->enabling_verity = true;
    mutex_unlock(&sb->lock);
    if (!rc) {
#ifndef CONFIG_NOMMU
        __atomic_fetch_add(&vn->file_resize_seq, 1, __ATOMIC_ACQ_REL);
        mm_file_remap_range(vn, 0, vn->size);
#endif
        rc = page_cache_writeback_vnode(vn, NULL, NULL);
        mutex_lock(&sb->lock);
        if (!rc) rc = a20_btrfs_verity_enable(sb->volume, vn->ino, a.algorithm, a.block_size,
                                              salt, a.salt_size, sig, a.sig_size);
        if (!rc) __atomic_store_n(&vn->fs_verity, true, __ATOMIC_RELEASE);
        node->enabling_verity = false;
        mutex_unlock(&sb->lock);
        if (!rc) page_cache_remap_range(vn, 0, vn->size);
#ifndef CONFIG_NOMMU
        __atomic_fetch_add(&vn->file_resize_seq, 1, __ATOMIC_RELEASE);
#endif
    }
    mutex_unlock(&vn->write_lock);
    kfree(sig);
    return rc;
}

static int verity_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    vnode_t *vn = vf->vnode;
    btrfs_sb_t *sb = volume_of(vn);
    if (req == A20_FS_IOC_ENABLE_VERITY) return enable_verity(vf, arg);
    if (req == A20_FS_IOC_MEASURE_VERITY) {
        a20_verity_digest_t header;
        uint8_t digest[64];
        if (copy_from_user(&header, arg, sizeof(header)) < 0) return -EFAULT;
        mutex_lock(&sb->lock);
        int rc = a20_btrfs_verity_measure(sb->volume, vn->ino, &header.algorithm, &header.size, digest);
        mutex_unlock(&sb->lock);
        if (rc) return rc;
        return (copy_to_user(arg, &header, sizeof(header)) < 0 ||
                copy_to_user((char *)arg + sizeof(header), digest, header.size) < 0) ? -EFAULT : 0;
    }
    if (!vfs_should_read(vf->flags)) return -EBADF;
    a20_verity_metadata_t a;
    if (copy_from_user(&a, arg, sizeof(a)) < 0) return -EFAULT;
    if (a.reserved || a.length > UINT64_MAX - a.offset) return -EINVAL;
    size_t len = MIN(a.length, (uint64_t)__INT_MAX__);
    if (a.buf_ptr > (uintptr_t)-1 || len > (uintptr_t)-1 - a.buf_ptr) return -EFAULT;
    size_t chunk = MIN(len, (size_t)PAGE_SIZE);
    uint8_t *buf = chunk ? kmalloc(chunk) : NULL;
    if (chunk && !buf) return -ENOMEM;
    size_t done = 0;
    int rc;
    do {
        size_t n = MIN(len - done, chunk);
        mutex_lock(&sb->lock);
        rc = a20_btrfs_verity_metadata(sb->volume, vn->ino, a.type, a.offset + done, buf, n);
        mutex_unlock(&sb->lock);
        if (rc <= 0) break;
        if (copy_to_user((void *)(uintptr_t)(a.buf_ptr + done), buf, rc) < 0) { rc = -EFAULT; break; }
        done += rc;
        if ((size_t)rc < n) break;
    } while (done < len);
    kfree(buf);
    return done ? (int)done : rc;
}

static int ioctl_space_info(btrfs_sb_t *sb, void *arg)
{
    btrfs_space_args_t header;
    if (copy_from_user(&header, arg, sizeof(header)) < 0) return -EFAULT;
    const size_t limit = PAGE_SIZE / sizeof(btrfs_space_info_t);
    size_t slots = header.slots < limit ? (size_t)header.slots : limit;
    btrfs_space_info_t *rows = slots ? kcalloc(slots, sizeof(*rows)) : NULL;
    if (slots && !rows) return -ENOMEM;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_space_info(sb->volume, rows, slots, &header.count);
    mutex_unlock(&sb->lock);
    if (!rc && slots && copy_to_user((char *)arg + sizeof(header), rows, header.count * sizeof(*rows)) < 0)
        rc = -EFAULT;
    if (!rc && copy_to_user(arg, &header, sizeof(header)) < 0) rc = -EFAULT;
    kfree(rows);
    return rc;
}

static int ioctl_dev_info(btrfs_sb_t *sb, void *arg)
{
    btrfs_dev_info_t *info = kcalloc(1, sizeof(*info));
    if (!info) return -ENOMEM;
    int rc = -EFAULT;
    if (copy_from_user(info, arg, offsetof(btrfs_dev_info_t, used)) >= 0) {
        size_t index;
        mutex_lock(&sb->lock);
        rc = a20_btrfs_dev_info(sb->volume, info, &index);
        if (!rc && index < sb->num_devices)
            strncpy(info->path, sb->devices[index].path, sizeof(info->path) - 1);
        mutex_unlock(&sb->lock);
        if (!rc && copy_to_user(arg, info, sizeof(*info)) < 0) rc = -EFAULT;
    }
    kfree(info);
    return rc;
}

static int ioctl_fs_or_features(btrfs_sb_t *sb, unsigned long req, void *arg)
{
    uint64_t flags = 0, out[128] = {0};
    if (req == BT_FS_INFO && copy_from_user(&flags, (uint8_t *)arg + 48, sizeof(flags)) < 0)
        return -EFAULT;
    mutex_lock(&sb->lock);
    int rc = req == BT_FS_INFO ? a20_btrfs_fs_info(sb->volume, flags, out) :
                                 a20_btrfs_features(sb->volume, out);
    mutex_unlock(&sb->lock);
    if (rc < 0) return rc;
    return copy_to_user(arg, out, req == BT_FS_INFO ? sizeof(out) : 24) < 0 ? -EFAULT : 0;
}

static int ioctl_root_info(btrfs_sb_t *sb, vnode_t *dir, unsigned long req, void *arg)
{
    btrfs_root_info_t info = {0};
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_root_info(sb->volume, dir->ino, &info, req == BT_GETFLAGS);
    mutex_unlock(&sb->lock);
    if (rc < 0) return rc;
    if (req == BT_GETFLAGS) {
        uint64_t flags = (info.flags & 1) << 1;
        return copy_to_user(arg, &flags, sizeof(flags)) < 0 ? -EFAULT : 0;
    }
    return copy_to_user(arg, &info, sizeof(info)) < 0 ? -EFAULT : 0;
}

static int ioctl_receive_fileattr(btrfs_sb_t *sb, vnode_t *dir, task_t *task, void *arg)
{
    if (!userns_capable(task, userns_init_ns(), CAP_SYS_ADMIN)) return -EPERM;
    if (dir->fs_readonly || (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY))) return -EROFS;
    uint64_t flags;
    if (copy_from_user(&flags, arg, sizeof(flags)) < 0) return -EFAULT;
    mutex_lock(&dir->write_lock);
    int rc = dir->type == VFS_FT_REGULAR ? page_cache_writeback_vnode(dir, NULL, NULL) : 0;
    mutex_lock(&sb->lock);
    if (!rc && sb->freezing_tree == ((btrfs_node_t *)dir)->tree) rc = -EROFS;
    if (!rc) rc = a20_btrfs_receive_fileattr(sb->volume, dir->ino, flags,
                                             proc_has_cap(task, CAP_LINUX_IMMUTABLE), now_seconds());
    mutex_unlock(&sb->lock);
    mutex_unlock(&dir->write_lock);
    return rc;
}

static int ioctl_device_op(btrfs_sb_t *sb, vnode_t *dir, task_t *task, unsigned long req, void *arg)
{
    if (!userns_capable(task, userns_init_ns(), CAP_SYS_ADMIN)) return -EPERM;
    if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    uint64_t id = 0, flags = 0;
    size_t offset = offsetof(btrfs_vol_args_t, name);
    if (req == BT_RM_DEV_V2) {
        offset = offsetof(btrfs_vol_args_v2_t, name);
        if (copy_from_user(&flags, (char *)arg + offsetof(btrfs_vol_args_v2_t, flags), sizeof(flags)) < 0)
            return -EFAULT;
        if (flags & ~((uint64_t)BT_DEVICE_SPEC_BY_ID)) return -EOPNOTSUPP;
    }
    char path[sizeof(sb->devices[0].path)] = {0};
    const char *name = (const char *)arg + offset;
    if (flags & BT_DEVICE_SPEC_BY_ID) {
        if (copy_from_user(&id, name, sizeof(id)) < 0) return -EFAULT;
        if (!id) return -ENOENT;
    } else {
        long len = user_strnlen(name, sizeof(path));
        if (len < 0) return len;
        if ((size_t)len >= sizeof(path)) return -ENAMETOOLONG;
        if (copy_from_user(path, name, len + 1) < 0) return -EFAULT;
        if (path[len] || strlen(path) != (size_t)len) return -EINVAL;
    }
    if (req != BT_ADD_DEV && !id && !strcmp(path, "cancel")) {
        uint32_t active = DEVICE_EVACUATING;
        return __atomic_compare_exchange_n(&sb->device_operation, &active, DEVICE_CANCEL_REQUESTED, false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : -ENOTCONN;
    }
    uint32_t idle = DEVICE_IDLE, op = req == BT_ADD_DEV ? DEVICE_ADDING : DEVICE_EVACUATING;
    if (!__atomic_compare_exchange_n(&sb->device_operation, &idle, op, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 8; /* BTRFS_ERROR_DEV_EXCL_RUN_IN_PROGRESS */
    mutex_lock(&sb->lock);
    int rc = req == BT_ADD_DEV ? attach_device(sb, dir, path, NULL) : remove_device(sb, dir, id, path);
    __atomic_store_n(&sb->device_operation, DEVICE_IDLE, __ATOMIC_RELEASE);
    mutex_unlock(&sb->lock);
    return rc;
}

static int ioctl_file_flags(btrfs_sb_t *sb, vnode_t *dir, task_t *task, bool set, void *arg)
{
    if (set && dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    uint32_t flags = 0;
    if (set && !vfs_current_owns(dir) && !proc_has_cap(task, CAP_FOWNER)) return -EPERM;
    if (set && copy_from_user(&flags, arg, sizeof(flags)) < 0) return -EFAULT;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_file_flags(sb->volume, dir->ino, &flags, set,
                                  proc_has_cap(task, CAP_LINUX_IMMUTABLE), now_seconds());
    mutex_unlock(&sb->lock);
    if (!rc && !set && copy_to_user(arg, &flags, sizeof(flags)) < 0) return -EFAULT;
    return rc;
}

static int ioctl_set_received(btrfs_sb_t *sb, vnode_t *dir, task_t *task, void *arg)
{
    if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    if (!proc_has_cap(task, CAP_SYS_ADMIN)) return -EPERM;
    btrfs_received_t a;
    if (copy_from_user(&a, arg, sizeof(a)) < 0) return -EFAULT;
    uint64_t now[2];
    timekeeping_get_realtime(now);
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_receive_info(sb->volume, dir->ino, &a, now[0], now[1]);
    mutex_unlock(&sb->lock);
    if (!rc && copy_to_user(arg, &a, sizeof(a)) < 0) rc = -EFAULT;
    return rc;
}

static int ioctl_set_root_flags(btrfs_sb_t *sb, vnode_t *dir, task_t *task, void *arg)
{
    if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    if (!vfs_current_owns(dir) && !proc_has_cap(task, CAP_SYS_ADMIN)) return -EPERM;
    uint64_t flags;
    if (copy_from_user(&flags, arg, sizeof(flags)) < 0) return -EFAULT;
    if (flags & ~2ull) return -EOPNOTSUPP;
    uint64_t tree = ((btrfs_node_t *)dir)->tree;
    mutex_lock(&sb->lock);
    if (sb->freezing_tree) { mutex_unlock(&sb->lock); return -EBUSY; }
    int rc = 0;
    if (flags) {
        for (btrfs_node_t *p = sb->nodes; p; p = p->next)
            if (p->tree == tree && (p->enabling_verity || p->writers ||
                (__atomic_load_n(&p->vn.shared_file_maps, __ATOMIC_ACQUIRE) &&
                 __atomic_load_n(&p->vn.shared_file_write_seen, __ATOMIC_ACQUIRE)))) {
                mutex_unlock(&sb->lock);
                return -EBUSY;
            }
        sb->freezing_tree = tree;
        mutex_unlock(&sb->lock);
        rc = flush_nodes(sb, tree, false);
        mutex_lock(&sb->lock);
        sb->freezing_tree = 0;
    }
    if (!rc) rc = a20_btrfs_set_root_flags(sb->volume, dir->ino, flags, now_seconds());
    if (!rc)
        for (btrfs_node_t *p = sb->nodes; p; p = p->next)
            if (p->tree == tree) p->vn.fs_readonly = !!flags;
    mutex_unlock(&sb->lock);
    return rc;
}

static int ioctl_quota(btrfs_sb_t *sb, vnode_t *dir, task_t *task, unsigned long req, void *arg)
{
    if (!proc_has_cap(task, CAP_SYS_ADMIN)) return -EPERM;
    uint64_t args[8] = {0};
    size_t bytes = (req >> 16) & 0x3fff;
    if (req == BT_RESCAN_STATUS || req == BT_RESCAN_WAIT) {
        mutex_lock(&sb->lock);
        mutex_unlock(&sb->lock);
        return (req == BT_RESCAN_STATUS && copy_to_user(arg, args, bytes) < 0) ? -EFAULT : 0;
    }
    if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    if (copy_from_user(args, arg, bytes) < 0) return -EFAULT;
    mutex_lock(&sb->lock);
    int rc = a20_btrfs_quota(sb->volume, dir->ino, req & 255, args, bytes / sizeof(uint64_t));
    mutex_unlock(&sb->lock);
    if (!rc && req == BT_QUOTA_CTL) {
        args[1] = 0;
        if (copy_to_user(arg, args, bytes) < 0) rc = -EFAULT;
    }
    return rc;
}

static int subvol_copy_name(const char *user_name, char name[256], long *len_out)
{
    long len = user_strnlen(user_name, 256);
    if (len < 0) return (int)len;
    if ((size_t)len >= 256) return -ENAMETOOLONG;
    if (copy_from_user(name, user_name, len + 1) < 0) return -EFAULT;
    if (!len || name[len] || strlen(name) != (size_t)len || strchr(name, '/') ||
        !strcmp(name, ".") || !strcmp(name, "..")) return -EINVAL;
    *len_out = len;
    return 0;
}

static int subvol_open_source(btrfs_sb_t *sb, task_t *task, int64_t fd,
                              vfile_t **src_out, uint64_t *handle_out)
{
    if (fd < 0 || fd > __INT_MAX__) return -EBADF;
    vfile_t *source = fdtable_get_current_file_ref((int)fd);
    if (!source) return -EBADF;
    *src_out = source;
    vnode_t *vn = source->vnode;
    if (!vn || vn->ops != &vnode_ops || volume_of(vn) != sb) return -EXDEV;
    if (vn->type != VFS_FT_DIR) return -ENOTDIR;
    if (!vfs_current_owns(vn) && !proc_has_cap(task, CAP_SYS_ADMIN)) return -EPERM;
    *handle_out = vn->ino;
    return flush_nodes(sb, ((btrfs_node_t *)vn)->tree, false);
}

static int subvol_copy_inherit(const uint64_t unused[4], uint64_t **inherit_out, size_t *words_out)
{
    uint64_t size = unused[0];
    if (size < sizeof(btrfs_qgroup_inherit_t) || size > PAGE_SIZE || size % sizeof(uint64_t))
        return -EINVAL;
    if (unused[1] > (uintptr_t)-1) return -EFAULT;
    uint64_t *buf = kmalloc(size);
    if (!buf) return -ENOMEM;
    if (copy_from_user(buf, (void *)(uintptr_t)unused[1], size) < 0) {
        kfree(buf);
        return -EFAULT;
    }
    *inherit_out = buf;
    *words_out = size / sizeof(uint64_t);
    return 0;
}

static int subvol_commit_locked(btrfs_sb_t *sb, vnode_t *dir, task_t *task,
                                const char *name, long len, bool snap,
                                bool destroy, uint64_t flags,
                                uint64_t source_handle, const uint64_t *inherit,
                                size_t inherit_words)
{
    uint8_t uuid[16];
    if (!destroy) {
        random_fill(uuid, sizeof(uuid));
        uuid[6] = (uuid[6] & 15) | 0x40;
        uuid[8] = (uuid[8] & 63) | 0x80;
    }
    int rc;
    mutex_lock(&sb->lock);
    if (destroy) {
        uint64_t target;
        rc = a20_btrfs_lookup(sb->volume, dir->ino, name, len, &target);
        if (!rc && find_node(sb, target)) rc = -EBUSY;
        if (!rc) rc = a20_btrfs_destroy_root(sb->volume, dir->ino, name, len, now_seconds());
        if (!rc) dir->size -= 2 * len;
    } else {
        rc = a20_btrfs_make_root(sb->volume, dir->ino, name, len, source_handle, snap,
            !!(flags & 2), uuid, task->cred.fsuid, task->cred.fsgid,
            0777 & ~task->fs.umask, now_seconds(), inherit, inherit_words);
        if (!rc) dir->size += 2 * len;
    }
    mutex_unlock(&sb->lock);
    if (!rc) vfs_dcache_invalidate(dir, name);
    return rc;
}

static int ioctl_subvol_op(btrfs_sb_t *sb, vnode_t *dir, task_t *task, unsigned long req, void *arg)
{
    bool snap = req == BT_SNAP_CREATE || req == BT_SNAP_CREATE2;
    bool destroy = req == BT_SNAP_DESTROY || req == BT_SNAP_DESTROY2;
    if (dir->type != VFS_FT_DIR) return -ENOTDIR;
    int rc = vfs_vnode_permission(dir, W_OK | X_OK);
    if (rc < 0) return rc;
    if (destroy && !proc_has_cap(task, CAP_SYS_ADMIN)) return -EPERM;

    struct { int64_t fd; uint64_t transid, flags, unused[4]; } header = {0};
    bool v2 = req == BT_SNAP_CREATE2 || req == BT_VOL_CREATE2 || req == BT_SNAP_DESTROY2;
    size_t offset = v2 ? sizeof(header) : sizeof(header.fd);
    if (copy_from_user(&header, arg, offset) < 0) return -EFAULT;
    if (header.flags & ~(destroy ? 0ull : (2ull | BT_QGROUP_INHERIT))) return -EOPNOTSUPP;
    if (dir->mnt && (dir->mnt->flags & VFS_MOUNT_RDONLY)) return -EROFS;
    char name[256];
    long len = 0;
    rc = subvol_copy_name((const char *)arg + offset, name, &len);
    if (rc < 0) return rc;

    vfile_t *source = NULL;
    uint64_t source_handle = 0;
    uint64_t *inherit = NULL;
    size_t inherit_words = 0;
    if (snap) rc = subvol_open_source(sb, task, header.fd, &source, &source_handle);
    if (destroy && !rc) { vfs_dcache_invalidate_all(); rc = flush_nodes(sb, 0, true); }
    if (!rc && (header.flags & BT_QGROUP_INHERIT))
        rc = subvol_copy_inherit(header.unused, &inherit, &inherit_words);
    if (rc == 0)
        rc = subvol_commit_locked(sb, dir, task, name, len, snap, destroy,
                                  header.flags, source_handle, inherit, inherit_words);
    kfree(inherit);
    if (source) vfs_put_file(source);
    return rc;
}

static int root_ioctl_volume(btrfs_sb_t *sb, vnode_t *dir, task_t *task, unsigned long req, void *arg)
{
    switch (req) {
    case BT_BALANCE: case BT_BALANCE_V2: case BT_BALANCE_CTL: case BT_BALANCE_STATUS:
        return userns_capable(task, userns_init_ns(), CAP_SYS_ADMIN) ? balance_ioctl(sb, dir, req, arg) : -EPERM;
    case BT_SCRUB: case BT_SCRUB_CANCEL: case BT_SCRUB_PROGRESS:
    case A20_SCRUB_STATUS: case A20_SCRUB_RESUME:
        return userns_capable(task, userns_init_ns(), CAP_SYS_ADMIN) ? scrub_ioctl(sb, dir, req, arg) : -EPERM;
    case BT_DEV_REPLACE:
        return userns_capable(task, userns_init_ns(), CAP_SYS_ADMIN) ? replace_ioctl(sb, dir, arg) : -EPERM;
    case BT_ADD_DEV: case BT_RM_DEV: case BT_RM_DEV_V2:
        return ioctl_device_op(sb, dir, task, req, arg);
    case BT_QUOTA_CTL: case BT_QGROUP_ASSIGN: case BT_QGROUP_CREATE:
    case BT_QGROUP_LIMIT: case BT_QUOTA_RESCAN: case BT_RESCAN_STATUS: case BT_RESCAN_WAIT:
        return ioctl_quota(sb, dir, task, req, arg);
    default:
        return -ENOTTY;
    }
}

static int root_ioctl_admin(btrfs_sb_t *sb, vfile_t *vf, task_t *task, unsigned long req, void *arg)
{
    vnode_t *dir = vf->vnode;
    switch (req) {
    case A20_BTRFS_RECEIVE_FILEATTR: return ioctl_receive_fileattr(sb, dir, task, arg);
    case BT_FS_GETFLAGS: case BT_FS_SETFLAGS:
        return ioctl_file_flags(sb, dir, task, req == BT_FS_SETFLAGS, arg);
    case BT_ENCODED_WRITE:
        return proc_has_cap(task, CAP_SYS_ADMIN) ? write_encoded(vf, arg) : -EPERM;
    case BT_SEND:
        return proc_has_cap(task, CAP_SYS_ADMIN) ? send_stream(sb, dir, arg) : -EPERM;
    case BT_SET_RECEIVED: return ioctl_set_received(sb, dir, task, arg);
    case BT_SETFLAGS: return ioctl_set_root_flags(sb, dir, task, arg);
    case BT_TREE_SEARCH: case BT_TREE_SEARCH2:
        return proc_has_cap(task, CAP_SYS_ADMIN) ? tree_search(sb, dir->ino, arg, req == BT_TREE_SEARCH2) : -EPERM;
    case BT_DEFAULT: {
        uint64_t id;
        if (!proc_has_cap(task, CAP_SYS_ADMIN)) return -EPERM;
        if (copy_from_user(&id, arg, sizeof(id)) < 0) return -EFAULT;
        mutex_lock(&sb->lock);
        int rc = a20_btrfs_set_default(sb->volume, dir->ino, id);
        mutex_unlock(&sb->lock);
        return rc;
    }
    case BT_SNAP_CREATE: case BT_SNAP_CREATE2:
    case BT_SNAP_DESTROY: case BT_SNAP_DESTROY2:
    case BT_VOL_CREATE: case BT_VOL_CREATE2:
        return ioctl_subvol_op(sb, dir, task, req, arg);
    default:
        return root_ioctl_volume(sb, dir, task, req, arg);
    }
}

/* The Linux v1 and v2 create/destroy structures are both 4 KiB. Only copy
 * the fixed header and a single valid directory component onto the stack. */
static int root_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    vnode_t *dir = vf->vnode;
    btrfs_sb_t *sb = volume_of(dir);
    switch (req) {
    case A20_FS_IOC_ENABLE_VERITY: case A20_FS_IOC_MEASURE_VERITY:
    case A20_FS_IOC_READ_VERITY_METADATA:
        return verity_ioctl(vf, req, arg);
    case BT_CLONE: case BT_CLONE_RANGE:
        return clone_ioctl(vf, req, arg);
    case BT_SPACE_INFO: return ioctl_space_info(sb, arg);
    case BT_DEV_INFO: return ioctl_dev_info(sb, arg);
    case BT_GET_FEATURES: case BT_FS_INFO:
        return ioctl_fs_or_features(sb, req, arg);
    case BT_GETINFO: case BT_GETFLAGS:
        return ioctl_root_info(sb, dir, req, arg);
    default:
        break;
    }
    task_t *task = proc_current();
    return task ? root_ioctl_admin(sb, vf, task, req, arg) : -EPERM;
}
#endif

#ifdef A20_KERNEL_BUILD
static int close_file(vfile_t *vf)
{
    if (vf->vnode->type == VFS_FT_REGULAR && vfs_should_write(vf->flags)) {
        btrfs_node_t *node = (btrfs_node_t *)vf->vnode;
        mutex_lock(&node->sb->lock);
        node->writers--;
        mutex_unlock(&node->sb->lock);
    }
    return 0;
}
#endif

static vfile_ops_t file_ops = {
#ifdef A20_KERNEL_BUILD
    .ioctl = root_ioctl, .close = close_file,
#endif
    .read = read_file, .write = write_file, .lseek = seek_file, .readdir = read_dir,
};

static vfile_t *open_node(vnode_t *vn, int flags)
{
#ifdef A20_KERNEL_BUILD
    if (flags & O_PATH) return vfs_open_path(vn, flags);
    if (vn->type == VFS_FT_FIFO) return fifo_open_vnode(vn, flags);
    if (vn->type == VFS_FT_SPECIAL)
        return devfs_open_special(vn, ((btrfs_node_t *)vn)->rdev, flags);
#else
    if (vn->type == VFS_FT_FIFO || vn->type == VFS_FT_SPECIAL) return NULL;
    int access = flags & O_ACCMODE;
    if ((vn->fs_verity || vn->fs_readonly) &&
        (access == O_WRONLY || access == O_RDWR || (flags & O_TRUNC))) return NULL;
#endif
    vfile_t *vf = vfile_alloc();
    if (!vf) return NULL;
#ifdef A20_KERNEL_BUILD
    if (vn->type == VFS_FT_REGULAR && vfs_should_write(flags)) {
        btrfs_node_t *node = (btrfs_node_t *)vn;
        mutex_lock(&node->sb->lock);
        int err = vn->fs_verity ? -EPERM : node->enabling_verity ? -ETXTBSY :
                  (vn->fs_readonly || node->sb->freezing_tree == node->tree) ? -EROFS : 0;
        if (err) {
            task_t *task = proc_current();
            if (task) task->vfs_open_errno = err;
            mutex_unlock(&node->sb->lock);
            vfile_free(vf);
            return NULL;
        }
        node->writers++;
        mutex_unlock(&node->sb->lock);
    }
#endif
    vf->vnode = vn;
    vnode_get(vn);
    vf->flags = flags;
    vf->ops = &file_ops;
    vfile_ref_init(vf, 1);
    return vf;
}

static vnode_ops_t vnode_ops = {
    .lookup = lookup, .create = create, .mkdir = make_dir,
    .unlink = unlink_node, .rmdir = remove_dir, .rename = rename_node, .readlink = readlink_node,
    .link = link_node, .symlink = symlink_node, .chmod = chmod_node, .chown = chown_node,
    .set_times = times_node, .xattr_get = get_xattr, .xattr_set = set_xattr,
    .xattr_list = list_xattr, .xattr_remove = remove_xattr,
    .stat = stat_node, .statfs = stat_fs, .sync_vnode = sync_node, .readpage = readpage, .writepage = writepage,
    .truncate = truncate_node, .open = open_node, .release = release_node,
    .regular_size_authoritative = true, .mknod = create_node,
};

#ifdef A20_KERNEL_BUILD
static block_dev_t *member_path(const char *p, size_t len)
{
    if (len < 8 || memcmp(p, "/dev/vd", 7) || p[7] < 'a' || p[7] > 'z') return NULL;
    block_dev_t *disk = mount_setup_block_device(p[7] - 'a');
    if (!disk || len == 8) return disk;
    if (p[8] == '0') return NULL;
    unsigned part = 0;
    for (size_t i = 8; i < len; ++i) {
        if (p[i] < '0' || p[i] > '9') return NULL;
        part = part * 10 + p[i] - '0';
        if (part > 4096) return NULL;
    }
    return mount_setup_partition(disk, part);
}
#endif

/* Parse the standard repeatable device= option before the engine opens the
 * bootstrap chunk tree. Keep every member claimed until the last vnode drops. */
static int collect_members(btrfs_sb_t *sb, bcache_t *bc, const char *options,
                           char *engine_opts, bool rw)
{
    size_t count = 1, used = 0;
    for (const char *p = options; *p; p++) if (*p == ',') count++;
    sb->devices = kcalloc(count + 1, sizeof(*sb->devices));
    sb->members = kcalloc(count + 1, sizeof(*sb->members));
    if (!sb->devices || !sb->members) return -ENOMEM;
    sb->devices[0].dev = bc->dev;
    sb->members[0].bc = bc;
    sb->num_devices = 1;
    for (const char *p = options; *p;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len >= 7 && !memcmp(p, "device=", 7)) {
#ifdef A20_KERNEL_BUILD
            block_dev_t *dev = member_path(p + 7, len - 7);
            if (!dev) return -ENODEV;
            size_t i = 0;
            for (; i < sb->num_devices; i++) {
                if (sb->devices[i].dev == dev) break;
                if (mount_setup_devices_overlap(sb->devices[i].dev, dev)) return -EINVAL;
            }
            if (i == sb->num_devices) {
                if (len - 7 >= sizeof(sb->devices[i].path)) return -ENAMETOOLONG;
                sb->devices[i].dev = dev;
                memcpy(sb->devices[i].path, p + 7, len - 7);
                sb->num_devices++;
            }
#else
            return -EOPNOTSUPP;
#endif
        } else {
            if (used) engine_opts[used++] = ',';
            memcpy(engine_opts + used, p, len);
            used += len;
        }
        p += len + (comma != NULL);
    }
    engine_opts[used] = 0;
    for (size_t i = 0; i < sb->num_devices; i++) {
        block_dev_t *dev = sb->devices[i].dev;
        if (dev->sector_size != BCACHE_BLOCK_SIZE || (rw && (!dev->flush || !dev->write_sector)))
            return -EOPNOTSUPP;
        if (__builtin_mul_overflow(dev->capacity, (uint64_t)dev->sector_size,
                                   &sb->members[i].capacity)) return -EOVERFLOW;
    }
    return 0;
}

// A disjoint subset of a mirror can bootstrap the same filesystem. Claim
// its FSID before mount recovery or a returning-device resync can write.
static int claim_fsid(btrfs_sb_t *sb)
{
    uint8_t id[16];
    int rc = a20_btrfs_probe_fsid(sb->members, id);
    if (rc) return rc;
    uint64_t irq = spin_lock_irqsave(&volumes_lock);
    for (btrfs_sb_t *other = volumes; other; other = other->next) {
        if (other->fsid_claimed && !memcmp(other->fsid, id, sizeof(id))) {
            rc = -EBUSY;
            break;
        }
    }
    if (!rc) {
        memcpy(sb->fsid, id, sizeof(id));
        sb->fsid_claimed = true;
    }
    spin_unlock_irqrestore(&volumes_lock, irq);
    return rc;
}

// A Linux replacement target has devid zero until recovery switches it into
// the source slot. Keep cache ownership explicit across reorder and failure.
static int reconcile_members(btrfs_sb_t *sb, size_t active)
{
    bool same = active == sb->num_devices;
    for (size_t i = 0; same && i < active; i++)
        same = a20_btrfs_member_cache(sb->volume, i) == sb->members[i].bc;
    if (same) return 0;
    btrfs_device_t *devices = kcalloc(active + 1, sizeof(*devices));
    btrfs_member_t *members = kcalloc(active + 1, sizeof(*members));
    if (!devices || !members) { kfree(devices); kfree(members); return -ENOMEM; }
    for (size_t i = 0; i < active; i++) {
        bcache_t *bc = a20_btrfs_member_cache(sb->volume, i);
        if (!bc) continue;  // Absent member on a degraded mount.
        size_t j = 0;
        while (j < sb->num_devices && sb->members[j].bc != bc) j++;
        if (j == sb->num_devices) goto invalid;
        devices[i] = sb->devices[j];
        members[i] = sb->members[j];
    }
    size_t count = active;
    for (size_t j = 0; j < sb->num_devices; j++) {
        size_t i = 0;
        while (i < active && members[i].bc != sb->members[j].bc) i++;
        if (i < active) continue;
        if (count != active) goto invalid;
        devices[count] = sb->devices[j];
        members[count++] = sb->members[j];
        if (j == 0) {
            for (i = 0; i < active && !members[i].bc; i++) {}
            if (i == active) goto invalid;
            memcpy(sb->mount_fallback, devices[i].path, sizeof(sb->mount_fallback));
        }
    }
    btrfs_device_t *old_devices = sb->devices;
    btrfs_member_t *old_members = sb->members;
    uint64_t irq = spin_lock_irqsave(&volumes_lock);
    sb->devices = devices;
    sb->members = members;
    sb->num_devices = count;
    spin_unlock_irqrestore(&volumes_lock, irq);
    kfree(old_devices);
    kfree(old_members);
    return 0;
invalid:
    kfree(devices);
    kfree(members);
    return -EIO;
}

const char *btrfs_mount_source(vnode_t *root, const char *requested)
{
    btrfs_sb_t *sb = volume_of(root);
    return sb->mount_fallback[0] ? sb->mount_fallback : requested;
}

int btrfs_mount(bcache_t *bc, int flags, const char *opts, const char *source, vnode_t **root)
{
    if (!bc || !bc->dev) return -ENODEV;
    bool rw = !(flags & VFS_MOUNT_RDONLY);
    btrfs_sb_t *sb = kcalloc(1, sizeof(*sb));
    if (!sb) return -ENOMEM;
    mutex_init(&sb->lock);
    if (!opts) opts = "";
    char *engine_opts = kmalloc(strlen(opts) + 1);
    if (!engine_opts) { free_super(sb); return -ENOMEM; }
    int rc = collect_members(sb, bc, opts, engine_opts, rw);
    if (rc < 0) goto out;
    if (source) strncpy(sb->devices[0].path, source, sizeof(sb->devices[0].path) - 1);
    uint64_t irq = spin_lock_irqsave(&volumes_lock);
    for (size_t i = 0; i < sb->num_devices; i++) {
        if (device_claimed_locked(sb->devices[i].dev)) {
            spin_unlock_irqrestore(&volumes_lock, irq);
            rc = -EBUSY;
            goto out;
        }
    }
    sb->next = volumes;
    volumes = sb;
    spin_unlock_irqrestore(&volumes_lock, irq);
    for (size_t i = 0; i < sb->num_devices; i++) {
#ifdef A20_KERNEL_BUILD
        if (uxfs_block_device_owned(mount_setup_parent_disk(sb->devices[i].dev)) ||
            swap_device_owned(sb->devices[i].dev)) {
            rc = -EBUSY;
            goto unclaim;
        }
        rc = i ? bcache_open(sb->devices[i].dev, true, &sb->members[i].bc) :
                 bcache_claim_exclusive(sb->members[0].bc);
        if (rc < 0) goto unclaim;
#endif
    }
    rc = claim_fsid(sb);
    if (rc) goto unclaim;
    uint64_t ino;
    int mode = rw;
    for (size_t i = 0; i < sb->num_devices; i++) {
        block_dev_t *dev = sb->devices[i].dev;
        if (!dev->flush || !dev->write_sector) mode = -1;  /* physically read-only */
    }
    rc = a20_btrfs_mount_members(sb->members, sb->num_devices, mode, engine_opts, strlen(engine_opts), now_seconds,
                                 &sb->volume, &ino);
    if (!rc) {
#ifdef A20_KERNEL_BUILD
        a20_btrfs_replace_status(sb->volume, &sb->replace_status);
        if (sb->replace_status.state == 1 || sb->replace_status.state == 4) sb->device_operation = DEVICE_REPLACE_SUSPENDED;
        else if (a20_btrfs_balance_pending(sb->volume)) sb->device_operation = DEVICE_BALANCE_PAUSED;
#endif
        size_t active = a20_btrfs_member_count(sb->volume);
        rc = reconcile_members(sb, active);
        btrfs_node_t *node = NULL;
        if (!rc) {
            node = kcalloc(1, sizeof(*node));
            rc = node ? publish_node(sb, ino, NULL, node, root) : -ENOMEM;
        }
        if (!rc) {
            // After a completed writable recovery the old source is reusable.
            // On a read-only mount the pending target stays claimed.
            if (rw && active < sb->num_devices) {
                bcache_destroy(sb->members[active].bc);
                irq = spin_lock_irqsave(&volumes_lock);
                sb->num_devices = active;
                spin_unlock_irqrestore(&volumes_lock, irq);
            }
            kfree(engine_opts);
            return 0;
        }
        kfree(node);
        a20_btrfs_drop(sb->volume);
    }
unclaim:
#ifdef A20_KERNEL_BUILD
    for (size_t i = 0; i < sb->num_devices; i++)
        if (sb->members[i].bc && sb->members[i].bc != bc) bcache_destroy(sb->members[i].bc);
#endif
    unclaim_device(sb);
out:
    kfree(engine_opts);
    free_super(sb);
    return rc;
}

uint64_t btrfs_subvol_id(vnode_t *root)
{
    return ((btrfs_node_t *)root)->tree;
}

int btrfs_unmount(vnode_t *root)
{
#ifdef A20_KERNEL_BUILD
    /* Clean page-cache entries also own vnode references. Release these pins
     * before the next mount claims the device. Never call into the page cache
     * with the volume mutex held: writeback and final put reenter this driver. */
    btrfs_sb_t *sb = volume_of(root);
    int rc = flush_nodes(sb, 0, true);
    if (rc < 0) return rc;
    mutex_lock(&sb->lock);
    if (root->mnt) {
        root->mnt->fs_data = NULL;
        root->mnt->root = NULL;
    }
    for (btrfs_node_t *p = sb->nodes; p; p = p->next) p->vn.mnt = NULL;
    mutex_unlock(&sb->lock);
#endif
    /* Live descriptors and mapped children may outlast a lazy detach. */
    vnode_put(root);
    return 0;
}
