#ifndef _VFS_H
#define _VFS_H

#include "core/types.h"
#include "core/consts.h"
#include "core/refcount.h"
#include "core/sync.h"
#include "fs/file.h"

/* ============================================================
 * VFS — Virtual Filesystem Switch
 * Inspired by Linux VFS and RocketOS fs design.
 * Provides a unified interface over ramfs and FAT32 mounts.
 * ============================================================ */

/* File types */
#define VFS_FT_UNKNOWN   0
#define VFS_FT_REGULAR   1
#define VFS_FT_DIR       2
#define VFS_FT_SYMLINK   3
#define VFS_FT_FIFO      4
#define VFS_FT_SPECIAL   5 /* device or Unix socket, distinguished by mode */

/* Symlink loop limit (Linux MAX_SYMLINKS) */
#define MAX_SYMLINKS 40

/* openat2 resolve flags (Linux ABI) */
#define RESOLVE_NO_XDEV            0x01
#define RESOLVE_NO_MAGICLINKS      0x02
#define RESOLVE_NO_SYMLINKS        0x04
#define RESOLVE_BENEATH            0x08
#define RESOLVE_IN_ROOT            0x10
#define RESOLVE_CACHED             0x20

/* renameat2 flags */
#define RENAME_NOREPLACE           0x01
#define RENAME_EXCHANGE            0x02
#define RENAME_WHITEOUT            0x04

/* Linux struct open_how layout */
struct open_how {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
    uint64_t __padding[8];
};

/* Filesystem type IDs */
#define FS_TYPE_RAMFS    1
#define FS_TYPE_FAT32    2
#define FS_TYPE_EXT4     3
#define FS_TYPE_PROCFS   4
#define FS_TYPE_DEVFS    5
#define FS_TYPE_CGROUP   6
#define FS_TYPE_SYSFS    7
#define FS_TYPE_NTFS     8
#define FS_TYPE_ISOFS    9
#define FS_TYPE_UXFS    10
#define FS_TYPE_LITTLEFS 11
#define FS_TYPE_BTRFS    12

/* ---- Forward declarations ---- */
struct vnode;
struct vfile;
struct vfs_ops;
struct vnode_ops;
struct mount;
struct page_cache_page;
struct readiness_source;
struct task_t;

struct bcache;
struct block_dev;

/* ---- stat structure (Linux compatible) ---- */
typedef struct kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
    uint64_t st_atime;
    uint64_t st_atime_nsec;
    uint64_t st_mtime;
    uint64_t st_mtime_nsec;
    uint64_t st_ctime;
    uint64_t st_ctime_nsec;
} kstat_t;

/* Filesystem-wide statistics, independent of userspace ABI layout. */
typedef struct kstatfs {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint64_t f_fsid;
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
} kstatfs_t;

/* ---- Mode bits ---- */
#define S_IFMT   0170000
#define S_IFREG  0100000
#define S_IFIFO  0010000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFBLK  0060000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000
#define S_IRUSR  0400
#define S_IWUSR  0200
#define S_IXUSR  0100
#define S_IRGRP  0040
#define S_IWGRP  0020
#define S_IXGRP  0010
#define S_IROTH  0004
#define S_IWOTH  0002
#define S_IXOTH  0001
#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000

/* ---- Vnode operations ---- */
typedef struct vnode_ops {
    int     (*lookup)(struct vnode *dir, const char *name, struct vnode **out);
    int     (*create)(struct vnode *dir, const char *name, int mode, struct vnode **out);
    int     (*mkdir)(struct vnode *dir, const char *name, int mode);
    int     (*unlink)(struct vnode *dir, const char *name);
    int     (*rmdir)(struct vnode *dir, const char *name);
    int     (*rename)(struct vnode *old_dir, const char *old_name,
                      struct vnode *new_dir, const char *new_name,
                      unsigned int flags);
    int     (*link)(struct vnode *dir, const char *name, struct vnode *target);
    int     (*symlink)(struct vnode *dir, const char *name, const char *target);
    int     (*readlink)(struct vnode *vn, char *buf, size_t sz);
    int     (*stat)(struct vnode *vn, kstat_t *st);
    int     (*statfs)(struct vnode *vn, kstatfs_t *st);
    int     (*truncate)(struct vnode *vn, size_t size);
    int     (*readpage)(struct vnode *vn, uint64_t index,
                        void *data, size_t len);
    /* Optional contiguous read used by private file fault-around.  The
     * destination is linear even though page-cache frames are not, allowing
     * a filesystem to merge adjacent disk blocks into one device request. */
    int     (*readpages)(struct vnode *vn, uint64_t index,
                         void *data, size_t len);
    int     (*writepage)(struct vnode *vn, uint64_t index,
                         const void *data, size_t len);
    /* Optional contiguous writeback used by the buffered page cache.  The
     * input is a linear window beginning at @index, so filesystems can update
     * one inode/extent snapshot and submit a bounded multi-block request
     * instead of repeating the complete writepage path for every 4 KiB. */
    int     (*writepages)(struct vnode *vn, uint64_t index,
                          const void *data, size_t len);
    /* Optional per-vnode durable flush.  A filesystem provides this to scope
     * fsync() to its own data and metadata instead of flushing the whole
     * mount's block cache.  NULL means the VFS falls back to a full mount
     * block-cache sync. */
    int     (*sync_vnode)(struct vnode *vn);
    int     (*chmod)(struct vnode *vn, int mode);
    int     (*chown)(struct vnode *vn, int uid, int gid);
    /* A NULL atime or mtime leaves that timestamp unchanged. */
    int     (*set_times)(struct vnode *vn, const uint64_t atime[2],
                        const uint64_t mtime[2], const uint64_t ctime[2]);
    /* Optional on-disk extended attributes.  A filesystem that provides these
     * only needs to handle the names it can store durably; returning
     * -EOPNOTSUPP makes the VFS fall back to its volatile table for that name,
     * which is how e.g. trusted.* keeps working on a filesystem that only
     * persists user.* and POSIX ACLs.  @name is the full "user.foo" spelling. */
    int     (*xattr_get)(struct vnode *vn, const char *name,
                         void *value, size_t size);
    int     (*xattr_set)(struct vnode *vn, const char *name,
                         const void *value, size_t size, int flags);
    int     (*xattr_list)(struct vnode *vn, char *list, size_t size);
    int     (*xattr_remove)(struct vnode *vn, const char *name);
    struct vfile *(*open)(struct vnode *vn, int flags);
    void    (*release)(struct vnode *vn);
    /* Optional fdatasync/O_DSYNC operation. Falls back to sync_vnode. */
    int     (*sync_data_vnode)(struct vnode *vn);
    /* Regular-file size is kept current on the canonical vnode, including
     * buffered growth. Mapped faults can check EOF without calling stat. */
    bool    regular_size_authoritative;
    int (*mknod)(struct vnode *dir, const char *name, int mode, uint32_t rdev, struct vnode **out);
} vnode_ops_t;

/*
 * VFS_OPEN_DISPATCH_CONTRACT:
 * - vfs_open() resolves, creates, validates permissions, truncates if needed,
 *   then calls vn->ops->open().
 * - Filesystem-specific open helpers live in their vnode ops table. Adding a
 *   filesystem must not require adding an FS_TYPE_* branch to vfs_open().
 */

/* ---- File operations ---- */
typedef struct vfile_ops {
    int     (*read)(struct vfile *vf, char *buf, size_t count);
    int     (*write)(struct vfile *vf, const char *buf, size_t count);
    long    (*lseek)(struct vfile *vf, long offset, int whence);
    int     (*readdir)(struct vfile *vf, void *dirp, size_t count);
    int     (*ioctl)(struct vfile *vf, unsigned long req, void *arg);
    int     (*poll)(struct vfile *vf, short events);
    size_t  (*poll_sources)(struct vfile *vf, short events,
                            struct readiness_source *sources, size_t max);
    /* Per-open-file durability commit (littlefs syncs files, not inodes).
     * NULL falls back to the vnode/mount flush in vfs_fsync_vfile. */
    int     (*sync)(struct vfile *vf);
    int     (*close)(struct vfile *vf);
    int64_t (*mmap)(struct vfile *vf, uint64_t addr, size_t len, int prot,
                    int flags, uint64_t offset);
    /* With a referenced file and unchanged events, poll_sources always
     * returns the same queues, keys and deadlines. */
    bool poll_sources_fixed;
    /* Stable, untimed sources that publish every transition into
     * readiness, including errors and hangup, through notification wakes.
     * Return zero for files without complete notification coverage. */
    size_t (*poll_notify_sources)(struct vfile *vf, short events,
                                   struct readiness_source *sources, size_t max);
} vfile_ops_t;

/*
 * vnode lifetime invariants:
 * - A vnode reference keeps the in-memory inode and fs_data alive. Filesystems
 *   return referenced vnodes to VFS callers; every successful lookup/open helper
 *   documents who consumes or releases that reference.
 * - Parent, mount root, dcache, open vfile, and temporary path-walk users are
 *   separate reference owners. Dcache invalidation, unmount, unlink, and rename
 *   must release exactly the references they acquired.
 * - Direct ref_count edits are legacy. New code uses vnode_get()/vnode_put(),
 *   and existing direct edits must be treated as bugs to remove, not patterns to
 *   copy.
 */
typedef struct vnode {
    uint64_t        ino;            /* inode number */
    /* Non-reused identity assigned once when the vnode is initialised.
     * Security policy anchors (Landlock) bind to (generation, mnt_id, ino) so
     * an inode number recycled by the filesystem cannot inherit a stale rule. */
    uint64_t        generation;
    int             type;           /* VFS_FT_* */
    uint32_t        mode;           /* permissions */
    uint32_t        uid;
    uint32_t        gid;
    size_t          size;
    refcount_t      ref_count;
    struct vnode   *parent;
    struct mount   *mnt;            /* which mount owns this */
    void           *fs_data;        /* fs-private data */
    vnode_ops_t    *ops;
    struct page_cache_page *cache_pages;
    struct page_cache_page *cache_dirty_pages;
    struct page_cache_page *cache_dirty_tail;
    struct page_cache_page *cache_dirty_root;
    /* Serializes buffered writes against each other so size/offset updates
     * and page-cache insertion stay consistent for one file.  Per-vnode on
     * purpose: the previous fixed array of 64 hash-bucket mutexes made any
     * two hash-colliding unrelated files block each other.  Lifetime is the
     * vnode itself — an in-progress writer holds a vnode reference through
     * its open vfile, so the lock cannot be freed under a waiter. */
    mutex_t         write_lock;
    /* Number of live MAP_SHARED file VMAs backing this vnode.  The VFS read
     * and fsync paths use this to skip the global dirty-bit harvest scan
     * entirely when the vnode has no shared file mappings.  Updated with
     * release semantics from VMA create/fork/split (vnode_get sites) and
     * VMA teardown (vma_release_file/vnode_put); readers use acquire loads. */
    int             shared_file_maps;
    /* Number of live MAP_SHARED file VMAs with write capability (max_prot & PROT_WRITE). */
    int             shared_write_maps;
    /* Serializes memfd/ramfs seal updates against writable MAP_SHARED admission
     * and VMA refcount transitions. Pure leaf lock (ordered after mm->lock). */
    spinlock_t      seal_lock;
    int             seals;
    /* Link-class markers for symlink vnodes, set by the filesystem that
     * creates them.  Magic links jump to kernel-internal objects instead of
     * resolving through normal path text; openat2 RESOLVE_NO_MAGICLINKS must
     * refuse to traverse them. */
    uint32_t        link_flags;
#ifndef CONFIG_NOMMU
    /* Odd while a VFS resize is in progress under write_lock. */
    uint32_t        file_resize_seq;
    bool            has_file_mappings;
#endif
    /* Sticky until vnode reclamation: a write-permitted shared leaf can
     * retain a hardware dirty bit after mprotect removes VM_WRITE. */
    bool            shared_file_write_seen;
    bool            fs_verity; /* file content is sealed by fs-verity */
    bool            fs_readonly; /* inode belongs to a read-only filesystem subtree */
} vnode_t;

#define VNODE_MAGICLINK 0x1u    /* /proc/<pid>/fd/N style jump link */

static inline void vnode_shared_map_inc(vnode_t *vn)
{
    if (vn)
        __atomic_fetch_add(&vn->shared_file_maps, 1, __ATOMIC_RELEASE);
}

static inline void vnode_shared_map_dec(vnode_t *vn)
{
    if (vn)
        __atomic_fetch_sub(&vn->shared_file_maps, 1, __ATOMIC_RELEASE);
}

static inline void vnode_shared_write_map_inc(vnode_t *vn)
{
    if (!vn)
        return;
    uint64_t f = spin_lock_irqsave(&vn->seal_lock);
    vn->shared_write_maps++;
    spin_unlock_irqrestore(&vn->seal_lock, f);
}

static inline void vnode_shared_write_map_dec(vnode_t *vn)
{
    if (!vn)
        return;
    uint64_t f = spin_lock_irqsave(&vn->seal_lock);
    vn->shared_write_maps--;
    spin_unlock_irqrestore(&vn->seal_lock, f);
}

/*
 * vfile lifetime invariants:
 * - vfile objects represent global open-file entries. Process-local fdtable
 *   slots hold references to those global entries; dup/fork/share operations add
 *   references, and close/exec/exit paths drop them.
 * - Temporary kernel users must obtain a reference with vfs_get_file_ref() or an
 *   equivalent helper and release it with vfs_put_file_ref() before returning.
 * - The final vfile reference owns calling the file close op, releasing private
 *   data, dropping the vnode reference, and freeing the vfile storage.
 * - VFS_REFCOUNT_HELPER_CONTRACT: direct ref_count edits are legacy. New code
 *   uses vfile_ref_init(), vfile_get(), and vfile_put_ref_only() instead of
 *   open-coding reference changes.
 */
typedef struct vfile {
    vnode_t        *vnode;
    uint64_t        identity;
    /* Immutable A20 envelope object class. Zero means an ordinary FILE unless
     * the vfile's operations identify a socket. Set before fdtable publish;
     * it follows the open-file object across dup/fork and is never cleared by
     * closing one descriptor alias. */
    uint8_t         envelope_kind;
    uint8_t         envelope_shadowed; /* sticky after a successful grant */
    uint8_t         mount_open_counted;
    uint8_t         shutdown_registered;
    uint8_t         shutdown_deferred_close;
    uint8_t         backend_close_done;
    uint8_t         finalize_started;
    uint8_t         close_attempt_sent;
    uint8_t         close_attempt_acked;
    uint8_t         close_attempt_retry_safe;
    /* Set only when the peer retains accepted close outcomes until an
     * explicit CLOSE_CONFIRM. Token-only peers may receive tokenized CLOSE
     * requests, but cannot safely retry an ambiguous outcome. */
    uint8_t         close_token_capable;
    uint8_t         shutdown_shard;
    uint32_t        backend_close_state;
    mutex_t         backend_close_lock;
    struct vfile   *shutdown_next;
    struct vfile   *shutdown_prev;
    int             flags;
    unsigned        fd_slots;       /* descriptor slots, excluding temporary pins */
    size_t          offset;
    mutex_t         offset_lock;
    refcount_t      ref_count;
    int             owner_type;
    int             owner_pid;
    int             owner_signal;
    int             seals;
    int             lease;
    uint64_t        rw_hint;
    char            path[MAX_PATH_LEN];
    vfile_ops_t    *ops;
    void           *priv;           /* fs/pipe private data */
    /* Immutable binding for this open file; dup/fork share the same epoch.
     * A virtual hangup revokes old slave/console files without revoking a
     * newly opened file on the same device. */
    uint32_t        tty_id;
    uint32_t        tty_master;
    uint64_t        tty_io_epoch;
    /* Remote filesystem OPEN retaining an unlinked endpoint inode. */
    struct vfile   *backing_open;
} vfile_t;

/* Read the combined seal mask for an open file and its backing vnode. */
static inline int vfile_get_seals(const vfile_t *vf)
{
    if (!vf)
        return 0;
    int s = __atomic_load_n(&vf->seals, __ATOMIC_ACQUIRE);
    if (vf->vnode)
        s |= __atomic_load_n(&vf->vnode->seals, __ATOMIC_ACQUIRE);
    return s;
}

/*
 * VFS_DCACHE_MOUNT_VNODE_INVARIANT:
 * - mount.root owns a persistent vnode reference until vfs_umount() releases it.
 * - dcache entries own references inserted by vfs_dcache_insert() and must drop
 *   them on explicit invalidation, global invalidation, eviction, rename, unlink,
 *   symlink replacement, rmdir, and unmount.
 * - vnode.parent owns a parent reference for non-root synthetic vnodes; release
 *   paths must put exactly that reference. Root parent/self cycles are forbidden
 *   unless the filesystem release path explicitly avoids putting self.
 * - path walking owns temporary references only; symlink expansion must preserve
 *   parent/current refs across restart and drop all abandoned refs on errors.
 */

/* ---- Mount point ----
 *
 * A mount is an object with a real position in a tree: mnt_parent and mnt_mp
 * say where it is attached (mnt_mp is the vnode inside mnt_parent that this
 * mount covers, and the mount holds a reference on it), while path[] keeps
 * the flattened namespace-visible spelling that path resolution matches on.
 * Both are maintained because they answer different questions: the tree is
 * the authority for lifetime and parentage (umount busy checks, pivot_root,
 * mountinfo parent ids), and the path is the authority for "which mount does
 * this absolute path resolve in".
 *
 * detached marks a mount that pivot_root has cut out of the tree.
 * It stays in the table so mountinfo can still report it, but no path
 * resolves through it any more -- which is exactly Linux's post-pivot
 * property: the old root is unreachable by path and reachable only through
 * an already-open file descriptor.
 */
typedef struct mount {
    int             type;           /* FS_TYPE_* */
    int             flags;
    char            path[MAX_PATH_LEN];
    char            dev[64];        /* device/source name */
    char            fstype[32];     /* filesystem type string */
    char            opts[256];      /* mount options */
    vnode_t        *root;           /* root vnode of this mount */
    void           *fs_data;
    /* Number of namespace entries which depend on this source mount.  The
     * source entry owns one hold; each copied-namespace entry keeps an
     * explicit shared_source pointer and contributes another hold. */
    int             ns_users;
    struct mount   *shared_source;  /* non-NULL only on a namespace copy */
    int             teardown_running; /* protected by the mount-table lock */
    int             publish_ready; /* fields/tree are initialized for lookup */
    /* Graveyard link: after umount the object stays allocated (vnode->mnt,
     * dcache and quota caches may still point at it) until its namespace is
     * torn down. */
    struct mount   *dead_next;

    /* ---- tree position and root pinning ---- */
    struct mount   *mnt_parent;     /* NULL: namespace root */
    vnode_t        *mnt_mp;         /* mountpoint vnode inside mnt_parent */
    struct mount   *mnt_child;      /* first child mount */
    struct mount   *mnt_sibling;    /* next sibling of the same parent */
    /* 1 while the mount is in its namespace table, 0 after umount. */
    int             attached;
    /* Processes using this mount as their root, plus the namespace table's
     * own reference -- so the value is >= 1 for any attached mount.  umount
     * refuses to drop a mount that is somebody's root unless MNT_DETACH. */
    int             root_users;
    /* Processes whose current working directory lives in this mount.  A
     * second umount reason: unmounting the filesystem a process is standing
     * in would leave its cwd naming a path that resolves nowhere. */
    int             cwd_users;
    /* Number of live open-file objects whose vnode belongs to this mount.
     * Descriptor dup/fork aliases share one vfile and count once. */
    unsigned int    open_vfiles;
    /* Stable identity within the namespace, reported as the mount id by
     * /proc/self/mountinfo and statmount(2). */
    uint32_t        mnt_id;
    /* Namespace lifetime state is separate from Linux MS_* flags. In
     * particular MS_NOSUID == 2 must never hide a live mount from lookup. */
    unsigned int    detached;
    /* Live dcache entries referencing this mount (maintained under
     * g_dcache_lock), allowing unmount to skip or bound dcache teardown. */
    unsigned int    dcache_entries;
} mount_t;

/* mount_t::flags bits.  The low four are deliberately identical to Linux's
 * MS_RDONLY/MS_NOSUID/MS_NODEV/MS_NOEXEC so mount(2) and fsmount(2) flags can
 * be masked straight in.  They are security attributes, not namespace state:
 * every mount-creating path must preserve them and every VFS check that can
 * cross the mount boundary must consult them. */
#define VFS_MOUNT_RDONLY  0x1
#define VFS_MOUNT_NOSUID  0x2
#define VFS_MOUNT_NODEV   0x4
#define VFS_MOUNT_NOEXEC  0x8
#define VFS_MOUNT_ATTR_MASK \
    (VFS_MOUNT_RDONLY | VFS_MOUNT_NOSUID | VFS_MOUNT_NODEV | VFS_MOUNT_NOEXEC)
/* VFS_MOUNT_NS_SHARED (object lifetime) is defined in fs/vfs/mount.h. */

/* ---- Open file table (global) ---- */
#define VFS_MAX_OPEN   8192

/* ---- Kernel directory entry wire format used by VFS readdir callbacks. ---- */
typedef struct vfs_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[1];           /* variable length */
} __attribute__((packed)) vfs_dirent64_t;

/* ============================================================
 * VFS API
 * ============================================================ */

void     vfs_init(void);

/* Path resolution */
void     vnode_ref_init(vnode_t *vn, int refs);
size_t   vnode_live_count(void);
void     vnode_get(vnode_t *vn);
int      vnode_get_unless_zero(vnode_t *vn);
int      vnode_ref_read(vnode_t *vn);
void     vnode_put(vnode_t *vn);
void     vfile_ref_init(vfile_t *vf, int refs);
void     vfile_get(vfile_t *vf);
int      vfile_ref_read(vfile_t *vf);
int      vfile_put_ref_only(vfile_t *vf);
void     vfile_finalize_done(void);
int      vfile_shutdown_snapshot_begin(void);
vfile_t *vfile_shutdown_snapshot_at(int index);
void     vfile_shutdown_snapshot_end(void);
int      vfile_shutdown_close_mounted(void);
int      vfile_backend_close(vfile_t *vf);
vnode_t *vfs_resolve(const char *path);
vnode_t *vfs_resolve_at(const char *path, const char *cwd);
vnode_t *vfs_resolve_no_follow(const char *path);
vnode_t *vfs_resolve_no_follow_final(const char *path);
vnode_t *vnode_lookup_path(mount_t *mnt, const char *path);
vnode_t *vnode_lookup_path_openat2(const char *path,
                                   const char *start,
                                   const char *root_path,
                                   uint64_t resolve,
                                   char *resolved_out,
                                   size_t resolved_out_sz,
                                   int *lookup_err);
/* Error from the last failed path resolution on this task (per-task slot;
 * the boot path with no current task falls back to a static). */
int  vfs_lookup_errno(void);
void vfs_set_lookup_errno(int err);

/* Resolve a "/proc/<pid|self>/fd/<n>" path to the target task and fd. */
int vfs_proc_fd_target(const char *path, struct task_t **task_out, int *fd_out);

/* ---- per-process root / cwd references ---------------------------------
 * These own the vnode and mount references behind task->fs.  They are the
 * only writers of those fields, so the flattened cwd[]/root_path[] strings
 * and the objects they name cannot drift apart. */
void  vfs_task_root_set(struct task_t *t, struct mount *mnt, struct vnode *vn,
                        const char *root_path);
void  vfs_task_cwd_set(struct task_t *t, struct vnode *vn,
                       const char *visible_cwd);
void  vfs_task_fs_pins_release(struct task_t *t);
struct mount *vfs_task_root_mount(struct task_t *t);
/* Copy @src's root/cwd references into @dst (fork/clone). */
void  vfs_task_fs_pins_copy(struct task_t *dst, const struct task_t *src);
/* Render a global VFS path in the reader's root. Returns @physical or a
 * string in @visible; NULL means the output buffer is too short. */
const char *vfs_chroot_visible_path(struct task_t *reader, const char *physical,
                                   char *visible, size_t visible_sz);

/* File operations */
int      vfs_open(const char *path, int flags, int mode);
int      vfs_close(int fd);

/* Open an already-referenced vnode as a new vfile.  Takes ownership of the
 * caller's @vn reference on success (like vfs_open's path resolution) and
 * installs a global fd.  Returns the global fd or a negative errno. */
int      vfs_open_vnode(struct vnode *vn, int flags);
int      vfs_read(int fd, char *buf, size_t count);
int      vfs_write(int fd, const char *buf, size_t count);
int      vfs_read_file(vfile_t *vf, char *buf, size_t count);
struct vfs_read_staging {
    char *buffer;
    size_t copied;
};
/* With offset_locked or a private position, a resident prefix may go
 * directly into buf. The caller copies the staged remainder out. */
int      vfs_read_user(vfile_t *vf, char *buf, size_t count, bool offset_locked,
                        size_t *position, struct vfs_read_staging *staging);
bool     vfs_pread_uses_page_cache(const vfile_t *vf);
int      vfs_write_file(vfile_t *vf, const char *buf, size_t count);
int      vfs_write_file_progress(vfile_t *vf, const char *buf, size_t count, bool written);
int      vfs_kernel_write_file(vfile_t *vf, const char *buf, size_t count);
int      vfs_kernel_write(int fd, const char *buf, size_t count);
int      vfs_check_fsize_growth(vnode_t *vn, uint64_t size);
int      vfs_pread(int fd, char *buf, size_t count, uint64_t offset);
int      vfs_pread_file(vfile_t *vf, char *buf, size_t count, uint64_t offset);
int      vfs_sendfile(vfile_t *in, vfile_t *out, long *offset, size_t count);
int      vfs_pwrite_file(vfile_t *vf, const char *buf, size_t count, uint64_t offset);
long     vfs_lseek(int fd, long offset, int whence);
long     vfs_lseek_vfile(vfile_t *vf, long offset, int whence);
int      vfs_getdents64(int fd, void *dirp, size_t count);
int      vfs_getdents64_vfile(vfile_t *vf, void *dirp, size_t count);
int      vfs_ioctl(int fd, unsigned long req, void *arg);
int      vfs_ioctl_vfile(vfile_t *vf, unsigned long req, void *arg);
int      vfs_sync(void);
/* System restart/poweroff transaction. Unlike vfs_sync(), this closes global
 * write admission, pins all mount namespaces, persists clean filesystem state
 * and keeps the system quiesced once its commit phase begins. */
int      vfs_system_shutdown(void);
int      vfs_fsync(int fd);
int      vfs_fsync_vfile(vfile_t *vf);
int      vfs_fdatasync(int fd);
int      vfs_poll_events(int fd, short events);
int      vfs_poll_file(vfile_t *vf, short events);
int      vfs_file_is_pollable(vfile_t *vf);

/* Directory operations */
int      vfs_mkdir(const char *path, int mode);
int      vfs_dirfd_path(int dirfd, char *out, size_t outsz);
int      vfs_unlink(const char *path);
int      vfs_rmdir(const char *path);
int      vfs_rename(const char *old, const char *newpath);
int      vfs_rename_flags(const char *old, const char *newpath, unsigned int flags);
int      vfs_stat(const char *path, kstat_t *st);
int      vfs_statx(const char *path, kstat_t *st, unsigned int mask, int sync_hint);
int      vfs_fstatx(int dirfd, const char *path, kstat_t *st, int flags, unsigned int mask);
typedef struct { uint64_t value, mask; } vfs_stat_attrs_t;
int      vfs_path_stat_attrs(const char *path, kstat_t *st, int flags, vfs_stat_attrs_t *attrs);
int      vfs_fd_stat_attrs(int fd, kstat_t *st, vfs_stat_attrs_t *attrs);
int      vfs_fstat(int fd, kstat_t *st);
int      vfs_vfile_stat(vfile_t *vf, kstat_t *st);
int      vfs_statfs(vnode_t *vn, kstatfs_t *st);
int      vfs_fstatat(int dirfd, const char *path, kstat_t *st, int flags);
int      vfs_faccessat(int dirfd, const char *path, int mode);
int      vfs_faccessat2(int dirfd, const char *path, int mode, int flags);
int      vfs_chmodat(int dirfd, const char *path, int mode, int flags);
int      vfs_fchmod(int fd, int mode);
int      vfs_openat2(int dirfd, const char *path, int flags, int mode, uint64_t resolve);
/* Open @path relative to a held directory reference and return a held vfile
 * reference instead of publishing an fd.  A NULL @dir starts at the caller's
 * cwd, exactly like AT_FDCWD.  Resolution, access checks, mount policy,
 * Landlock, create/truncate and FIFO rendezvous are the same as vfs_openat2;
 * the caller owns the returned reference and must drop it with
 * vfs_put_file(). */
int      vfs_open_ref(vfile_t *dir, const char *path, int flags, int mode,
                      uint64_t resolve, vfile_t **out);
/* Resolve @path relative to @dir (or the cwd) into the canonical absolute
 * spelling used by mutation entry points.  An absolute @path ignores @dir.
 * With @root_bounded, a relative path against a directory capability outside
 * the caller's chroot is rejected instead of re-rooted; this matches
 * syscall_path_at() for creation paths while the plain join keeps the
 * historical dirfd spelling for unlink/rename/link. */
int      vfs_path_at_ref(vfile_t *dir, const char *path, char *out,
                         size_t outsz, bool root_bounded);
int      vfs_chownat(int dirfd, const char *path, int uid, int gid, int flags);
int      vfs_fchown(int fd, int uid, int gid);
int      vfs_utimensat(int dirfd, const char *path, const uint64_t times[4], int flags);
int      vfs_futimens(int fd, const uint64_t times[4]);

/* times[4] is {atime_sec, atime_nsec, mtime_sec, mtime_nsec}; a sentinel in
 * an nsec slot means "take the clock" resp. "leave this field unchanged". */
#define LINUX_UTIME_NOW  0x3fffffffULL
#define LINUX_UTIME_OMIT 0x3ffffffeULL

/* fileattr (LoongArch file_getattr/file_setattr core).  The opaque 10-word
 * layout matches Linux struct fileattr (uapi/linux/fs.h). */
typedef struct a20_fileattr {
    uint32_t valid;
    uint32_t flags;
    uint32_t fsx_xflags;
    uint32_t fspare;
    uint32_t gfs2_acl;
    uint32_t version;
    uint32_t flags_mask;
    uint32_t flags_ro;
    uint32_t xflags_mask;
    uint32_t xflags_ro;
} a20_fileattr_t;
void     vfs_fileattr_init(a20_fileattr_t *fa);
void     vfs_fileattr_get(a20_fileattr_t *fa);
int      vfs_fileattr_set(const a20_fileattr_t *fa);
int      vfs_readlinkat(int dirfd, const char *path, char *buf, size_t sz);
int      vfs_link(const char *oldpath, const char *newpath);
int      vfs_symlink(const char *target, const char *linkpath);

/* Working directory */
int      vfs_chdir(const char *path);
int      vfs_getcwd(char *buf, size_t size);

/* Mount */
int      vfs_mount(const char *dev, const char *path, const char *fstype, int flags, const char *data);
int      vfs_mount_bc(const char *path, const char *fstype, struct bcache *bc);
/* littlefs (power-loss resilient embedded FS, kernel/external/littlefs) */
struct bcache;
vnode_t *littlefs_mount(struct bcache *bc);
void     littlefs_unmount(vnode_t *root);

int      vfs_mount_bc_flags(const char *path, const char *fstype,
                            struct bcache *bc, int flags, const char *data);
int      vfs_umount(const char *path);

/* Pipe */
int      vfs_pipe(int pipefd[2]);
vfile_t *vfs_open_path(vnode_t *vn, int flags);
int      vfs_mknod(const char *path, int mode, uint32_t rdev);

/* fd resolution goes through the calling task's files_struct (fs/fdtable.c);
 * the fd get/put helpers are declared in fs/file.h. */
int      vfs_fcntl(int fd, int cmd, long arg);
int      vfs_fcntl_vfile(vfile_t *vf, int cmd, long arg);
int      vfs_flock(int fd, int operation);
bool     vfs_has_process_locks(void);
void     vfs_release_process_locks(int pid);
void     vfs_release_process_file_locks(vfile_t *vf, int pid);

/* Truncate */
int      vfs_truncate(const char *path, size_t size);
int      vfs_truncate_vnode(vnode_t *vn, size_t size);
int      vfs_ftruncate(int fd, size_t size);

/* Already-held open-instance variants.  These are the same operations the fd
 * entry points perform after resolving the descriptor, without borrowing a
 * descriptor slot.  @vf must be referenced by the caller. */
int      vfs_vfile_truncate(vfile_t *vf, size_t size);
int      vfs_vfile_chmod(vfile_t *vf, int mode);
int      vfs_vfile_chown(vfile_t *vf, int uid, int gid);
int      vfs_vfile_utimens(vfile_t *vf, const uint64_t times[4]);

/* Try to acquire a reference on an already-referenced-by-others vfile without
 * requiring a descriptor.  Returns false once the final reference has begun
 * releasing, so weak registrations can observe object destruction safely. */
bool     vfs_try_get_file_ref(vfile_t *vf);

#endif /* _VFS_H */
