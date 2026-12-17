#include "fs/tty_control.h"
#include "fs/devfs.h"
#include "fs/devnum.h"
#include "fs/readiness.h"
#include "devfs_internal.h"
#include "fs/file.h"
#include "fs/tty.h"
#include "fs/ntsync.h"
#include "mm/mm.h"
#include "core/stat.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/consts.h"
#include "core/defs.h"
#include "core/sync.h"
#include "core/poll.h"
#include "core/timekeeping.h"
#include "drivers/core/protocol.h"
#include "fs/vfs/dcache.h"
#include "proc/proc.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_class.h"
#include "drivers/char/uart.h"
#include "drivers/audio/audio_core.h"
#include "drivers/audio/alsa.h"
#include "drivers/input/evdev.h"
#include "drivers/gpu/framebuffer.h"
#include "drivers/gpu/gpu_core.h"
#include "mm/slab.h"

extern void uart_putc(char c);
extern int  uart_getc(void);


typedef struct devfs_dyn_s devfs_dyn_t;

/* A static discard node gets its birth times once across mount views.
 * Explicit timestamp changes still override these defaults in the VFS. */
static spinlock_t g_devfs_birth_lock = SPINLOCK_INIT;
static uint64_t g_devfs_birth[2];
static bool g_devfs_birth_initialized;

static vnode_ops_t g_devfs_ops;
static int devfs_name_is_static(const char *name);
static vnode_t *devfs_dyn_to_vnode(vnode_t *dir, devfs_dyn_t *d);

typedef struct {
    int kind;
    const char *name;
    uint64_t rdev;
    class_device_t *class_dev;
    int dynamic;
    devfs_dyn_t *dyn;
    /* ALSA class binding: logical card index, backing DEV_CLASS_AUDIO index,
     * and for PCM nodes the PCM device index within that card. */
    unsigned alsa_card;
    unsigned alsa_class_index;
    unsigned alsa_device;
    uint8_t alsa_playback;
    char name_storage[CLASS_DEVICE_NAME_MAX];
} devfs_node_t;

/* Registry of runtime-created (udev) entries.  Entries are keyed by a
 * stable parent token (the static node or the parent dynamic entry), never
 * by vnode, because each lookup mints a fresh vnode for dynamic nodes.
 * Directory and symlink entries retain their existing stable keys.
 * Unlinked sockets release the registry's reference immediately. */
struct devfs_dyn_s {
    devfs_dyn_t *next;
    const void *parent_key;
    refcount_t refs;
    int   kind;
    int   removed;
    uint64_t ino;
    char *name;
    char *target;           /* symlinks only */
    uint32_t mode, uid, gid;
};

static devfs_dyn_t *g_devfs_dyn;
static spinlock_t g_devfs_dyn_lock = SPINLOCK_INIT;
static uint64_t g_devfs_dyn_ino = 0x40000;
/* Live dynamic entries.  udev creates a handful of links per boot and every
 * devfs lookup and readdir walks the list looking for them, so the
 * overwhelmingly common case of "no runtime entries exist at all" is answered
 * by this single relaxed load instead of a lock acquisition. */
static int g_devfs_dyn_count;

static void devfs_dyn_put(devfs_dyn_t *d)
{
    if (d && refcount_dec_and_test(&d->refs)) {
        kfree(d->name);
        kfree(d->target);
        kfree(d);
    }
}

static const void *devfs_parent_key(vnode_t *dir)
{
    devfs_node_t *node = dir ? (devfs_node_t *)dir->fs_data : NULL;
    if (!node)
        return NULL;
    return node->dyn ? (const void *)node->dyn : (const void *)node;
}

static devfs_dyn_t *devfs_dyn_find(const void *parent_key, const char *name)
{
    for (devfs_dyn_t *d = g_devfs_dyn; d; d = d->next)
        if (!d->removed && d->parent_key == parent_key &&
            strcmp(d->name, name) == 0)
            return d;
    return NULL;
}

static char *devfs_strdup(const char *s)
{
    size_t len = strlen(s) + 1;
    char *copy = (char *)kmalloc(len);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

static int devfs_dyn_create(vnode_t *dir, const char *name, int kind,
                            const char *target, int mode, vnode_t **out)
{
    if (!dir || !name || !*name || strchr(name, '/'))
        return -EINVAL;
    if (dir->type != VFS_FT_DIR)
        return -ENOTDIR;
    const void *key = devfs_parent_key(dir);
    if (!key)
        return -ENOENT;
    /* Never shadow a static device node (e.g. /dev/null, /dev/console). */
    devfs_node_t *dir_node = (devfs_node_t *)dir->fs_data;
    if (dir_node && dir_node->kind == DEVFS_ROOT && devfs_name_is_static(name))
        return -EEXIST;

    uint64_t irq = spin_lock_irqsave(&g_devfs_dyn_lock);
    if (devfs_dyn_find(key, name)) {
        spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
        return -EEXIST;
    }
    devfs_dyn_t *d = (devfs_dyn_t *)kcalloc(1, sizeof(*d));
    if (d)
        d->name = devfs_strdup(name);
    if (d && kind == DEVFS_DYN_SYMLINK)
        d->target = devfs_strdup(target ? target : "");
    if (!d || !d->name || (kind == DEVFS_DYN_SYMLINK && !d->target)) {
        if (d) {
            kfree(d->name);
            kfree(d->target);
            kfree(d);
        }
        spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
        return -ENOMEM;
    }
    d->parent_key = key;
    d->kind = kind;
    d->ino = g_devfs_dyn_ino++;
    refcount_set(&d->refs, 1);
    if (kind == DEVFS_DYN_SOCKET) {
        task_t *task = proc_current();
        d->mode = mode;
        d->uid = task ? task->cred.fsuid : 0;
        d->gid = task ? task->cred.fsgid : 0;
        *out = devfs_dyn_to_vnode(dir, d);
        if (!*out) {
            spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
            devfs_dyn_put(d);
            return -ENOMEM;
        }
    }
    d->next = g_devfs_dyn;
    g_devfs_dyn = d;
    __atomic_fetch_add(&g_devfs_dyn_count, 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
    vfs_dcache_invalidate_all();
    return 0;
}

static int devfs_dyn_remove(vnode_t *dir, const char *name, int kind)
{
    const void *key = devfs_parent_key(dir);
    if (!key)
        return -ENOENT;
    uint64_t irq = spin_lock_irqsave(&g_devfs_dyn_lock);
    devfs_dyn_t *d = devfs_dyn_find(key, name);
    if (!d || (d->kind == DEVFS_DYN_DIR) != (kind == DEVFS_DYN_DIR)) {
        spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
        return -ENOENT;
    }
    if (kind == DEVFS_DYN_DIR) {
        for (devfs_dyn_t *c = g_devfs_dyn; c; c = c->next)
            if (!c->removed && c->parent_key == (const void *)d) {
                spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
                return -ENOTEMPTY;
            }
    }
    d->removed = 1;
    bool socket = d->kind == DEVFS_DYN_SOCKET;
    if (socket) {
        devfs_dyn_t **link = &g_devfs_dyn;
        while (*link != d)
            link = &(*link)->next;
        *link = d->next;
    }
    __atomic_fetch_sub(&g_devfs_dyn_count, 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
    if (socket)
        devfs_dyn_put(d);
    vfs_dcache_invalidate_all();
    return 0;
}

static int devfs_mkdir(vnode_t *dir, const char *name, int mode)
{
    (void)mode;
    return devfs_dyn_create(dir, name, DEVFS_DYN_DIR, NULL, 0, NULL);
}

static int devfs_symlink(vnode_t *dir, const char *name, const char *target)
{
    return devfs_dyn_create(dir, name, DEVFS_DYN_SYMLINK, target, 0, NULL);
}

static int devfs_create(vnode_t *dir, const char *name, int mode, vnode_t **out)
{
    if ((mode & S_IFMT) != S_IFSOCK)
        return -EOPNOTSUPP;
    return devfs_dyn_create(dir, name, DEVFS_DYN_SOCKET, NULL, mode, out);
}

static int devfs_unlink(vnode_t *dir, const char *name)
{
    return devfs_dyn_remove(dir, name, DEVFS_DYN_SYMLINK);
}

static int devfs_rmdir(vnode_t *dir, const char *name)
{
    return devfs_dyn_remove(dir, name, DEVFS_DYN_DIR);
}

static int devfs_readlink(vnode_t *vn, char *buf, size_t sz)
{
    devfs_node_t *node = vn ? (devfs_node_t *)vn->fs_data : NULL;
    if (!node || node->kind != DEVFS_DYN_SYMLINK || !node->dyn)
        return -EINVAL;
    size_t len = strlen(node->dyn->target);
    if (len >= sz)
        return -ENAMETOOLONG;
    memcpy(buf, node->dyn->target, len);
    return (int)len;
}

static vnode_t *devfs_dyn_to_vnode(vnode_t *dir, devfs_dyn_t *d)
{
    devfs_node_t *node = (devfs_node_t *)kcalloc(1, sizeof(*node));
    vnode_t *vn = (vnode_t *)kcalloc(1, sizeof(*vn));
    if (!node || !vn) {
        kfree(node);
        kfree(vn);
        return NULL;
    }
    node->kind = d->kind;
    node->name = d->name;
    node->dynamic = 1;
    node->dyn = d;
    refcount_inc(&d->refs);
    vn->ino = d->ino;
    if (d->kind == DEVFS_DYN_DIR) {
        vn->type = VFS_FT_DIR;
        vn->mode = S_IFDIR | 0755;
    } else if (d->kind == DEVFS_DYN_SOCKET) {
        vn->type = VFS_FT_REGULAR;
        vn->mode = __atomic_load_n(&d->mode, __ATOMIC_RELAXED);
        vn->uid = __atomic_load_n(&d->uid, __ATOMIC_RELAXED);
        vn->gid = __atomic_load_n(&d->gid, __ATOMIC_RELAXED);
    } else {
        vn->type = VFS_FT_SYMLINK;
        vn->mode = S_IFLNK | 0777;
        vn->size = strlen(d->target);
    }
    vnode_ref_init(vn, 1);
    vn->parent = dir;
    vnode_get(dir);
    vn->fs_data = node;
    vn->ops = &g_devfs_ops;
    vn->mnt = dir->mnt;
    return vn;
}


/* Class device inode numbers carry the complete class/index pair. */
static uint64_t devfs_class_ino(const class_device_t *cdev)
{
    return (1ULL << 40) | ((uint64_t)cdev->class_type << 32) | cdev->index;
}

static int devfs_root_class_kind(class_device_t *cdev)
{
    if (cdev->class_type == DEV_CLASS_DISPLAY)
        return fb_device_has_scanout(cdev) ? DEVFS_FB : -1;
    if (cdev->class_type == DEV_CLASS_RTC)
        return DEVFS_RTC;
    return class_device_has_devnode(cdev) ? DEVFS_CLASS : -1;
}

static int devfs_numbered_class_kind(int directory_kind, class_device_t *cdev)
{
    if (cdev->class_type == DEV_CLASS_BLOCK)
        return directory_kind == DEVFS_BLOCK_DIR ? DEVFS_CLASS : -1;
    if (directory_kind == DEVFS_BLOCK_DIR)
        return -1;
    if (cdev->class_type == DEV_CLASS_INPUT)
        return DEVFS_INPUT;
    return devfs_root_class_kind(cdev);
}

static int devfs_class_mode(int kind, class_device_t *cdev)
{
    if (kind == DEVFS_FB)
        return 0666;
    return class_device_has_file_protocol(cdev) ? 0600 : 0660;
}

static int devfs_lookup(vnode_t *dir, const char *name, vnode_t **out);
static int devfs_stat(vnode_t *vn, kstat_t *st);
static void devfs_release(vnode_t *vn);
static vfile_t *devfs_open_vnode(vnode_t *vn, int flags);


static int devfs_chmod(vnode_t *vn, int mode) {
    if (!vn) return -ENOENT;
    vn->mode = (vn->mode & ~07777u) | ((uint32_t)mode & 07777u);
    devfs_node_t *node = vn->fs_data;
    if (node && node->kind == DEVFS_DYN_SOCKET)
        __atomic_store_n(&node->dyn->mode, vn->mode, __ATOMIC_RELAXED);
    return 0;
}

static int devfs_chown(vnode_t *vn, int uid, int gid) {
    if (!vn) return -ENOENT;
    if (uid >= 0) vn->uid = (uint32_t)uid;
    if (gid >= 0) vn->gid = (uint32_t)gid;
    devfs_node_t *node = vn->fs_data;
    if (node && node->kind == DEVFS_DYN_SOCKET) {
        if (uid >= 0)
            __atomic_store_n(&node->dyn->uid, vn->uid, __ATOMIC_RELAXED);
        if (gid >= 0)
            __atomic_store_n(&node->dyn->gid, vn->gid, __ATOMIC_RELAXED);
    }
    return 0;
}

static int devfs_rtc_class_read(vfile_t *vf, char *buf, size_t count)
{
    (void)vf; (void)buf; (void)count;
    return 0;
}

static int devfs_rtc_class_write(vfile_t *vf, const char *buf, size_t count)
{
    (void)vf; (void)buf;
    return (int)count;
}

static int devfs_rtc_class_ops_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    return devfs_rtc_class_ioctl(vf->priv, req, arg);
}

static int devfs_rtc_class_close(vfile_t *vf)
{
    class_device_put(vf->priv);
    return 0;
}

static vfile_ops_t g_devfs_rtc_class_ops = {
    .read = devfs_rtc_class_read,
    .write = devfs_rtc_class_write,
    .lseek = devfs_noop_lseek,
    .ioctl = devfs_rtc_class_ops_ioctl,
    .close = devfs_rtc_class_close,
};

static vnode_ops_t g_devfs_ops = {
    .lookup = devfs_lookup,
    .stat = devfs_stat,
    .open = devfs_open_vnode,
    .release = devfs_release,
    .chmod = devfs_chmod,
    .chown = devfs_chown,
    .mkdir = devfs_mkdir,
    .create = devfs_create,
    .symlink = devfs_symlink,
    .unlink = devfs_unlink,
    .rmdir = devfs_rmdir,
    .readlink = devfs_readlink,
};

#define STATIC_NODE(k, n, d) { .kind = (k), .name = (n), .rdev = (d) }
static devfs_node_t g_nodes[] = {
    STATIC_NODE(DEVFS_ROOT, "", 0),
    STATIC_NODE(DEVFS_MISC, "misc", 0),
    STATIC_NODE(DEVFS_NULL, "null", 0x103),
    STATIC_NODE(DEVFS_ZERO, "zero", 0x105),
    STATIC_NODE(DEVFS_RANDOM, "random", 0x108),
    STATIC_NODE(DEVFS_RANDOM, "urandom", 0x109),
    STATIC_NODE(DEVFS_NULL, "cpu_dma_latency", 0x10a),
    STATIC_NODE(DEVFS_FULL, "full", 0x107),
    STATIC_NODE(DEVFS_KMSG, "kmsg", 0x10b),
    STATIC_NODE(DEVFS_CTTY, "tty", 0x500),
    STATIC_NODE(DEVFS_TTY, "console", 0x501),
    STATIC_NODE(DEVFS_TTY, "tty0", 0x400),
    STATIC_NODE(DEVFS_TTY, "tty1", 0x401),
    STATIC_NODE(DEVFS_TTY, "tty2", 0x402),
    STATIC_NODE(DEVFS_TTY, "tty3", 0x403),
    STATIC_NODE(DEVFS_RTC, "rtc", 0xfe00),
    STATIC_NODE(DEVFS_LOOP, "loop0", 0x700),
    STATIC_NODE(DEVFS_LOOP, "loop1", 0x701),
    STATIC_NODE(DEVFS_LOOP, "loop2", 0x702),
    /* Published evdev instances live under /dev/input. */
    STATIC_NODE(DEVFS_INPUT_DIR, "input", 0),
    STATIC_NODE(DEVFS_LOOP, "loop3", 0x703),
    STATIC_NODE(DEVFS_LOOP, "loop4", 0x704),
    STATIC_NODE(DEVFS_LOOP, "loop5", 0x705),
    STATIC_NODE(DEVFS_LOOP, "loop6", 0x706),
    STATIC_NODE(DEVFS_LOOP, "loop7", 0x707),
    STATIC_NODE(DEVFS_LOOP_CTRL, "loop-control", 0x70c),
    STATIC_NODE(DEVFS_PTMX, "ptmx", 0x502),
    STATIC_NODE(DEVFS_BLOCK_DIR, "block", 0),
    STATIC_NODE(DEVFS_CHAR_DIR, "char", 0),
    STATIC_NODE(DEVFS_PTS_DIR, "pts", 0),
    STATIC_NODE(DEVFS_NET_DIR, "net", 0),
    STATIC_NODE(DEVFS_TUN, "tun", 0x0ac8),
    STATIC_NODE(DEVFS_NTSYNC, "ntsync", 0x0a7f),
#if defined(CONFIG_WIFI_RTW89) && defined(CONFIG_DRIVER_DEPLOYMENT_EMBEDDED)
    STATIC_NODE(DEVFS_WIFI, "rtw89", 0xf001),
#endif
    STATIC_NODE(DEVFS_DRI_DIR, "dri", 0),
    STATIC_NODE(DEVFS_SND_DIR, "snd", 0),
    STATIC_NODE(DEVFS_ALSA_TIMER, "timer", 0x7421),
    STATIC_NODE(DEVFS_PTS, "0", 0x8000),
    STATIC_NODE(DEVFS_PTS, "1", 0x8001),
    STATIC_NODE(DEVFS_PTS, "2", 0x8002),
    STATIC_NODE(DEVFS_PTS, "3", 0x8003),
    STATIC_NODE(DEVFS_PTS, "4", 0x8004),
    STATIC_NODE(DEVFS_PTS, "5", 0x8005),
    STATIC_NODE(DEVFS_PTS, "6", 0x8006),
    STATIC_NODE(DEVFS_PTS, "7", 0x8007),
    STATIC_NODE(DEVFS_SHM_DIR, "shm", 0),
};

static vnode_t g_vnodes[sizeof(g_nodes) / sizeof(g_nodes[0])];


/* One getdents() call emits at most this many dynamic children; the rest are
 * picked up by the next call through the resume cursor in vf->offset. */
#define DEVFS_DYN_SNAPSHOT 64

static int devfs_dyn_readdir(vfile_t *vf, void *dirp, size_t count)
{
    const void *key = devfs_parent_key(vf->vnode);
    size_t total = 0;
    char *out = (char *)dirp;
    /* Entries already emitted: d_off and vf->offset both carry this cursor,
     * so resuming skips straight to the next child instead of re-walking the
     * list from the head on every call. */
    size_t idx = vf->offset;

    for (int dot = 0; dot < 2 && idx < 2; dot++, idx++) {
        const char *name = dot ? ".." : ".";
        size_t nlen = strlen(name);
        size_t reclen = (offsetof(vfs_dirent64_t, d_name) + nlen + 1 + 7) & ~7UL;
        if (total + reclen > count)
            goto done;
        vfs_dirent64_t *de = (vfs_dirent64_t *)(out + total);
        memset(de, 0, reclen);
        de->d_ino = idx + 1;
        de->d_off = (int64_t)(idx + 1);
        de->d_reclen = (uint16_t)reclen;
        de->d_type = DT_DIR;
        memcpy(de->d_name, name, nlen + 1);
        total += reclen;
    }

    if (idx >= 2 && __atomic_load_n(&g_devfs_dyn_count, __ATOMIC_RELAXED)) {
        devfs_dyn_t *snap[DEVFS_DYN_SNAPSHOT];
        int nsnap = 0;
        int seen = 0;
        /* Pin the snapshot so rendering can run with interrupts enabled. */
        uint64_t irq = spin_lock_irqsave(&g_devfs_dyn_lock);
        for (devfs_dyn_t *d = g_devfs_dyn; d; d = d->next) {
            if (d->removed || d->parent_key != key)
                continue;
            if (seen++ < (int)(idx - 2))
                continue;
            if (nsnap == DEVFS_DYN_SNAPSHOT)
                break;
            refcount_inc(&d->refs);
            snap[nsnap++] = d;
        }
        spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);

        for (int i = 0; i < nsnap; i++) {
            const char *name = snap[i]->name;
            uint8_t dtype = snap[i]->kind == DEVFS_DYN_DIR ? DT_DIR :
                            (snap[i]->kind == DEVFS_DYN_SOCKET ? DT_SOCK : DT_LNK);
            size_t nlen = strlen(name);
            size_t reclen = (offsetof(vfs_dirent64_t, d_name) + nlen + 1 + 7) & ~7UL;
            if (total + reclen > count)
                break;
            vfs_dirent64_t *de = (vfs_dirent64_t *)(out + total);
            memset(de, 0, reclen);
            de->d_ino = idx + 1;
            de->d_off = (int64_t)(idx + 1);
            de->d_reclen = (uint16_t)reclen;
            de->d_type = dtype;
            memcpy(de->d_name, name, nlen + 1);
            total += reclen;
            idx++;
        }
        for (int i = 0; i < nsnap; i++)
            devfs_dyn_put(snap[i]);
    }

done:
    vf->offset = idx;
    return (int)total;
}

/* Emit the next directory entry after skipping @visible already-emitted
 * entries.  Shared by the ALSA projection so one card can contribute any
 * number of PCM names without a fixed patterns[] table. */
static int devfs_emit_visible(char *out, size_t count, size_t *total,
                              size_t *idx, unsigned *visible,
                              uint64_t ino, const char *name, uint8_t dtype)
{
    if (*visible) {
        (*visible)--;
        return 0;
    }
    size_t namelen = strlen(name);
    size_t reclen = (offsetof(vfs_dirent64_t, d_name) + namelen + 1 + 7) & ~7UL;
    if (*total + reclen > count)
        return -ENOSPC;
    vfs_dirent64_t *d = (vfs_dirent64_t *)(out + *total);
    d->d_ino = ino;
    d->d_off = (int64_t)(*idx + 1);
    d->d_reclen = (uint16_t)reclen;
    d->d_type = dtype;
    memcpy(d->d_name, name, namelen + 1);
    *total += reclen;
    (*idx)++;
    return 0;
}

static int devfs_dir_readdir(vfile_t *vf, void *dirp, size_t count) {
    static const struct {
        const char *name;
        uint8_t type;
    } root_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR }, { "misc", DT_DIR },
        { "null", DT_CHR }, { "zero", DT_CHR }, { "tty", DT_CHR },
        { "random", DT_CHR }, { "urandom", DT_CHR },
        { "cpu_dma_latency", DT_CHR },
        { "rtc", DT_CHR },
        { "console", DT_CHR },
        { "loop0", DT_BLK }, { "loop1", DT_BLK },
        { "loop2", DT_BLK }, { "loop3", DT_BLK },
        { "loop4", DT_BLK }, { "loop5", DT_BLK },
        { "loop6", DT_BLK }, { "loop7", DT_BLK },
    { "loop-control", DT_CHR },
    { "ptmx", DT_CHR },
        { "ntsync", DT_CHR },
        { "net", DT_DIR },
    { "pts", DT_DIR },
        { "block", DT_DIR },
        { "char", DT_DIR },
        { "dri", DT_DIR },
        { "snd", DT_DIR },
        { "shm", DT_DIR },
        { "input", DT_DIR },
    };
    static const struct {
        const char *name;
        uint8_t type;
    } misc_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR }, { "rtc", DT_CHR },
    };
    static const struct {
        const char *name;
        uint8_t type;
    } pts_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR },
        { "0", DT_CHR }, { "1", DT_CHR }, { "2", DT_CHR }, { "3", DT_CHR },
        { "4", DT_CHR }, { "5", DT_CHR }, { "6", DT_CHR }, { "7", DT_CHR },
    };
    static const struct {
        const char *name;
        uint8_t type;
    } net_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR }, { "tun", DT_CHR },
    };
    static const struct {
        const char *name;
        uint8_t type;
    } dri_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR },
    };
    static const struct {
        const char *name;
        uint8_t type;
    } input_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR },
    };
    static const struct {
        const char *name;
        uint8_t type;
    } snd_entries[] = {
        { ".", DT_DIR }, { "..", DT_DIR }, { "timer", DT_CHR },
    };

    int kind = (int)(intptr_t)vf->priv;
    if (kind == DEVFS_DYN_DIR)
        return devfs_dyn_readdir(vf, dirp, count);
    const void *entries_void = NULL;
    size_t nentries = 0;
    if (kind == DEVFS_ROOT) {
        entries_void = root_entries;
        nentries = sizeof(root_entries) / sizeof(root_entries[0]);
    } else if (kind == DEVFS_MISC) {
        entries_void = misc_entries;
        nentries = sizeof(misc_entries) / sizeof(misc_entries[0]);
    } else if (kind == DEVFS_NET_DIR) {
        entries_void = net_entries;
        nentries = sizeof(net_entries) / sizeof(net_entries[0]);
    } else if (kind == DEVFS_PTS_DIR) {
        entries_void = pts_entries;
        nentries = sizeof(pts_entries) / sizeof(pts_entries[0]);
    } else if (kind == DEVFS_DRI_DIR) {
        entries_void = dri_entries;
        nentries = sizeof(dri_entries) / sizeof(dri_entries[0]);
    } else if (kind == DEVFS_INPUT_DIR) {
        entries_void = input_entries;
        nentries = sizeof(input_entries) / sizeof(input_entries[0]);
    } else if (kind == DEVFS_SND_DIR) {
        entries_void = snd_entries;
        nentries = sizeof(snd_entries) / sizeof(snd_entries[0]);
    } else if (kind == DEVFS_BLOCK_DIR || kind == DEVFS_CHAR_DIR) {
        entries_void = NULL;
        nentries = 0;
    } else {
        return -ENOTDIR;
    }

    const typeof(root_entries[0]) *entries = entries_void;
    size_t idx = vf->offset;
    size_t total = 0;
    char *out = (char *)dirp;
    while (idx < nentries) {
        size_t namelen = strlen(entries[idx].name);
        size_t reclen = (offsetof(vfs_dirent64_t, d_name) + namelen + 1 + 7) & ~7UL;
        if (total + reclen > count)
            break;

        vfs_dirent64_t *d = (vfs_dirent64_t *)(out + total);
        d->d_ino = idx + 1;
        d->d_off = (int64_t)(idx + 1);
        d->d_reclen = (uint16_t)reclen;
        d->d_type = entries[idx].type;
        memcpy(d->d_name, entries[idx].name, namelen + 1);
        total += reclen;
        idx++;
    }

    if (kind == DEVFS_ROOT && idx >= nentries) {
        unsigned visible = (unsigned)(idx - nentries);
        unsigned ordinal = 0;
        for (;;) {
            class_device_t *cdev = class_device_get_nth(ordinal++);
            if (!cdev)
                break;
            if (devfs_root_class_kind(cdev) < 0) {
                class_device_put(cdev);
                continue;
            }
            if (visible > 0) {
                visible--;
                class_device_put(cdev);
                continue;
            }
            size_t namelen = strlen(cdev->name);
            size_t reclen = (offsetof(vfs_dirent64_t, d_name) + namelen + 1 + 7) & ~7UL;
            if (total + reclen > count) {
                class_device_put(cdev);
                break;
            }
            vfs_dirent64_t *d = (vfs_dirent64_t *)(out + total);
            d->d_ino = devfs_class_ino(cdev);
            d->d_off = (int64_t)(idx + 1);
            d->d_reclen = (uint16_t)reclen;
            d->d_type = class_device_dirent_type(cdev);
            memcpy(d->d_name, cdev->name, namelen + 1);
            total += reclen;
            idx++;
            class_device_put(cdev);
        }
    } else if (kind == DEVFS_INPUT_DIR && idx >= nentries) {
        /* Every eventN is the corresponding published physical device.
         * The aggregate compatibility node is only /dev/event0. */
        unsigned ordinal = (unsigned)(idx - nentries);
        for (;;) {
            class_device_t *cdev = class_device_get_by_type(DEV_CLASS_INPUT,
                                                             ordinal++);
            if (!cdev)
                break;
            const char *name = cdev->name;
            size_t namelen = strlen(name);
            size_t reclen = (offsetof(vfs_dirent64_t, d_name) + namelen + 1 + 7) & ~7UL;
            if (total + reclen > count) {
                class_device_put(cdev);
                break;
            }
            vfs_dirent64_t *d = (vfs_dirent64_t *)(out + total);
            d->d_ino = devfs_class_ino(cdev);
            d->d_off = (int64_t)(idx + 1);
            d->d_reclen = (uint16_t)reclen;
            d->d_type = DT_CHR;
            memcpy(d->d_name, name, namelen + 1);
            total += reclen;
            idx++;
            class_device_put(cdev);
        }
    } else if ((kind == DEVFS_BLOCK_DIR || kind == DEVFS_CHAR_DIR) && idx >= nentries) {
        /* List all class devices as major:minor, matching Linux /dev/block
         * and /dev/char conventions so eudev can resolve them. */
        unsigned visible = (unsigned)(idx - nentries);
        unsigned ordinal = 0;
        for (;;) {
            class_device_t *cdev = class_device_get_nth(ordinal++);
            if (!cdev) break;
            if (devfs_numbered_class_kind(kind, cdev) < 0) {
                class_device_put(cdev);
                continue;
            }
            if (visible > 0) {
                visible--;
                class_device_put(cdev);
                continue;
            }
            unsigned major = devnum_major(cdev->devt);
            unsigned minor = devnum_minor(cdev->devt);
            char name[16];
            snprintf(name, sizeof(name), "%u:%u", major, minor);
            size_t namelen = strlen(name);
            size_t reclen = (offsetof(vfs_dirent64_t, d_name) + namelen + 1 + 7) & ~7UL;
            if (total + reclen > count) {
                class_device_put(cdev);
                break;
            }
            vfs_dirent64_t *d = (vfs_dirent64_t *)(out + total);
            d->d_ino = devfs_class_ino(cdev);
            d->d_off = (int64_t)(idx + 1);
            d->d_reclen = (uint16_t)reclen;
            d->d_type = (kind == DEVFS_BLOCK_DIR) ? DT_BLK : DT_CHR;
            memcpy(d->d_name, name, namelen + 1);
            total += reclen;
            idx++;
            class_device_put(cdev);
        }
    } else if (kind == DEVFS_DRI_DIR && idx >= nentries) {
        /* Display names are a projection of the class registry. */
        unsigned visible = (unsigned)(idx - nentries);
        unsigned first = 0;
        for (;;) {
            class_device_t *cdev =
                class_device_get_from_index(DEV_CLASS_DISPLAY, first);
            if (!cdev)
                break;
            first = cdev->index + 1;
            char names[2][CLASS_DEVICE_NAME_MAX];
            snprintf(names[0], sizeof(names[0]), "card%u", cdev->index);
            snprintf(names[1], sizeof(names[1]), "renderD%u",
                     128U + cdev->index);
            for (unsigned n = 0; n < 2; n++) {
                if (devfs_emit_visible(out, count, &total, &idx, &visible,
                                       devfs_class_ino(cdev), names[n],
                                       DT_CHR)) {
                    class_device_put(cdev);
                    goto class_done;
                }
            }
            class_device_put(cdev);
        }
class_done: ;
    } else if (kind == DEVFS_SND_DIR && idx >= nentries) {
        /* controlCN names the card; pcmCNDM{p,c} names each published PCM
         * device M on that card.  Skip tone-only devices (such as pc-speaker)
         * that publish no PCM streams so real PCM sound cards start at card 0. */
        unsigned visible = (unsigned)(idx - nentries);
        unsigned first = 0;
        unsigned logical_card = 0;
        for (;;) {
            class_device_t *cdev =
                class_device_get_from_index(DEV_CLASS_AUDIO, first);
            if (!cdev)
                break;
            first = cdev->index + 1;
            int pcm_count = alsa_pcm_device_count(cdev);
            if (pcm_count <= 0) {
                class_device_put(cdev);
                continue;
            }
            unsigned card = logical_card++;
            char name[CLASS_DEVICE_NAME_MAX];
            snprintf(name, sizeof(name), "controlC%u", card);
            if (devfs_emit_visible(out, count, &total, &idx, &visible,
                                   devfs_class_ino(cdev), name, DT_CHR)) {
                class_device_put(cdev);
                goto snd_done;
            }
            for (unsigned device = 0;
                 device < (unsigned)pcm_count && device < 1024; device++) {
                uint32_t flags = 0;
                if (alsa_pcm_device_info(cdev, device, &flags, NULL) < 0)
                    continue;
                if (flags & A20_AUDIO_PCM_PLAYBACK) {
                    snprintf(name, sizeof(name), "pcmC%uD%up", card, device);
                    if (devfs_emit_visible(out, count, &total, &idx, &visible,
                                           devfs_class_ino(cdev), name, DT_CHR)) {
                        class_device_put(cdev);
                        goto snd_done;
                    }
                }
                if (flags & A20_AUDIO_PCM_CAPTURE) {
                    snprintf(name, sizeof(name), "pcmC%uD%uc", card, device);
                    if (devfs_emit_visible(out, count, &total, &idx, &visible,
                                           devfs_class_ino(cdev), name, DT_CHR)) {
                        class_device_put(cdev);
                        goto snd_done;
                    }
                }
            }
            class_device_put(cdev);
        }
snd_done: ;
    }
    vf->offset = idx;
    return (int)total;
}

/* Linux console (VT/KD) ioctl numbers — asm-generic, same on all archs. */


static int devfs_ioctl(vfile_t *vf, unsigned long req, void *arg) {
    int kind = (int)(intptr_t)vf->priv;
    if (kind == DEVFS_TTY)
        return tty_console_ioctl(req, arg);
    if (kind == DEVFS_RTC)
        return devfs_rtc_ioctl(req, arg);
    return -ENOTTY;
}

extern int  loop_dev_read(int idx, char *buf, size_t count, size_t offset);
extern int  loop_dev_write(int idx, const char *buf, size_t count, size_t offset);
extern int  loop_dev_ioctl(vfile_t *vf, unsigned long req, void *arg);
extern int  loop_control_ioctl(unsigned long req, void *arg);
extern int  tun_file_open(vfile_t *vf);
extern vfile_ops_t g_tun_ops;
extern int  pty_alloc_and_open(void);
extern int  pty_master_read(int idx, char *buf, size_t count, int nonblock);
extern int  pty_master_write(int idx, const char *buf, size_t count);
extern int  pty_master_ioctl(int idx, unsigned long req, void *arg);
extern int  pty_master_poll(int idx, short events);
extern size_t pty_master_poll_sources(vfile_t *vf, short events,
                                      readiness_source_t *sources, size_t max);
extern void pty_master_close(int idx);
extern int pty_slave_read_vfile(vfile_t *vf, int idx, char *buf, size_t count, int nonblock);
extern int pty_slave_write_vfile(vfile_t *vf, int idx, const char *buf, size_t count);
extern int  pty_slave_ioctl(int idx, unsigned long req, void *arg);
extern int  pty_slave_poll(int idx, short events);
extern void pty_slave_close(int idx);
extern int  pty_slave_open(int idx);
extern void pty_init(void);

static int devfs_loop_read(vfile_t *vf, char *buf, size_t count) {
    int idx = (int)(intptr_t)vf->priv - 100;
    size_t off = vf->offset;
    int r = loop_dev_read(idx, buf, count, off);
    if (r > 0) vf->offset += r;
    return r;
}

static int devfs_loop_write(vfile_t *vf, const char *buf, size_t count) {
    int idx = (int)(intptr_t)vf->priv - 100;
    size_t off = vf->offset;
    int r = loop_dev_write(idx, buf, count, off);
    if (r > 0) vf->offset += r;
    return r;
}

long devfs_noop_lseek(vfile_t *vf, long offset, int whence) {
    if (whence == SEEK_SET) vf->offset = (size_t)offset;
    else if (whence == SEEK_CUR) vf->offset += (size_t)offset;
    return (long)vf->offset;
}

static vfile_ops_t g_devfs_loop_ops  = { .read = devfs_loop_read, .write = devfs_loop_write, .lseek = devfs_noop_lseek, .ioctl = loop_dev_ioctl };

static int devfs_loop_control_ioctl(vfile_t *vf, unsigned long req, void *arg) {
    (void)vf;
    return loop_control_ioctl(req, arg);
}
static int devfs_loop_control_read(vfile_t *vf, char *buf, size_t count) {
    (void)vf; (void)buf; (void)count;
    return -EINVAL;
}
static vfile_ops_t g_devfs_loop_ctrl_ops = { .read = devfs_loop_control_read, .ioctl = devfs_loop_control_ioctl };

static int devfs_ptm_read(vfile_t *vf, char *buf, size_t count) {
    int idx = (int)(intptr_t)vf->priv;
    return pty_master_read(idx, buf, count, (vf->flags & O_NONBLOCK) != 0);
}
static int devfs_ptm_write(vfile_t *vf, const char *buf, size_t count) {
    int idx = (int)(intptr_t)vf->priv;
    return pty_master_write(idx, buf, count);
}
static int devfs_ptm_ioctl(vfile_t *vf, unsigned long req, void *arg) {
    int idx = (int)(intptr_t)vf->priv;
    return pty_master_ioctl(idx, req, arg);
}
static int devfs_ptm_poll(vfile_t *vf, short events) {
    return pty_master_poll((int)(intptr_t)vf->priv, events);
}
static int devfs_ptm_close(vfile_t *vf) {
    int idx = (int)(intptr_t)vf->priv;
    pty_master_close(idx);
    return 0;
}
static vfile_ops_t g_devfs_ptm_ops = {
    .read = devfs_ptm_read, .write = devfs_ptm_write, .ioctl = devfs_ptm_ioctl,
    .poll = devfs_ptm_poll, .poll_sources = pty_master_poll_sources,
    .poll_sources_fixed = true, .close = devfs_ptm_close,
};

static int devfs_pts_read(vfile_t *vf, char *buf, size_t count) {
    int idx = (int)(intptr_t)vf->priv;
    if (tty_control_revoked(vf)) return 0;
    int r = tty_control_access(vf, 0, 0);
    if (r < 0) return r;
    return pty_slave_read_vfile(vf, idx, buf, count, (vf->flags & O_NONBLOCK) != 0);
}
static int devfs_pts_write(vfile_t *vf, const char *buf, size_t count) {
    int idx = (int)(intptr_t)vf->priv;
    int r = tty_control_access(vf, 1, 0);
    if (r < 0) return r;
    return pty_slave_write_vfile(vf, idx, buf, count);
}
static int devfs_pts_ioctl(vfile_t *vf, unsigned long req, void *arg) {
    int idx = (int)(intptr_t)vf->priv;
    return pty_slave_ioctl(idx, req, arg);
}
static int devfs_pts_poll(vfile_t *vf, short events) {
    return pty_slave_poll((int)(intptr_t)vf->priv, events);
}
static int devfs_pts_close(vfile_t *vf) {
    int idx = (int)(intptr_t)vf->priv;
    pty_slave_close(idx);
    return 0;
}
static vfile_ops_t g_devfs_pts_ops = { .read = devfs_pts_read, .write = devfs_pts_write, .ioctl = devfs_pts_ioctl, .poll = devfs_pts_poll, .close = devfs_pts_close };

static size_t devfs_tty_poll_sources(vfile_t *vf, short events,
                                     readiness_source_t *sources, size_t max)
{
    (void)vf;
    if (!sources || max == 0 || !(events & POLLIN))
        return 0;
    wait_queue_t *queue = uart_read_wait_queue();
    if (!queue)
        return 0; /* polling-only UART: use the readiness fallback deadline */
    sources[0] = (readiness_source_t){ queue, 0, 0 };
    return 1;
}

static vfile_ops_t g_devfs_tty_ops    = { .read = tty_console_read, .write = tty_console_write, .ioctl = devfs_ioctl, .poll_sources = devfs_tty_poll_sources };
static vfile_ops_t g_devfs_dir_ops    = { .read = devfs_null_read,  .readdir = devfs_dir_readdir, .ioctl = devfs_ioctl };
static vfile_ops_t g_devfs_stdin_ops  = { .read = tty_console_read, .write = tty_console_write, .ioctl = devfs_ioctl, .poll_sources = devfs_tty_poll_sources };
static vfile_ops_t g_devfs_stdout_ops = { .read = devfs_null_read,  .write = tty_console_write, .ioctl = devfs_ioctl };
static vfile_ops_t g_devfs_stderr_ops = { .read = devfs_null_read,  .write = tty_console_write, .ioctl = devfs_ioctl };

static int devfs_protocol_begin(vfile_t *vf, struct driver_protocol_access *access)
{
    const struct driver_protocol_requirement required = {
        .id = DRIVER_PROTOCOL_DEVFS_FILE,
        .version = 1,
        .ops_size = sizeof(struct driver_devfs_file_ops),
    };
    return driver_protocol_begin(vf->priv, &required, access);
}

static vfile_ops_t g_devfs_protocol_ops;

struct devfs_open_session {
    vfile_ops_t file;
    struct driver_protocol_access access;
};

static int devfs_session_close(vfile_t *vf)
{
    struct devfs_open_session *session = container_of(vf->ops, struct devfs_open_session, file);
    const struct driver_devfs_file_ops *ops = session->access.ops;
    class_device_t *endpoint = session->access.endpoint;
    int rc = ops->file->close ? ops->file->close(vf) : 0;
    vf->ops = NULL;
    vf->priv = NULL;
    driver_protocol_end(&session->access);
    class_device_put(endpoint);
    kfree(session);
    return rc;
}

static int devfs_session_open(vfile_t *vf)
{
    struct devfs_open_session *session = kmalloc(sizeof(*session));
    if (!session)
        return -ENOMEM;
    int rc = devfs_protocol_begin(vf, &session->access);
    if (rc) {
        kfree(session);
        return rc;
    }
    const struct driver_devfs_file_ops *ops = session->access.ops;
    rc = ops->open ? ops->open(vf) : 0;
    if (rc) {
        driver_protocol_end(&session->access);
        kfree(session);
        return rc;
    }
    session->file = *ops->file;
    session->file.close = devfs_session_close;
    vf->ops = &session->file;
    return 0;
}

static int devfs_protocol_open(vfile_t *vf)
{
    struct driver_protocol_access access;
    int rc = devfs_protocol_begin(vf, &access);
    if (rc)
        return rc;
    if (access.info.capabilities & DRIVER_DEVFS_RETAIN_OPEN) {
        driver_protocol_end(&access);
        return devfs_session_open(vf);
    }
    const struct driver_devfs_file_ops *ops = access.ops;
    rc = ops->open ? ops->open(vf) : 0;
    if (!rc)
        vf->ops = &g_devfs_protocol_ops;
    driver_protocol_end(&access);
    return rc;
}

static int devfs_protocol_read(vfile_t *vf, char *buf, size_t count)
{
    struct driver_protocol_access access;
    int rc = devfs_protocol_begin(vf, &access);
    if (rc)
        return rc;
    const struct driver_devfs_file_ops *ops = access.ops;
    rc = ops->file->read ? ops->file->read(vf, buf, count) : -ENOSYS;
    driver_protocol_end(&access);
    return rc;
}

static int devfs_protocol_write(vfile_t *vf, const char *buf, size_t count)
{
    struct driver_protocol_access access;
    int rc = devfs_protocol_begin(vf, &access);
    if (rc)
        return rc;
    const struct driver_devfs_file_ops *ops = access.ops;
    rc = ops->file->write ? ops->file->write(vf, buf, count) : -ENOSYS;
    driver_protocol_end(&access);
    return rc;
}

static int devfs_protocol_ioctl(vfile_t *vf, unsigned long request, void *arg)
{
    struct driver_protocol_access access;
    int rc = devfs_protocol_begin(vf, &access);
    if (rc)
        return rc;
    const struct driver_devfs_file_ops *ops = access.ops;
    rc = ops->file->ioctl ? ops->file->ioctl(vf, request, arg) : -ENOTTY;
    driver_protocol_end(&access);
    return rc;
}

static int devfs_protocol_poll(vfile_t *vf, short events)
{
    struct driver_protocol_access access;
    if (devfs_protocol_begin(vf, &access))
        return POLLHUP;
    const struct driver_devfs_file_ops *ops = access.ops;
    int ready = ops->file->poll ? ops->file->poll(vf, events) : 0;
    driver_protocol_end(&access);
    return ready;
}

static int devfs_protocol_close(vfile_t *vf)
{
    struct driver_protocol_access access;
    int rc = 0;
    if (!devfs_protocol_begin(vf, &access)) {
        const struct driver_devfs_file_ops *ops = access.ops;
        if (ops->file->close)
            rc = ops->file->close(vf);
        driver_protocol_end(&access);
    }
    class_device_put(vf->priv);
    return rc;
}

static vfile_ops_t g_devfs_protocol_ops = {
    .read = devfs_protocol_read,
    .write = devfs_protocol_write,
    .ioctl = devfs_protocol_ioctl,
    .poll = devfs_protocol_poll,
    .close = devfs_protocol_close,
};

static int devfs_class_read(vfile_t *vf, char *buf, size_t count)
{
    class_device_t *cdev = vf ? (class_device_t *)vf->priv : NULL;
    if (class_device_call_begin(cdev) < 0)
        return -ENODEV;
    device_t *dev = cdev->dev;
    int ret = -ENOSYS;
    if (cdev->class_type == DEV_CLASS_BLOCK) {
        const block_dev_ops_t *ops = dev->drv->class_ops;
        uint32_t sector = ops->sector_size ? ops->sector_size(dev) : 512;
        if (!sector || (vf->offset % sector) || (count % sector))
            ret = -EINVAL;
        else if (ops->read) {
            ret = ops->read(dev, vf->offset / sector, buf, count / sector);
            if (ret == 0) {
                vf->offset += count;
                ret = (int)count;
            }
        }
    } else if (cdev->class_type == DEV_CLASS_CHAR) {
        const char_dev_ops_t *ops = dev->drv->class_ops;
        if (ops->read) ret = ops->read(dev, buf, count);
    } else if (cdev->class_type == DEV_CLASS_AUDIO) {
        const audio_dev_ops_t *ops = dev->drv->class_ops;
        if (ops->read) ret = ops->read(dev, buf, count);
    }
    class_device_call_end(cdev);
    return ret;
}

static int devfs_class_write(vfile_t *vf, const char *buf, size_t count)
{
    class_device_t *cdev = vf ? (class_device_t *)vf->priv : NULL;
    if (class_device_call_begin(cdev) < 0)
        return -ENODEV;
    device_t *dev = cdev->dev;
    int ret = -ENOSYS;
    if (cdev->class_type == DEV_CLASS_BLOCK) {
        const block_dev_ops_t *ops = dev->drv->class_ops;
        uint32_t sector = ops->sector_size ? ops->sector_size(dev) : 512;
        if (!sector || (vf->offset % sector) || (count % sector))
            ret = -EINVAL;
        else if (ops->write) {
            ret = ops->write(dev, vf->offset / sector, buf, count / sector);
            if (ret == 0) {
                vf->offset += count;
                ret = (int)count;
            }
        }
    } else if (cdev->class_type == DEV_CLASS_CHAR) {
        const char_dev_ops_t *ops = dev->drv->class_ops;
        if (ops->write) ret = ops->write(dev, buf, count);
    } else if (cdev->class_type == DEV_CLASS_AUDIO) {
        const audio_dev_ops_t *ops = dev->drv->class_ops;
        if (ops->write) ret = ops->write(dev, buf, count);
    }
    class_device_call_end(cdev);
    return ret;
}

static int devfs_class_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    class_device_t *cdev = vf ? (class_device_t *)vf->priv : NULL;
    if (class_device_call_begin(cdev) < 0)
        return -ENODEV;
    device_t *dev = cdev->dev;
    int ret = -ENOTTY;
    if (cdev->class_type == DEV_CLASS_BLOCK) {
        const block_dev_ops_t *ops = dev->drv->class_ops;
        if (req == BLK_IOCTL_GET_CAPACITY && ops->capacity && arg) {
            uint64_t capacity = ops->capacity(dev);
            ret = copy_to_user(arg, &capacity, sizeof(capacity)) < 0 ?
                  -EFAULT : 0;
        } else if (req == BLK_IOCTL_GET_SECTOR_SZ && ops->sector_size && arg) {
            uint32_t sector = ops->sector_size(dev);
            ret = copy_to_user(arg, &sector, sizeof(sector)) < 0 ?
                  -EFAULT : 0;
        } else if (req == BLK_IOCTL_SYNC && ops->flush) {
            ret = ops->flush(dev);
        } else if (ops->ioctl) {
            ret = ops->ioctl(dev, req, arg);
        }
    } else if (cdev->class_type == DEV_CLASS_CHAR) {
        const char_dev_ops_t *ops = dev->drv->class_ops;
        if (ops->ioctl) ret = ops->ioctl(dev, req, arg);
    } else if (cdev->class_type == DEV_CLASS_AUDIO) {
        const audio_dev_ops_t *ops = dev->drv->class_ops;
        ret = audio_device_ioctl(dev, ops, req, arg);
    }
    class_device_call_end(cdev);
    return ret;
}

static long devfs_class_lseek(vfile_t *vf, long offset, int whence)
{
    class_device_t *cdev = vf ? (class_device_t *)vf->priv : NULL;
    if (!cdev || cdev->class_type != DEV_CLASS_BLOCK)
        return -ESPIPE;
    if (class_device_call_begin(cdev) < 0)
        return -ENODEV;
    device_t *dev = cdev->dev;
    const block_dev_ops_t *ops = dev->drv->class_ops;
    uint32_t sector = ops->sector_size ? ops->sector_size(dev) : 512;
    uint64_t sectors = ops->capacity ? ops->capacity(dev) : 0;
    size_t end = 0;
    int invalid = !sector || sectors > (uint64_t)(~(size_t)0) / sector;
    if (!invalid)
        end = (size_t)sectors * sector;
    size_t base = 0;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = vf->offset;
    else if (whence == SEEK_END) base = end;
    else invalid = 1;
    size_t next = base;
    if (!invalid && offset >= 0) {
        if ((size_t)offset > ~(size_t)0 - base) invalid = 1;
        else next = base + (size_t)offset;
    } else if (!invalid) {
        size_t magnitude = (size_t)(-(offset + 1L)) + 1U;
        if (magnitude > base) invalid = 1;
        else next = base - magnitude;
    }
    if (!invalid && next > end)
        invalid = 1;
    if (!invalid)
        vf->offset = next;
    class_device_call_end(cdev);
    return invalid ? -EINVAL : (long)next;
}

static int devfs_class_close(vfile_t *vf)
{
    class_device_t *cdev = vf ? (class_device_t *)vf->priv : NULL;
    int ret = 0;
    if (cdev && cdev->class_type == DEV_CLASS_AUDIO &&
        class_device_call_begin(cdev) == 0) {
        device_t *dev = cdev->dev;
        const audio_dev_ops_t *ops = dev->drv->class_ops;
        ret = audio_device_close(dev, ops);
        class_device_call_end(cdev);
    }
    if (cdev)
        class_device_put(cdev);
    return ret;
}

static vfile_ops_t g_devfs_class_ops = {
    .read = devfs_class_read,
    .write = devfs_class_write,
    .lseek = devfs_class_lseek,
    .ioctl = devfs_class_ioctl,
    .close = devfs_class_close,
};

static vfile_t g_stdin_file  = { .ref_count = REFCOUNT_INIT(999), .ops = &g_devfs_stdin_ops,  .flags = O_RDONLY, .priv = (void *)(intptr_t)DEVFS_TTY };
static vfile_t g_stdout_file = { .ref_count = REFCOUNT_INIT(999), .ops = &g_devfs_stdout_ops, .flags = O_WRONLY, .priv = (void *)(intptr_t)DEVFS_TTY };
static vfile_t g_stderr_file = { .ref_count = REFCOUNT_INIT(999), .ops = &g_devfs_stderr_ops, .flags = O_WRONLY, .priv = (void *)(intptr_t)DEVFS_TTY };

static vnode_t *node_to_vnode(size_t idx) {
    vnode_get(&g_vnodes[idx]);
    return &g_vnodes[idx];
}

/* Open-addressed index over g_nodes[1..]: /dev lookups and the "never shadow a
 * static node" check both probed the whole 53-entry table with a strcmp per
 * slot.  Buckets hold node index + 1 so that a zero-initialised table needs no
 * run-time setup; devfs_static_index_build() fills it once from devfs_mount(). */
#define DEVFS_STATIC_BUCKETS 128
static uint8_t g_static_index[DEVFS_STATIC_BUCKETS];
static int g_static_index_ready;

static unsigned devfs_name_hash(const char *name)
{
    unsigned h = 2166136261u;
    while (*name) {
        h ^= (unsigned char)*name++;
        h *= 16777619u;
    }
    return h;
}

/* devfs_mount() is not called once: VFS init mounts /dev, and
 * mount_external_root_pseudo_filesystems() then mounts devtmpfs again under the
 * external root.  Re-inserting into an already-populated table doubles the
 * occupancy each time until the probe below can no longer find a free bucket
 * and spins forever, so the build has to be idempotent. */
static void devfs_static_index_build(void)
{
    size_t n = sizeof(g_nodes) / sizeof(g_nodes[0]);
    if (__atomic_load_n(&g_static_index_ready, __ATOMIC_RELAXED))
        return;
    memset(g_static_index, 0, sizeof(g_static_index));
    for (size_t i = 1; i < n; i++) {
        unsigned b = devfs_name_hash(g_nodes[i].name) &
                     (DEVFS_STATIC_BUCKETS - 1);
        for (unsigned probe = 0; g_static_index[b] && probe < DEVFS_STATIC_BUCKETS;
             probe++)
            b = (b + 1) & (DEVFS_STATIC_BUCKETS - 1);
        if (g_static_index[b])
            continue;
        g_static_index[b] = (uint8_t)(i + 1);
    }
    __atomic_store_n(&g_static_index_ready, 1, __ATOMIC_RELAXED);
}

/* Index into g_nodes for a root-level static name, or -1.  Falls back to the
 * linear scan if a lookup somehow precedes devfs_mount(). */
static int devfs_static_index_find(const char *name)
{
    size_t n = sizeof(g_nodes) / sizeof(g_nodes[0]);
    if (!__atomic_load_n(&g_static_index_ready, __ATOMIC_RELAXED)) {
        for (size_t i = 1; i < n; i++)
            if (strcmp(name, g_nodes[i].name) == 0)
                return (int)i;
        return -1;
    }
    unsigned b = devfs_name_hash(name) & (DEVFS_STATIC_BUCKETS - 1);
    /* Bounded by the bucket count so a full table reports "absent" instead of
     * walking the probe sequence forever. */
    for (unsigned probe = 0; probe < DEVFS_STATIC_BUCKETS; probe++) {
        uint8_t e = g_static_index[b];
        if (!e)
            return -1;
        if (strcmp(g_nodes[e - 1].name, name) == 0)
            return (int)(e - 1);
        b = (b + 1) & (DEVFS_STATIC_BUCKETS - 1);
    }
    return -1;
}

static int devfs_name_is_static(const char *name)
{
    return devfs_static_index_find(name) >= 0;
}

/* Takes the lookup reference and transfers it to the vnode. */
static int devfs_class_vnode_named(vnode_t *dir, class_device_t *cdev,
                                   int kind, unsigned mode, const char *name,
                                   uint64_t rdev, vnode_t **out)
{
    devfs_node_t *dynamic = kcalloc(1, sizeof(*dynamic));
    vnode_t *vn = kcalloc(1, sizeof(*vn));
    if (!dynamic || !vn) {
        kfree(dynamic);
        kfree(vn);
        class_device_put(cdev);
        return -ENOMEM;
    }
    dynamic->kind = kind;
    if (name) {
        size_t length = strlen(name);
        if (length >= sizeof(dynamic->name_storage)) {
            kfree(dynamic);
            kfree(vn);
            class_device_put(cdev);
            return -ENAMETOOLONG;
        }
        memcpy(dynamic->name_storage, name, length + 1);
        dynamic->name = dynamic->name_storage;
    } else {
        dynamic->name = cdev->name;
    }
    dynamic->rdev = rdev ? rdev : cdev->devt;
    dynamic->class_dev = cdev;
    dynamic->dynamic = 1;
    vn->ino = devfs_class_ino(cdev);
    vn->type = VFS_FT_REGULAR;
    vn->mode = (cdev->class_type == DEV_CLASS_BLOCK ? S_IFBLK : S_IFCHR) | mode;
    vnode_ref_init(vn, 1);
    vn->parent = dir;
    vnode_get(dir);
    vn->fs_data = dynamic;
    vn->ops = &g_devfs_ops;
    *out = vn;
    return 0;
}

static int devfs_class_vnode(vnode_t *dir, class_device_t *cdev, int kind,
                             unsigned mode, vnode_t **out)
{
    return devfs_class_vnode_named(dir, cdev, kind, mode, NULL, 0, out);
}

/* Parse a decimal suffix, failing closed on an empty or mixed string. */
static int devfs_parse_index(const char *text, unsigned *out)
{
    if (!text || !*text || !out)
        return -EINVAL;
    unsigned value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            return -EINVAL;
        if (value > (~0U - (unsigned)(*p - '0')) / 10U)
            return -ERANGE;
        value = value * 10U + (unsigned)(*p - '0');
    }
    *out = value;
    return 0;
}

/* Parse a leading decimal index and leave *text on the first non-digit.
 * Used by ALSA names where the index is followed by D<device><p|c>. */
static int devfs_parse_index_prefix(const char **text, unsigned *out)
{
    if (!text || !*text || !**text || !out)
        return -EINVAL;
    const char *p = *text;
    unsigned value = 0;
    while (*p >= '0' && *p <= '9') {
        if (value > (~0U - (unsigned)(*p - '0')) / 10U)
            return -ERANGE;
        value = value * 10U + (unsigned)(*p - '0');
        p++;
    }
    if (p == *text)
        return -EINVAL;
    *out = value;
    *text = p;
    return 0;
}

/* /dev/dri/cardN and /dev/dri/renderD(128+N) both name display class
 * instance N.  This is the Linux-facing spelling of a registry that already
 * carries any number of GPUs; no singleton node has to exist in the table.
 *
 * The display class publication carries the framebuffer's devt (major 13),
 * but a DRM node must expose the DRM major/minor: libdrm derives
 * /sys/dev/char/<maj>:<min> from fstat() and rejects anything else. */
#define DEVFS_DRM_MAJOR 226U
static int devfs_lookup_dri(vnode_t *dir, const char *name, vnode_t **out)
{
    unsigned index;
    unsigned minor;
    if (strncmp(name, "card", 4) == 0) {
        if (devfs_parse_index(name + 4, &index) < 0)
            return -ENOENT;
        minor = index;
    } else if (strncmp(name, "renderD", 7) == 0) {
        if (devfs_parse_index(name + 7, &index) < 0 || index < 128U)
            return -ENOENT;
        index -= 128U;
        minor = 128U + index;
    } else {
        return -ENOENT;
    }
    class_device_t *cdev = class_device_get_by_index(DEV_CLASS_DISPLAY, index);
    if (!cdev)
        return -ENOENT;
    return devfs_class_vnode_named(dir, cdev, DEVFS_DRM, 0660, name,
                                   devnum_make(DEVFS_DRM_MAJOR, minor), out);
}

/* ALSA card N is the N-th PCM-capable audio class instance, skipping tone-only
 * devices (such as pc-speaker) that publish no PCM streams. */
static class_device_t *devfs_alsa_card_get(unsigned card)
{
    unsigned first = 0;
    unsigned logical = 0;
    for (;;) {
        class_device_t *cdev =
            class_device_get_from_index(DEV_CLASS_AUDIO, first);
        if (!cdev)
            return NULL;
        first = cdev->index + 1;
        if (alsa_pcm_device_count(cdev) <= 0) {
            class_device_put(cdev);
            continue;
        }
        if (logical == card)
            return cdev;
        logical++;
        class_device_put(cdev);
    }
}

static int devfs_lookup_snd(vnode_t *dir, const char *name, vnode_t **out)
{
    if (strcmp(name, "timer") == 0) {
        for (size_t i = 1; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
            if (g_nodes[i].kind == DEVFS_ALSA_TIMER) {
                *out = node_to_vnode(i);
                return 0;
            }
        }
        return -ENOENT;
    }
    unsigned index = 0;
    unsigned device = 0;
    int playback = 0;
    int kind = -1;
    if (strncmp(name, "controlC", 8) == 0) {
        if (devfs_parse_index(name + 8, &index) < 0)
            return -ENOENT;
        kind = DEVFS_ALSA_CTL;
    } else if (strncmp(name, "pcmC", 4) == 0) {
        const char *p = name + 4;
        if (devfs_parse_index_prefix(&p, &index) < 0 || *p++ != 'D')
            return -ENOENT;
        if (devfs_parse_index_prefix(&p, &device) < 0)
            return -ENOENT;
        if ((*p != 'p' && *p != 'c') || p[1])
            return -ENOENT;
        playback = *p == 'p';
        kind = DEVFS_ALSA_PCM;
    } else {
        return -ENOENT;
    }
    class_device_t *cdev = devfs_alsa_card_get(index);
    if (!cdev)
        return -ENOENT;
    if (kind == DEVFS_ALSA_PCM) {
        uint32_t flags = 0;
        uint32_t need = playback ? A20_AUDIO_PCM_PLAYBACK
                                 : A20_AUDIO_PCM_CAPTURE;
        if (alsa_pcm_device_info(cdev, device, &flags, NULL) < 0 ||
            !(flags & need)) {
            class_device_put(cdev);
            return -ENOENT;
        }
    }
    unsigned class_index = cdev->index;
    int ret = devfs_class_vnode_named(dir, cdev, kind, 0660, name, 0, out);
    if (!ret) {
        devfs_node_t *node = (*out)->fs_data;
        node->alsa_card = index;
        node->alsa_class_index = class_index;
        node->alsa_device = device;
        node->alsa_playback = (uint8_t)playback;
    }
    return ret;
}

static int devfs_lookup(vnode_t *dir, const char *name, vnode_t **out) {
    devfs_node_t *node = (devfs_node_t *)dir->fs_data;
    if (!node || !out) return -ENOENT;
    *out = NULL;

    /* Runtime-created (udev) entries shadow the class-device emulation:
     * on Linux /dev/block/<maj>:<min> etc. are exactly those udev symlinks. */
    const void *key = devfs_parent_key(dir);
    if (key && __atomic_load_n(&g_devfs_dyn_count, __ATOMIC_RELAXED)) {
        uint64_t irq = spin_lock_irqsave(&g_devfs_dyn_lock);
        devfs_dyn_t *d = devfs_dyn_find(key, name);
        if (d)
            refcount_inc(&d->refs);
        spin_unlock_irqrestore(&g_devfs_dyn_lock, irq);
        if (d) {
            vnode_t *vn = devfs_dyn_to_vnode(dir, d);
            devfs_dyn_put(d);
            if (!vn)
                return -ENOMEM;
            *out = vn;
            return 0;
        }
    }

    if (node->kind == DEVFS_ROOT) {
        int static_idx = devfs_static_index_find(name);
        if (static_idx > 0) {
            *out = node_to_vnode((size_t)static_idx);
            return 0;
        }
        class_device_t *cdev = class_device_get_by_name(name);
        if (cdev) {
            int kind = devfs_root_class_kind(cdev);
            if (kind >= 0)
                return devfs_class_vnode(dir, cdev, kind, devfs_class_mode(kind, cdev), out);
        }
        class_device_put(cdev);
    } else if (node->kind == DEVFS_NET_DIR && strcmp(name, "tun") == 0) {
        for (size_t i = 1; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
            if (g_nodes[i].kind == DEVFS_TUN) {
                *out = node_to_vnode(i);
                return 0;
            }
        }
    } else if (node->kind == DEVFS_MISC && strcmp(name, "rtc") == 0) {
        for (size_t i = 1; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
            if (g_nodes[i].kind == DEVFS_RTC && strcmp(g_nodes[i].name, "rtc") == 0) {
                *out = node_to_vnode(i);
                return 0;
            }
        }
    } else if (node->kind == DEVFS_PTS_DIR) {
        for (size_t i = 1; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
            if (g_nodes[i].kind == DEVFS_PTS && strcmp(name, g_nodes[i].name) == 0) {
                *out = node_to_vnode(i);
                return 0;
            }
        }
        /* Beyond the static 0-7 entries: accept any numeric slave name in
         * [0, MAX_PTYS) so ptsname() results stay openable.  Name storage
         * is a static per-index buffer because devfs_release never frees
         * node->name. */
        if (name[0] >= '0' && name[0] <= '9') {
            unsigned idx = 0;
            const char *p = name;
            while (*p >= '0' && *p <= '9') {
                idx = idx * 10 + (unsigned)(*p - '0');
                if (idx >= 64)
                    return -ENOENT;
                p++;
            }
            if (*p != '\0')
                return -ENOENT;
            static char pts_dyn_names[64][4];
            char *stored = pts_dyn_names[idx];
            if (!stored[0]) {
                if (idx >= 10) {
                    stored[0] = (char)('0' + idx / 10);
                    stored[1] = (char)('0' + idx % 10);
                    stored[2] = '\0';
                } else {
                    stored[0] = (char)('0' + idx);
                    stored[1] = '\0';
                }
            }
            devfs_node_t *dynamic = kcalloc(1, sizeof(*dynamic));
            vnode_t *vn = kcalloc(1, sizeof(*vn));
            if (!dynamic || !vn) {
                kfree(dynamic);
                kfree(vn);
                return -ENOMEM;
            }
            dynamic->kind = DEVFS_PTS;
            dynamic->name = stored;
            dynamic->rdev = 0x8000U + idx;
            dynamic->dynamic = 1;
            vn->ino = 0x30000U + idx;
            vn->type = VFS_FT_REGULAR;
            vn->mode = S_IFCHR | 0660;
            vnode_ref_init(vn, 1);
            vn->parent = dir;
            vnode_get(dir);
            vn->fs_data = dynamic;
            vn->ops = &g_devfs_ops;
            *out = vn;
            return 0;
        }
    } else if (node->kind == DEVFS_DRI_DIR) {
        return devfs_lookup_dri(dir, name, out);
    } else if (node->kind == DEVFS_INPUT_DIR) {
        class_device_t *cdev = class_device_get_by_name(name);
        if (cdev && cdev->class_type == DEV_CLASS_INPUT)
            return devfs_class_vnode(dir, cdev, DEVFS_INPUT, 0660, out);
        class_device_put(cdev);
    } else if (node->kind == DEVFS_SND_DIR) {
        return devfs_lookup_snd(dir, name, out);
    } else if (node->kind == DEVFS_BLOCK_DIR || node->kind == DEVFS_CHAR_DIR) {
        uint32_t devt;
        if (devnum_parse(name, &devt)) {
            class_device_t *cdev = class_device_get_by_devt(devt);
            if (cdev) {
                int kind = devfs_numbered_class_kind(node->kind, cdev);
                if (kind >= 0)
                    return devfs_class_vnode(dir, cdev, kind, devfs_class_mode(kind, cdev), out);
            }
            class_device_put(cdev);
        }
    }
    return -ENOENT;
}

static void fill_char_kstat(kstat_t *st, uint64_t rdev) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR | 0600;
    st->st_rdev = rdev;
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_nlink = 1;
    st->st_blksize = 4096;
}

/* Mode for a static device node.
 *
 * A single 0666 default made every hardware and control node world-writable:
 * /dev/kmsg (kernel log), /dev/console, the framebuffer, input evdev nodes,
 * loop disks and /dev/net/tun.  Only the nodes whose semantics are "safe for
 * any process" keep 0666; everything that can read kernel state, inject input,
 * or drive a block device is root-only until the system has a device-group
 * policy.  Dynamic class/socket nodes carry their own owner/mode and are not
 * touched here. */
static uint32_t devfs_static_device_mode(int kind)
{
    switch (kind) {
    case DEVFS_NULL:
    case DEVFS_ZERO:
    case DEVFS_RANDOM:
    case DEVFS_FULL:
    case DEVFS_CTTY:      /* /dev/tty: the caller's own controlling tty */
    case DEVFS_PTMX:      /* slave opened through the pty layer, not by path */
    case DEVFS_NTSYNC:    /* /dev/ntsync: Windows NT sync primitives */
        return 0666;
    case DEVFS_ALSA_TIMER:
        return 0660;
    default:
        return 0600;
    }
}

static int devfs_stat(vnode_t *vn, kstat_t *st) {
    devfs_node_t *node = (devfs_node_t *)vn->fs_data;
    if (!node || !st) return -EINVAL;
    memset(st, 0, sizeof(*st));
    if (node->kind == DEVFS_ROOT || node->kind == DEVFS_MISC ||
        node->kind == DEVFS_SHM_DIR || node->kind == DEVFS_PTS_DIR ||
        node->kind == DEVFS_DRI_DIR || node->kind == DEVFS_SND_DIR ||
        node->kind == DEVFS_INPUT_DIR || node->kind == DEVFS_BLOCK_DIR ||
        node->kind == DEVFS_CHAR_DIR || node->kind == DEVFS_DYN_DIR) {
        st->st_mode = S_IFDIR | 0555;
        st->st_uid = 0;
        st->st_gid = 0;
        st->st_nlink = 2;
        st->st_blksize = 4096;
    } else if (node->kind == DEVFS_DYN_SYMLINK && node->dyn) {
        st->st_mode = S_IFLNK | 0777;
        st->st_size = strlen(node->dyn->target);
        st->st_nlink = 1;
    } else if (node->kind == DEVFS_DYN_SOCKET) {
        st->st_mode = __atomic_load_n(&node->dyn->mode, __ATOMIC_RELAXED);
        st->st_uid = __atomic_load_n(&node->dyn->uid, __ATOMIC_RELAXED);
        st->st_gid = __atomic_load_n(&node->dyn->gid, __ATOMIC_RELAXED);
        st->st_nlink = 1;
    } else if (node->kind == DEVFS_CLASS && node->class_dev) {
        st->st_mode = (node->class_dev->class_type == DEV_CLASS_BLOCK ?
                       S_IFBLK : S_IFCHR) |
                      (class_device_has_file_protocol(node->class_dev) ? 0600 : 0660);
        st->st_rdev = node->rdev;
        st->st_uid = 0;
        st->st_gid = 0;
        st->st_nlink = 1;
        st->st_blksize = 4096;
    } else if (node->kind == DEVFS_LOOP) {
        st->st_mode = S_IFBLK | 0660;
        st->st_rdev = node->rdev;
        st->st_uid = 0;
        st->st_gid = 0;
        st->st_nlink = 1;
        st->st_blksize = 4096;
    } else if (node->kind == DEVFS_LOOP_CTRL) {
        fill_char_kstat(st, node->rdev);
    } else if (node->kind == DEVFS_PTMX) {
        fill_char_kstat(st, node->rdev);
    } else if (node->kind == DEVFS_PTS) {
        fill_char_kstat(st, node->rdev);
    } else {
        fill_char_kstat(st, node->rdev);
    }
    if (node->kind == DEVFS_NULL || node->kind == DEVFS_ZERO) {
        uint64_t flags = spin_lock_irqsave(&g_devfs_birth_lock);
        st->st_atime = st->st_mtime = st->st_ctime = g_devfs_birth[0];
        st->st_atime_nsec = st->st_mtime_nsec = st->st_ctime_nsec = g_devfs_birth[1];
        spin_unlock_irqrestore(&g_devfs_birth_lock, flags);
    }
    /* Static device nodes get their policy here rather than in each branch
     * above, so a newly added kind cannot silently inherit 0666. */
    uint32_t fmt = st->st_mode & S_IFMT;
    if (!node->dynamic && (fmt == S_IFCHR || fmt == S_IFBLK))
        st->st_mode = fmt | devfs_static_device_mode(node->kind);
    st->st_ino = vn->ino;
    return 0;
}

static void devfs_release(vnode_t *vn) {
    devfs_node_t *node = vn ? (devfs_node_t *)vn->fs_data : NULL;
    if (!node || !node->dynamic)
        return;
    if (vn->parent)
        vnode_put(vn->parent);
    class_device_put(node->class_dev);
    devfs_dyn_put(node->dyn);
    kfree(node);
    kfree(vn);
}

/* A backend open failure is not necessarily an allocation failure. The
 * VFS consumes this per-task errno after a NULL vnode->open result. */
static vfile_t *devfs_open_failed(vfile_t *vf, int error) {
    task_t *task = proc_current();
    if (task) task->vfs_open_errno = error;
    vnode_put(vf->vnode);
    vfile_free(vf);
    return NULL;
}

static vfile_t *devfs_open_node(vnode_t *vn, devfs_node_t *node, int flags) {
    if (!node)
        return NULL;

    vfile_t *vf = vfile_alloc();
    if (!vf) return NULL;
    vf->vnode = vn;
    vnode_get(vn);
    vf->flags = flags;
    vfile_ref_init(vf, 1);
    vf->priv = (void *)(intptr_t)node->kind;

    switch (node->kind) {
    case DEVFS_ROOT:
    case DEVFS_MISC: vf->ops = &g_devfs_dir_ops; break;
    case DEVFS_NULL: vf->ops = &g_devfs_null_ops; break;
    case DEVFS_ZERO: vf->ops = &g_devfs_zero_ops; break;
    case DEVFS_RANDOM: vf->ops = &g_devfs_random_ops; break;
    case DEVFS_FULL: vf->ops = &g_devfs_full_ops; break;
    case DEVFS_KMSG: vf->ops = &g_devfs_kmsg_ops; break;
    case DEVFS_CTTY: {
        uint64_t epoch;
        uint32_t id = tty_control_current(&epoch);
        if (!id) return devfs_open_failed(vf, -ENXIO);
        if (id == TTY_CONSOLE_ID) {
            vf->ops = &g_devfs_tty_ops;
            vf->priv = (void *)(intptr_t)DEVFS_TTY;
        } else {
            int idx = (int)id - 2;
            int r = pty_slave_open(idx);
            if (r < 0) return devfs_open_failed(vf, r);
            vf->ops = &g_devfs_pts_ops;
            vf->priv = (void *)(intptr_t)idx;
        }
        tty_control_bind(vf, id, 0, flags | O_NOCTTY);
        if (vf->tty_io_epoch != epoch || tty_control_current(NULL) != id) {
            if (vf->ops->close) vf->ops->close(vf);
            return devfs_open_failed(vf, -ENXIO);
        }
        break;
    }
    case DEVFS_TTY:
        vf->ops = &g_devfs_tty_ops;
        tty_control_bind(vf, TTY_CONSOLE_ID, 0, flags);
        break;
    case DEVFS_RTC:
        if (node->class_dev) {
            class_device_get(node->class_dev);
            vf->priv = node->class_dev;
        }
        vf->ops = node->class_dev ? &g_devfs_rtc_class_ops : &g_devfs_rtc_ops;
        break;
    case DEVFS_FB: {
        int rc = fb_file_open(vf, node->class_dev);
        if (rc < 0) return devfs_open_failed(vf, rc);
        break;
    }
    case DEVFS_TUN:
        vf->ops = &g_tun_ops;
        if (tun_file_open(vf) < 0) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        break;
    case DEVFS_NTSYNC: {
        int rc = ntsync_dev_open(vf);
        if (rc < 0) return devfs_open_failed(vf, rc);
        break;
    }
#if defined(CONFIG_WIFI_RTW89) && defined(CONFIG_DRIVER_DEPLOYMENT_EMBEDDED)
    case DEVFS_WIFI: {
        extern int rtw89_file_open(vfile_t *file);
        if (rtw89_file_open(vf) < 0) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        break;
    }
#endif
    case DEVFS_INPUT:
        if (input_file_open(vf, node->class_dev) < 0) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        break;
    case DEVFS_CLASS:
        if (!node->class_dev || !__atomic_load_n(&node->class_dev->online,
                                                 __ATOMIC_ACQUIRE)) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        class_device_get(node->class_dev);
        vf->priv = node->class_dev;
        if (class_device_has_file_protocol(node->class_dev)) {
            int rc = devfs_protocol_open(vf);
            if (rc < 0) {
                class_device_put(node->class_dev);
                return devfs_open_failed(vf, rc);
            }
        } else {
            vf->ops = &g_devfs_class_ops;
        }
        break;
    case DEVFS_LOOP: {
        int loop_idx = (int)(node->rdev & 0xFF);
        vf->ops = &g_devfs_loop_ops;
        vf->priv = (void *)(intptr_t)(loop_idx + 100);
        break;
    }
    case DEVFS_LOOP_CTRL:
        vf->ops = &g_devfs_loop_ctrl_ops;
        break;
    case DEVFS_PTMX: {
        int pty_idx = pty_alloc_and_open();
        if (pty_idx < 0)
            return devfs_open_failed(vf, pty_idx);
        vf->ops = &g_devfs_ptm_ops;
        vf->priv = (void *)(intptr_t)pty_idx;
        tty_control_bind(vf, TTY_PTY_ID(pty_idx), 1, flags);
        break;
    }
    case DEVFS_PTS_DIR:
        vf->ops = &g_devfs_dir_ops;
        break;
    case DEVFS_DRI_DIR:
        vf->ops = &g_devfs_dir_ops;
        break;
    case DEVFS_INPUT_DIR:
        vf->ops = &g_devfs_dir_ops;
        break;
    case DEVFS_NET_DIR:
        vf->ops = &g_devfs_dir_ops;
        break;
    case DEVFS_BLOCK_DIR:
    case DEVFS_CHAR_DIR:
    case DEVFS_DYN_DIR:
    case DEVFS_DYN_SYMLINK:
        vf->ops = &g_devfs_dir_ops;
        break;
    case DEVFS_DYN_SOCKET:
        return devfs_open_failed(vf, -ENXIO);
    case DEVFS_SND_DIR:
        vf->ops = &g_devfs_dir_ops;
        break;
    case DEVFS_ALSA_CTL: {
        vfile_t *avf = alsa_control_create_vfile_for_card(
            node->alsa_card, node->alsa_class_index);
        if (!avf) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        avf->flags |= (flags & O_NONBLOCK);
        vnode_put(vf->vnode);
        vfile_free(vf);
        avf->vnode = vn;
        vnode_get(vn);
        return avf;
    }
    case DEVFS_ALSA_PCM: {
        vfile_t *avf = alsa_pcm_create_vfile_for_card(
            node->alsa_card, node->alsa_class_index, node->alsa_device,
            node->alsa_playback);
        if (!avf) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        avf->flags |= (flags & O_NONBLOCK);
        vnode_put(vf->vnode);
        vfile_free(vf);
        avf->vnode = vn;
        vnode_get(vn);
        return avf;
    }
    case DEVFS_ALSA_TIMER: {
        vfile_t *avf = alsa_timer_create_vfile();
        if (!avf) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        avf->flags |= (flags & O_NONBLOCK);
        vnode_put(vf->vnode);
        vfile_free(vf);
        avf->vnode = vn;
        vnode_get(vn);
        return avf;
    }
    case DEVFS_DRM: {
        /* Each open of a /dev/dri node creates a fresh DRM context. */
        extern struct vfile *drm_create_vfile(void);
        extern void drm_vfile_set_render_only(struct vfile *vf);
        vfile_t *drm = drm_create_vfile();
        if (!drm) {
            vnode_put(vf->vnode);
            vfile_free(vf);
            return NULL;
        }
        if (node->name && strncmp(node->name, "renderD", 7) == 0)
            drm_vfile_set_render_only(drm);
        /* Adopt the devfs vnode so stat/fstat on the fd works. */
        vnode_put(vf->vnode);
        vfile_free(vf);
        drm->vnode = vn;
        vnode_get(vn);
        return drm;
    }
    case DEVFS_PTS: {
        int pts_idx = (int)(node->rdev & 0xFF);
        int result = pty_slave_open(pts_idx);
        if (result < 0)
            return devfs_open_failed(vf, result);
        vf->ops = &g_devfs_pts_ops;
        vf->priv = (void *)(intptr_t)pts_idx;
        tty_control_bind(vf, TTY_PTY_ID(pts_idx), 0, flags);
        break;
    }
    default:
        return devfs_open_failed(vf, -ENXIO);
    }
    return vf;
}

static vfile_t *devfs_open_vnode(vnode_t *vn, int flags)
{
    return devfs_open_node(vn, vn ? vn->fs_data : NULL, flags);
}

vfile_t *devfs_open_special(vnode_t *vn, uint32_t rdev, int flags)
{
    unsigned type = vn->mode & S_IFMT;
    int error = -ENXIO;
    if (type != S_IFCHR && type != S_IFBLK) goto fail;
    if (vn->mnt && (vn->mnt->flags & VFS_MOUNT_NODEV)) { error = -EACCES; goto fail; }
    if (!rdev) goto fail;
    bool block = type == S_IFBLK;
    if (!block && devnum_major(rdev) == 128 && devnum_minor(rdev) < 64) {
        devfs_node_t node = { .kind = DEVFS_PTS, .rdev = rdev };
        return devfs_open_node(vn, &node, flags);
    }
    for (size_t i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
        if (g_nodes[i].rdev == rdev && (g_nodes[i].kind == DEVFS_LOOP) == block)
            return devfs_open_node(vn, &g_nodes[i], flags);
    }
    class_device_t *dev = class_device_get_by_devt(rdev);
    if (dev) {
        int kind = devfs_numbered_class_kind(block ? DEVFS_BLOCK_DIR : DEVFS_CHAR_DIR, dev);
        if (kind >= 0) {
            devfs_node_t node = { .kind = kind, .class_dev = dev, .name = dev->name, .rdev = rdev };
            vfile_t *vf = devfs_open_node(vn, &node, flags);
            class_device_put(dev);
            return vf;
        }
        class_device_put(dev);
    }
fail:
    if (proc_current()) proc_current()->vfs_open_errno = error;
    return NULL;
}

int devfs_is_char_vfile(vfile_t *vf) {
    return vf && (vf->ops == &g_devfs_null_ops ||
                  vf->ops == &g_devfs_zero_ops ||
                  vf->ops == &g_devfs_random_ops ||
                  vf->ops == &g_devfs_tty_ops ||
                  vf->ops == &g_devfs_stdin_ops ||
                  vf->ops == &g_devfs_stdout_ops ||
                  vf->ops == &g_devfs_stderr_ops ||
                  vf->ops == &g_devfs_rtc_ops ||
                  vf->ops == &g_ntsync_dev_ops ||
                  vf->ops == &g_devfs_class_ops ||
                  vf->ops == &g_devfs_protocol_ops ||
                  (vf->ops && vf->ops->close == devfs_session_close));
}

int devfs_is_tty_vfile(vfile_t *vf) {
    return vf && (vf->ops == &g_devfs_tty_ops ||
                  vf->ops == &g_devfs_stdin_ops ||
                  vf->ops == &g_devfs_stdout_ops ||
                  vf->ops == &g_devfs_stderr_ops);
}

/* Device identities are local to devfs; callers pass pinned vfiles. */
int tty_vfile_get_termios(vfile_t *vf, ktty_termios_t *out) {
    if (tty_control_revoked(vf)) return -EIO;
    if (devfs_is_tty_vfile(vf)) return tty_console_get_termios(out);
    if (vf && (vf->ops == &g_devfs_ptm_ops || vf->ops == &g_devfs_pts_ops))
        return pty_get_termios((int)(intptr_t)vf->priv, out);
    return -ENOTTY;
}
int tty_vfile_set_termios(vfile_t *vf, const ktty_termios_t *in, int action) {
    int r = tty_control_access(vf, 1, 1);
    if (r < 0) return r;
    if (devfs_is_tty_vfile(vf)) return tty_console_set_termios(in, action);
    if (vf && (vf->ops == &g_devfs_ptm_ops || vf->ops == &g_devfs_pts_ops))
        return pty_set_termios((int)(intptr_t)vf->priv, in, action, vf->ops == &g_devfs_ptm_ops);
    return -ENOTTY;
}
int tty_vfile_get_winsize(vfile_t *vf, ktty_winsize_t *out) {
    if (tty_control_revoked(vf)) return -EIO;
    if (devfs_is_tty_vfile(vf)) return tty_console_get_winsize(out);
    if (vf && (vf->ops == &g_devfs_ptm_ops || vf->ops == &g_devfs_pts_ops))
        return pty_get_winsize((int)(intptr_t)vf->priv, out);
    return -ENOTTY;
}
int tty_vfile_set_winsize(vfile_t *vf, const ktty_winsize_t *in) {
    int r = tty_control_access(vf, 1, 1);
    if (r < 0) return r;
    if (devfs_is_tty_vfile(vf)) return tty_console_set_winsize(in);
    if (vf && (vf->ops == &g_devfs_ptm_ops || vf->ops == &g_devfs_pts_ops))
        return pty_set_winsize((int)(intptr_t)vf->priv, in);
    return -ENOTTY;
}
int tty_vfile_flush(vfile_t *vf, int queue) {
    int r = tty_control_access(vf, 1, 1);
    if (r < 0) return r;
    if (devfs_is_tty_vfile(vf)) return tty_console_flush(queue);
    if (vf && (vf->ops == &g_devfs_ptm_ops || vf->ops == &g_devfs_pts_ops))
        return pty_flush((int)(intptr_t)vf->priv, queue, vf->ops == &g_devfs_ptm_ops);
    return -ENOTTY;
}

int devfs_is_zero_vfile(vfile_t *vf) {
    return vf && vf->ops == &g_devfs_zero_ops;
}

bool devfs_write_discards_payload(const vfile_t *vf)
{
    return vf->ops == &g_devfs_null_ops || vf->ops == &g_devfs_zero_ops;
}

vfile_t *devfs_create_stdio(int fd) {
    if (fd == STDIN_FILENO) return &g_stdin_file;
    if (fd == STDOUT_FILENO) return &g_stdout_file;
    if (fd == STDERR_FILENO) return &g_stderr_file;
    return NULL;
}

vnode_t *devfs_mount(void) {
    uint64_t flags = spin_lock_irqsave(&g_devfs_birth_lock);
    if (!g_devfs_birth_initialized) {
        timekeeping_get_realtime(g_devfs_birth);
        g_devfs_birth_initialized = true;
    }
    spin_unlock_irqrestore(&g_devfs_birth_lock, flags);
    tty_console_init();
    devfs_static_index_build();
    memset(&g_stdin_file, 0, sizeof(g_stdin_file));
    refcount_set(&g_stdin_file.ref_count, 999);
    g_stdin_file.ops = &g_devfs_stdin_ops;
    g_stdin_file.flags = O_RDONLY;
    g_stdin_file.priv = (void *)(intptr_t)DEVFS_TTY;
    memset(&g_stdout_file, 0, sizeof(g_stdout_file));
    refcount_set(&g_stdout_file.ref_count, 999);
    g_stdout_file.ops = &g_devfs_stdout_ops;
    g_stdout_file.flags = O_WRONLY;
    g_stdout_file.priv = (void *)(intptr_t)DEVFS_TTY;
    memset(&g_stderr_file, 0, sizeof(g_stderr_file));
    refcount_set(&g_stderr_file.ref_count, 999);
    g_stderr_file.ops = &g_devfs_stderr_ops;
    g_stderr_file.flags = O_WRONLY;
    g_stderr_file.priv = (void *)(intptr_t)DEVFS_TTY;
    tty_control_bind(&g_stdin_file, TTY_CONSOLE_ID, 0, O_NOCTTY);
    tty_control_bind(&g_stdout_file, TTY_CONSOLE_ID, 0, O_NOCTTY);
    tty_control_bind(&g_stderr_file, TTY_CONSOLE_ID, 0, O_NOCTTY);
    pty_init();
    size_t pts_dir_idx = 0;
    size_t dri_dir_idx = 0;
    size_t snd_dir_idx = 0;
    for (size_t i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
        if (g_nodes[i].kind == DEVFS_PTS_DIR) { pts_dir_idx = i; break; }
    }
    for (size_t i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
        if (g_nodes[i].kind == DEVFS_DRI_DIR) { dri_dir_idx = i; break; }
    }
    for (size_t i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
        if (g_nodes[i].kind == DEVFS_SND_DIR) { snd_dir_idx = i; break; }
    }
    size_t net_dir_idx = 0;
    for (size_t i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
        if (g_nodes[i].kind == DEVFS_NET_DIR) { net_dir_idx = i; break; }
    }
    for (size_t i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
        memset(&g_vnodes[i], 0, sizeof(g_vnodes[i]));
        g_vnodes[i].ino = i + 1;
    g_vnodes[i].type = (g_nodes[i].kind == DEVFS_ROOT || g_nodes[i].kind == DEVFS_MISC
                         || g_nodes[i].kind == DEVFS_SHM_DIR || g_nodes[i].kind == DEVFS_PTS_DIR
                         || g_nodes[i].kind == DEVFS_DRI_DIR || g_nodes[i].kind == DEVFS_SND_DIR
                         || g_nodes[i].kind == DEVFS_INPUT_DIR
                         || g_nodes[i].kind == DEVFS_BLOCK_DIR
                         || g_nodes[i].kind == DEVFS_CHAR_DIR
                         || g_nodes[i].kind == DEVFS_NET_DIR)
                     ? VFS_FT_DIR : VFS_FT_REGULAR;
        g_vnodes[i].mode = (g_vnodes[i].type == VFS_FT_DIR)
            ? (S_IFDIR | 0555)
            : ((g_nodes[i].kind == DEVFS_LOOP ? S_IFBLK : S_IFCHR) |
               devfs_static_device_mode(g_nodes[i].kind));
        vnode_ref_init(&g_vnodes[i], 1);
        g_vnodes[i].parent = (i == 0) ? &g_vnodes[0] : &g_vnodes[0];
        if (g_nodes[i].kind == DEVFS_RTC && strcmp(g_nodes[i].name, "rtc") == 0)
            g_vnodes[i].parent = &g_vnodes[1];
        if (g_nodes[i].kind == DEVFS_PTS)
            g_vnodes[i].parent = &g_vnodes[pts_dir_idx];
        if (g_nodes[i].kind == DEVFS_TUN)
            g_vnodes[i].parent = &g_vnodes[net_dir_idx];
        if (g_nodes[i].kind == DEVFS_DRM)
            g_vnodes[i].parent = &g_vnodes[dri_dir_idx];
        if (g_nodes[i].kind == DEVFS_ALSA_CTL ||
            g_nodes[i].kind == DEVFS_ALSA_PCM ||
            g_nodes[i].kind == DEVFS_ALSA_TIMER)
            g_vnodes[i].parent = &g_vnodes[snd_dir_idx];
        g_vnodes[i].fs_data = &g_nodes[i];
        g_vnodes[i].ops = &g_devfs_ops;
    }
    return &g_vnodes[0];
}
