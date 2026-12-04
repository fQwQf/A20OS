/*
 * ufs_vnfs_backend.c — a generic user-space adapter for vnode-type
 * filesystems.
 *
 * Carries the kernel diskfs implementations (ext4 / ntfs / iso9660 / btrfs) compiled
 * as-is under the fscompat environment. The kernel side addresses by ino, so
 * this adapter maintains an ino-to-vnode map; all file operations run through
 * each FS's own vnode_ops/vfile_ops tables, and block IO enters the kernel
 * block layer through the shared gated fs_block_io channel.
 *
 * The map is cleared when the service process restarts: the crash-recovery
 * contract requires a re-mount (a new ino space), consistent with the
 * semantics of ubd_recover.
 */
#include <stdint.h>
#include "ufs_backends.h"
#include "ufs_close_token.h"
#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "fs/vfs.h"
#include "fs/file.h"
#include "fs/block_cache.h"
#include "fs/ext4.h"
#include "fs/btrfs.h"
#include "fs/isofs.h"
#include "fs/ntfs.h"
#include "fs/ntfs_internal.h"

extern int  fsio_read(uint32_t lba, void *buf, uint32_t count);
extern int  fsio_write(uint32_t lba, const void *buf, uint32_t count);
extern int  fsio_flush(void);
extern int  fsio_flush_supported(void);
extern uint64_t fsio_capacity_sectors(void);
extern uint64_t fsio_monotonic_ns(void);

#define VNFS_MAX_NODES 512

typedef struct {
    uint64_t ino;
    vnode_t *vn;
} vn_node_t;

typedef struct {
    uint64_t ino;
    vnode_t *vn;
    uint32_t refs;
} vn_open_t;

static bcache_t   *g_bc;
static vnode_t    *g_root;
static vn_node_t   g_nodes[VNFS_MAX_NODES];
/* Each successful OPEN RPC owns a vnode reference independently of the inode
 * lookup map.  Unlink may remove the map entry while descriptors remain open;
 * the retained record is then the only route by which CLOSE can release it. */
static vn_open_t   g_open_nodes[VNFS_MAX_NODES];
/* Close-token idempotency registry (used only when the frontend negotiated
 * UFS_CLOSE_TOKEN_CAPABILITY; lazily initialized with a per-boot monotonic
 * clock epoch).  See docs/zh/fs/ufs-close-token.md. */
static ufs_close_token_table_t g_close_tokens;
static int         g_readonly;
static int         g_ext4_backend;
static int         g_btrfs_backend;
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_ONCE
static volatile uint32_t g_close_orphan_reap_active;
static volatile uint32_t g_close_orphan_write_failed;
static volatile uint32_t g_close_orphan_write_count;
extern void a20_ufsd_test_log(const char *line);
#endif

static vnode_t *vn_map_get(uint64_t ino)
{
    for (int i = 0; i < VNFS_MAX_NODES; i++)
        if (g_nodes[i].vn && g_nodes[i].ino == ino)
            return g_nodes[i].vn;
    return 0;
}

static int vn_map_insert(uint64_t ino, vnode_t *vn, vnode_t **canonical)
{
    if (!vn)
        return -U_EINVAL;
    /* The inode registry owns one vnode reference per inode, not per lookup.
     * Filesystem lookup/create returns a caller reference; duplicate paths
     * must release that reference instead of creating an alias entry. */
    for (int i = 0; i < VNFS_MAX_NODES; i++) {
        if (g_nodes[i].vn && g_nodes[i].ino == ino) {
            /* Backends may return distinct vnode objects for the same inode.
             * The map's object is canonical; publish it before dropping the
             * caller's temporary reference. */
            if (canonical)
                *canonical = g_nodes[i].vn;
            vnode_put(vn);
            return 0;
        }
    }
    for (int i = 0; i < VNFS_MAX_NODES; i++) {
        if (!g_nodes[i].vn) {
            g_nodes[i].ino = ino;
            g_nodes[i].vn = vn;
            if (canonical)
                *canonical = vn;
            return 0;
        }
    }
    /* A full bounded map must fail the request and release the unregistered
     * vnode; silently returning an ino would create an unreachable handle. */
    vnode_put(vn);
    return -U_ENOSPC;
}

static void vn_map_drop(uint64_t ino)
{
    for (int i = 0; i < VNFS_MAX_NODES; i++) {
        if (g_nodes[i].vn && g_nodes[i].ino == ino) {
            vnode_put(g_nodes[i].vn);
            g_nodes[i].vn = 0;
        }
    }
}

static int vn_map_has_room(uint64_t ino)
{
    for (int i = 0; i < VNFS_MAX_NODES; i++)
        if (g_nodes[i].vn && g_nodes[i].ino == ino)
            return 1;
    for (int i = 0; i < VNFS_MAX_NODES; i++)
        if (!g_nodes[i].vn)
            return 1;
    return 0;
}

/* Called only after the UXFS peer has been shut down. Reap registry-owned
 * vnode references before ext4_unmount so last-close orphan cleanup remains
 * in scope of the final checked cache flush and s_state transition. */
int64_t vnfs_shutdown(void)
{
    if (!g_root) return 0;
    for (int i = 0; i < VNFS_MAX_NODES; i++)
        if (g_open_nodes[i].vn)
            return -16;
    if (g_ext4_backend || g_btrfs_backend) {
        for (int i = 0; g_ext4_backend && i < VNFS_MAX_NODES; i++) {
            vnode_t *vn = g_nodes[i].vn;
            if (!vn || !vn->fs_data) continue;
            ext4_vnode_priv_t *priv = (ext4_vnode_priv_t *)vn->fs_data;
            if (__atomic_load_n(&priv->open_count, __ATOMIC_ACQUIRE) != 0)
                return -16;
        }
        for (int i = 0; i < VNFS_MAX_NODES; i++) {
            vnode_t *vn = g_nodes[i].vn;
            if (!vn || vn == g_root) continue;
            g_nodes[i].vn = 0;
            g_nodes[i].ino = 0;
            vnode_put(vn);
        }
        int ret = g_btrfs_backend ? btrfs_unmount(g_root) : ext4_unmount(g_root);
        if (ret < 0) return ret;
        /* The filesystem destructor consumes the root vnode. */
        for (int i = 0; i < VNFS_MAX_NODES; i++) {
            g_nodes[i].vn = 0;
            g_nodes[i].ino = 0;
        }
        g_root = 0;
        if (!g_btrfs_backend) bcache_destroy(g_bc);
        g_bc = 0;
        return 0;
    }
    return 0;
}

int64_t vnfs_has_inode(uint64_t ino)
{
    return vn_map_get(ino) ? 0 : -U_ESTALE;
}

int64_t vnfs_inode_open(uint64_t ino, uint64_t flags, uint64_t *token_out)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn) return -U_ESTALE;
    unsigned access = flags & O_ACCMODE;
    if (access == O_WRONLY || access == O_RDWR || (flags & O_TRUNC)) {
        if (g_readonly || vn->fs_readonly) return -U_EROFS;
        if (vn->fs_verity) return -EPERM;
    }
    if (token_out) {
        *token_out = 0;
        if (!g_close_tokens.epoch)
            ufs_close_token_init(&g_close_tokens, fsio_monotonic_ns());
        /* A token-capable client cannot safely fall back to token 0. Reserve
         * issue capacity before taking a vnode reference or incrementing the
         * per-inode open count. */
        if (!ufs_close_token_can_issue(&g_close_tokens))
            return -U_EAGAIN;
    }
    for (int i = 0; i < VNFS_MAX_NODES; i++) {
        if (g_open_nodes[i].vn && g_open_nodes[i].ino == ino) {
            /* Keep the exact object opened; map replacement/detach must not
             * redirect a later CLOSE to a different vnode with the same ino. */
            if (g_open_nodes[i].vn != vn ||
                g_open_nodes[i].refs == 0 ||
                g_open_nodes[i].refs == UINT32_MAX)
                return -U_ESTALE;
            vnode_get(g_open_nodes[i].vn);
            g_open_nodes[i].refs++;
            if (token_out) {
                *token_out = ufs_close_token_issue(&g_close_tokens, ino);
                if (!*token_out) {
                    g_open_nodes[i].refs--;
                    vnode_put(g_open_nodes[i].vn);
                    return -U_EAGAIN;
                }
            }
            return 0;
        }
    }
    for (int i = 0; i < VNFS_MAX_NODES; i++) {
        if (!g_open_nodes[i].vn) {
            vnode_get(vn);
            g_open_nodes[i].ino = ino;
            g_open_nodes[i].vn = vn;
            g_open_nodes[i].refs = 1;
            if (token_out) {
                *token_out = ufs_close_token_issue(&g_close_tokens, ino);
                if (!*token_out) {
                    g_open_nodes[i].vn = 0;
                    g_open_nodes[i].ino = 0;
                    g_open_nodes[i].refs = 0;
                    vnode_put(vn);
                    return -U_EAGAIN;
                }
            }
            return 0;
        }
    }
    return -U_EMFILE;
}

int64_t vnfs_inode_close(uint64_t ino, uint64_t token)
{
    if (token) {
        switch (ufs_close_token_lookup(&g_close_tokens, ino, token)) {
        case UFS_CLOSE_TOKEN_ACCEPTED:
            /* Duplicate of an accepted close: success, no side effects. */
            return 0;
        case UFS_CLOSE_TOKEN_LIVE:
            /* Reserve replay state before consuming the backend reference.
             * Never accept a close if its outcome could not be retained. */
            if (!ufs_close_token_can_consume(&g_close_tokens))
                return -U_EAGAIN;
            break;
        default:
            return -U_ENOENT; /* garbage token: close stays an error */
        }
    }
    for (int i = 0; i < VNFS_MAX_NODES; i++) {
        if (g_open_nodes[i].vn && g_open_nodes[i].ino == ino &&
            g_open_nodes[i].refs != 0) {
            vnode_t *vn = g_open_nodes[i].vn;
            if (token) {
                int token_rc = ufs_close_token_consume(&g_close_tokens,
                                                       ino, token);
                if (token_rc != 0)
                    return token_rc;
            }
            if (--g_open_nodes[i].refs == 0) {
                g_open_nodes[i].vn = 0;
                g_open_nodes[i].ino = 0;
                ufs_close_token_forget_ino(&g_close_tokens, ino);
            }
            vnode_put(vn);
            return 0;
        }
    }
    return -U_ESTALE;
}

int64_t vnfs_inode_close_confirm(uint64_t ino, uint64_t token)
{
    return ufs_close_token_confirm(&g_close_tokens, ino, token);
}

int64_t vnfs_inode_link_count(uint64_t ino, uint64_t *links_out)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn || !links_out) return -U_ESTALE;
    if (!vn->ops || !vn->ops->stat) return -U_ENOSYS;
    kstat_t st;
    memset(&st, 0, sizeof(st));
    int rc = vn->ops->stat(vn, &st);
    if (rc != 0) return rc;
    *links_out = st.st_nlink;
    return 0;
}

int64_t vnfs_inode_reap_unlinked(uint64_t ino)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn) return -U_ESTALE;
    if (!g_ext4_backend) return 0;
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_ONCE
    __atomic_store_n(&g_close_orphan_reap_active, 1, __ATOMIC_RELEASE);
#endif
    int64_t ret = ext4_vnode_finalize_unlinked(vn);
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_ONCE
    __atomic_store_n(&g_close_orphan_reap_active, 0, __ATOMIC_RELEASE);
    if (ret != 0) {
        char line[96];
        int length = snprintf(line, sizeof(line),
            "UFSD_CLOSE_ORPHAN_REAP_RC: %d", (int)ret);
        if (length > 0)
            a20_ufsd_test_log(line);
    }
    if (ret == 0 && __atomic_load_n(&g_close_orphan_write_failed, __ATOMIC_ACQUIRE))
        a20_ufsd_test_log("UFSD_CLOSE_ORPHAN_RETRY: PASS");
#endif
    return ret;
}

int64_t vnfs_inode_drop(uint64_t ino)
{
    if (!vn_map_get(ino)) return 0;
    /* Rust may drop the registry reference only after its own OPEN count
     * reaches zero. Per-open vnode references are independent and remain
     * valid if a malformed peer attempts an early drop. */
    vn_map_drop(ino);
    return 0;
}

static uint8_t ft_of(const vnode_t *vn)
{
    switch (vn->mode & S_IFMT) {
    case S_IFIFO: return UFS_FT_FIFO;
    case S_IFSOCK: return UFS_FT_SOCKET;
    case S_IFCHR: return UFS_FT_CHARDEV;
    case S_IFBLK: return UFS_FT_BLOCKDEV;
    case S_IFDIR: return UFS_FT_DIR;
    case S_IFLNK: return UFS_FT_SYMLINK;
    default: return UFS_FT_FILE;
    }
}

/* ---- block device descriptor: assemble the gated IO channel into the
 * shape bcache needs ---- */

static int dev_read_sector(struct block_dev *dev, uint64_t lba, void *buf,
                           size_t count)
{
    (void)dev;
    if (lba > UINT32_MAX || count > UINT32_MAX || count > UINT32_MAX - lba + 1ULL)
        return -U_EIO;
    return fsio_read(lba, buf, (uint32_t)count) ? -U_EIO : 0;
}

static int dev_write_sector(struct block_dev *dev, uint64_t lba,
                            const void *buf, size_t count)
{
    (void)dev;
    if (g_readonly)
        return -U_EROFS;
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_ONCE
    if (__atomic_load_n(&g_close_orphan_reap_active, __ATOMIC_ACQUIRE)) {
        uint32_t write_index = __atomic_add_fetch(&g_close_orphan_write_count, 1,
                                                 __ATOMIC_ACQ_REL);
        int inject = 0;
        if (write_index == CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_AFTER &&
            !__atomic_exchange_n(&g_close_orphan_write_failed, 1, __ATOMIC_ACQ_REL))
            inject = 1;
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_RESTORE_FAIL
        /* Exhaust both bounded compensation attempts in the quarantine
         * profile. The monotonic write index injects each failure once. */
        if (write_index == CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_AFTER + 1 ||
            write_index == CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_AFTER + 2)
            inject = 1;
#endif
        if (inject) {
            char line[96];
#ifdef CONFIG_UFSD_TEST_CLOSE_ORPHAN_RESTORE_FAIL
            const char *kind = write_index >
                CONFIG_UFSD_TEST_CLOSE_ORPHAN_WRITE_FAIL_AFTER ?
                "UFSD_CLOSE_ORPHAN_RESTORE_EIO: HIT write=%u" :
                "UFSD_CLOSE_ORPHAN_WRITE_EIO: HIT write=%u";
#else
            const char *kind = "UFSD_CLOSE_ORPHAN_WRITE_EIO: HIT write=%u";
#endif
            int length = snprintf(line, sizeof(line),
                                  kind, write_index);
            if (length > 0)
                a20_ufsd_test_log(line);
            return -U_EIO;
        }
    }
#endif
    if (lba > UINT32_MAX || count > UINT32_MAX || count > UINT32_MAX - lba + 1ULL)
        return -U_EIO;
    return fsio_write(lba, buf, (uint32_t)count) ? -U_EIO : 0;
}

static int dev_flush(struct block_dev *dev)
{
    (void)dev;
    return fsio_flush();
}

int vnfs_mount_generic(const char *fstype)
{
    static block_dev_t dev;
    dev.read_sector = dev_read_sector;
    dev.write_sector = dev_write_sector;
    dev.flush = fsio_flush_supported() ? dev_flush : NULL;
    dev.sector_size = 512;
    /* block_dev_t.capacity is expressed in sectors throughout the kernel
     * (uxfs_block_capacity returns it unchanged; ext4 multiplies it by
     * sector_size when checking the filesystem byte size).  fsio already
     * returns sectors, so converting here would overstate the device by 512x.
     */
    dev.capacity = fsio_capacity_sectors();
    dev.priv = 0;

    g_bc = bcache_create(&dev);
    if (!g_bc) {
        printf("[UFSD] bcache_create failed (capacity_sectors=%llu flush=%d)\n",
               (unsigned long long)dev.capacity, dev.flush != NULL);
        return -U_EIO;
    }

    g_btrfs_backend = strcmp(fstype, "btrfs") == 0;
    if (strcmp(fstype, "ext4") == 0) {
        g_ext4_backend = 1;
        g_root = ext4_mount(g_bc);
        g_readonly = 0;
    } else if (g_btrfs_backend) {
        g_ext4_backend = 0;
        g_readonly = 0;
        int rc = btrfs_mount(g_bc, 0, NULL, NULL, &g_root);
        if (rc < 0) {
            bcache_destroy(g_bc);
            g_bc = NULL;
            return rc;
        }
    } else if (strcmp(fstype, "iso9660") == 0) {
        g_ext4_backend = 0;
        g_root = isofs_mount(g_bc);
        g_readonly = 1;
    } else     if (strcmp(fstype, "ntfs") == 0) {
        g_ext4_backend = 0;
        /* The kernel ntfs write path is already covered by the in-tree
         * end-to-end tests in smoke-native-fs-all (create/write-read/directory/
         * delete/crash restart persistence), so read-write semantics are
         * opened up. */
        g_root = ntfs_mount(g_bc);
        g_readonly = 0;
    } else {
        return -U_ENOSYS;
    }
    if (!g_root) {
        printf("[UFSD] filesystem mount returned null (type=%s capacity_sectors=%llu flush=%d)\n",
               fstype, (unsigned long long)dev.capacity, dev.flush != NULL);
        return -U_EINVAL;
    }

    /*
     * Defensive normalization: the root of any filesystem must be a
     * directory. Some host mkfs variants disagree with the kernel parser
     * about the root record flags (the kernel ntfs previously had no in-tree
     * mounter); normalize in the adapter layer without modifying the shared
     * sources.
     */
    if (g_root->type != VFS_FT_DIR) {
        g_root->type = VFS_FT_DIR;
        g_root->mode = (g_root->mode & 07777u) | 0040000u;
    }

    for (int i = 0; i < VNFS_MAX_NODES; i++)
        g_nodes[i].vn = 0;
    if (vn_map_insert(UFS_ROOT_INO, g_root, NULL) < 0) {
        g_root = NULL;
        return -U_ENOSPC;
    }
    return 0;
}

/* Explicit compatibility fallback used only by the Rust service policy.
 * ext4_mount_flags permits this only for a clean legacy-checksum journal; all
 * writes are then rejected by both the backend operations and sector callback. */
int vnfs_mount_generic_readonly(const char *fstype)
{
    if (!fstype || strcmp(fstype, "ext4") != 0 || !g_bc || g_root)
        return -U_EINVAL;
    g_ext4_backend = 1;
    g_readonly = 1;
    g_root = ext4_mount_flags(g_bc, VFS_MOUNT_RDONLY);
    if (!g_root) {
        g_readonly = 0;
        return -U_EINVAL;
    }
    if (g_root->type != VFS_FT_DIR) {
        g_root->type = VFS_FT_DIR;
        g_root->mode = (g_root->mode & 07777u) | 0040000u;
    }
    for (int i = 0; i < VNFS_MAX_NODES; i++)
        g_nodes[i].vn = 0;
    if (vn_map_insert(UFS_ROOT_INO, g_root, NULL) < 0) {
        g_root = NULL;
        return -U_ENOSPC;
    }
    return 0;
}

/* ---- protocol operations ---- */

static void put_fail(ufs_resp_hdr_t *r, int err)
{
    r->status = err;
}

static int64_t vn_lookup(uint64_t dir_ino, const char *name,
                         uint32_t name_len, ufs_resp_hdr_t *r)
{
    (void)name_len;
    vnode_t *dir = vn_map_get(dir_ino);
    if (!dir) {
        put_fail(r, -U_ESTALE);
        return r->status;
    }
    if (!dir->ops || !dir->ops->lookup) {
        put_fail(r, -U_EINVAL);
        return r->status;
    }
    vnode_t *out = NULL;
    int rc = dir->ops->lookup(dir, name, &out);
    if (rc != 0) {
        put_fail(r, rc);
        return rc;
    }
    vnode_t *canonical = NULL;
    uint64_t ino = out->ino;
    int mapped = vn_map_insert(ino, out, &canonical);
    if (mapped < 0) {
        put_fail(r, mapped);
        return mapped;
    }
    r->out0 = canonical->ino;
    r->out1 = ft_of(canonical);
    r->out2 = ((uint64_t)canonical->mode << 32) | (uint32_t)canonical->size;
    return 0;
}

/* A backend open owns both the temporary vfile and its vnode reference.
 * The filesystem close callback releases only its private context. Pair all
 * three RPC-local opens (READ, WRITE and READDIR), including error returns. */
static void vn_close_temporary(vfile_t *vf)
{
    vnode_t *vn = vf->vnode;
    if (vf->ops && vf->ops->close)
        vf->ops->close(vf);
    vnode_put(vn);
    vfile_free(vf);
}

static int64_t vn_getattr(uint64_t ino, ufs_resp_hdr_t *r)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn) {
        put_fail(r, -U_ESTALE);
        return r->status;
    }
    kstat_t st;
    memset(&st, 0, sizeof(st));
    int rc = vn->ops->stat ? vn->ops->stat(vn, &st) : 0;
    if (rc != 0) {
        put_fail(r, rc);
        return rc;
    }
    r->out0 = st.st_size;
    r->out1 = ((uint64_t)(st.st_mode ? st.st_mode : vn->mode) << 32) | (uint32_t)st.st_rdev;
    if (vn->ops->stat)
        r->out2 = UFS_GETATTR_NLINK_TAG | (uint32_t)st.st_nlink;
    return 0;
}

static int64_t vn_readdir(uint64_t dir_ino, uint64_t skip,
                          ufs_resp_hdr_t *r)
{
    vnode_t *dir = vn_map_get(dir_ino);
    if (!dir) {
        put_fail(r, -U_ESTALE);
        return r->status;
    }
    vfile_t *vf = dir->ops && dir->ops->open ? dir->ops->open(dir, 0) : NULL;
    if (!vf) {
        put_fail(r, -U_EMFILE);
        return r->status;
    }

    uint8_t *out = ufs_payload_buf();
    uint32_t cap = ufs_payload_cap();
    uint32_t used = 0;

    static uint8_t stream[4096];
    for (;;) {
        int n = vf->ops && vf->ops->readdir
                    ? vf->ops->readdir(vf, stream, sizeof(stream))
                    : 0;
        if (n < 0 && !used) {
            vn_close_temporary(vf);
            put_fail(r, n);
            return n;
        }
        if (n <= 0)
            break;

        uint32_t i = 0;
        while (i + sizeof(vfs_dirent64_t) <= (uint32_t)n) {
            vfs_dirent64_t *de = (vfs_dirent64_t *)(stream + i);
            if (skip) { skip--; goto next_entry; }

            uint8_t nlen = (uint8_t)strlen(de->d_name);
            if (10u + nlen > cap - used) goto full;
            uint8_t ft;
            switch (de->d_type) {
            case 1: ft = UFS_FT_FIFO; break;
            case 2: ft = UFS_FT_CHARDEV; break;
            case 4: ft = UFS_FT_DIR; break;
            case 6: ft = UFS_FT_BLOCKDEV; break;
            case 10: ft = UFS_FT_SYMLINK; break;
            case 12: ft = UFS_FT_SOCKET; break;
            default: ft = UFS_FT_FILE; break;
            }
            uint64_t ino = de->d_ino;
            memcpy(out + used, &ino, 8); used += 8;
            out[used++] = ft;
            out[used++] = nlen;
            memcpy(out + used, de->d_name, nlen); used += nlen;

        next_entry:
            i += de->d_reclen ? de->d_reclen
                              : (uint16_t)(sizeof(vfs_dirent64_t));
        }
    }
full:
    vn_close_temporary(vf);
    r->payload_len = used;
    return 0;
}

static int64_t vn_create_node(uint64_t dir_ino, const char *name, uint32_t mode,
                              uint32_t rdev, int special, ufs_resp_hdr_t *r)
{
    vnode_t *dir = vn_map_get(dir_ino);
    if (!dir) {
        put_fail(r, -U_ESTALE);
        return r->status;
    }
    if (g_readonly) {
        put_fail(r, -U_EROFS);
        return r->status;
    }
    if (!dir->ops || (special ? !dir->ops->mknod : !dir->ops->create)) {
        put_fail(r, -U_ENOSYS);
        return r->status;
    }
    if (!vn_map_has_room(0)) {
        put_fail(r, -U_ENOSPC);
        return r->status;
    }
    vnode_t *out = NULL;
    int rc = special ? dir->ops->mknod(dir, name, mode, rdev, &out)
                     : dir->ops->create(dir, name, mode & 07777, &out);
    if (rc != 0) {
        put_fail(r, rc);
        return rc;
    }
    uint64_t ino = out->ino;
    r->out1 = ft_of(out);
    r->out2 = (uint64_t)out->mode << 32;
    int mapped = vn_map_insert(ino, out, NULL);
    if (mapped < 0) {
        put_fail(r, mapped);
        return mapped;
    }
    r->out0 = ino;
    return 0;
}

static int64_t vn_create(uint64_t dir, const char *name, uint32_t mode, ufs_resp_hdr_t *r)
{
    return vn_create_node(dir, name, mode, 0, 0, r);
}

static int64_t vn_chmod(uint64_t ino, uint32_t mode)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn) return -U_ESTALE;
    if (g_readonly || vn->fs_readonly) return -U_EROFS;
    if (!vn->ops || !vn->ops->chmod) return -U_ENOSYS;
    return vn->ops->chmod(vn, mode & 07777);
}

static int64_t vn_mknod(uint64_t dir, const char *name, uint32_t mode, uint32_t rdev, ufs_resp_hdr_t *r)
{
    unsigned type = mode & S_IFMT;
    if (type != S_IFSOCK && type != S_IFIFO && type != S_IFCHR && type != S_IFBLK) return -U_EINVAL;
    return vn_create_node(dir, name, mode, rdev, 1, r);
}

static int64_t vn_mkdir(uint64_t dir_ino, const char *name,
                        ufs_resp_hdr_t *r)
{
    vnode_t *dir = vn_map_get(dir_ino);
    if (!dir) {
        put_fail(r, -U_ESTALE);
        return r->status;
    }
    if (g_readonly) {
        put_fail(r, -U_EROFS);
        return r->status;
    }
    if (!dir->ops || !dir->ops->mkdir) {
        put_fail(r, -U_ENOSYS);
        return r->status;
    }
    if (!vn_map_has_room(0))
        return -U_ENOSPC;
    int rc = dir->ops->mkdir(dir, name, 0755);
    if (rc != 0) {
        put_fail(r, rc);
        return rc;
    }
    /* Register the new directory so it can be addressed later */
    vnode_t *created = NULL;
    if (dir->ops->lookup && dir->ops->lookup(dir, name, &created) == 0 &&
        created) {
        uint64_t ino = created->ino;
        int mapped = vn_map_insert(ino, created, NULL);
        if (mapped < 0) {
            put_fail(r, mapped);
            return mapped;
        }
        r->out0 = ino;
    }
    return 0;
}

static int64_t vn_unlink(uint64_t dir_ino, const char *name)
{
    vnode_t *dir = vn_map_get(dir_ino);
    if (dir && g_readonly)
        return -U_EROFS;
    if (!dir || !dir->ops || !dir->ops->unlink)
        return -U_ENOSYS;

    /* Resolve the target first so the mapping can be invalidated */
    vnode_t *victim = NULL;
    if (dir->ops->lookup)
        dir->ops->lookup(dir, name, &victim);

    int rc = dir->ops->unlink(dir, name);
    if (victim) {
        /* Rust decides whether this was the final hard link from the post-
         * unlink stat result. This adapter keeps the canonical map entry. */
        vnode_put(victim); /* lookup reference, independent of map ownership */
    }
    return rc;
}

int64_t vnfs_link(uint64_t dir_ino, const char *name, uint64_t target_ino)
{
    vnode_t *dir = vn_map_get(dir_ino);
    vnode_t *target = vn_map_get(target_ino);
    if (g_readonly) return -U_EROFS;
    if (!dir || !target) return -U_ESTALE;
    if (!dir->ops || !dir->ops->link) return -U_ENOSYS;
    return dir->ops->link(dir, name, target);
}

static int64_t vn_rmdir(uint64_t dir_ino, const char *name)
{
    vnode_t *dir = vn_map_get(dir_ino);
    if (dir && g_readonly)
        return -U_EROFS;
    if (!dir || !dir->ops || !dir->ops->rmdir)
        return -U_ENOSYS;

    vnode_t *victim = NULL;
    if (dir->ops->lookup)
        dir->ops->lookup(dir, name, &victim);

    int rc = dir->ops->rmdir(dir, name);
    if (victim) {
        if (rc == 0)
            vn_map_drop(victim->ino);
        vnode_put(victim); /* lookup reference, independent of map ownership */
    }
    return rc;
}

static int64_t vn_truncate(uint64_t ino, uint64_t size)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn)
        return -U_ESTALE;
    if (g_readonly)
        return -U_EROFS;
    if (!vn->ops || !vn->ops->truncate)
        return -U_ENOSYS;
    return vn->ops->truncate(vn, (size_t)size);
}

static int64_t vn_rw_open(uint64_t ino, int write, vfile_t **out_vf,
                          vnode_t **out_vn)
{
    vnode_t *vn = vn_map_get(ino);
    if (!vn)
        return -U_ESTALE;
    if (write && g_readonly)
        return -U_EROFS;
    if (!vn->ops || !vn->ops->open)
        return -U_ENOSYS;
    vfile_t *vf = vn->ops->open(vn, write ? 1 : 0);
    if (!vf)
        return -U_EIO;
    *out_vf = vf;
    *out_vn = vn;
    return 0;
}

static int64_t vn_read(uint64_t ino, uint64_t off, uint32_t count,
                       ufs_resp_hdr_t *r)
{

    vfile_t *vf;
    vnode_t *vn;
    int64_t rc = vn_rw_open(ino, 0, &vf, &vn);
    if (rc != 0) {
        put_fail(r, (int)rc);
        return rc;
    }
    uint32_t cap = ufs_payload_cap();
    if (count > cap)
        count = cap;

    /* Sync the backend-private cursor via lseek (e.g. ntfs's
     * fc->file_off): when only vf->offset is set, non-zero offsets in
     * page-granular RPCs are ignored. */
    if (vf->ops && vf->ops->lseek)
        vf->ops->lseek(vf, (long)off, 0);
    else
        vf->offset = off;
    int n = vf->ops && vf->ops->read ? vf->ops->read(vf,
                                                     (char *)ufs_payload_buf(),
                                                     count)
                                     : -U_ENOSYS;

    vn_close_temporary(vf);
    if (n < 0) {
        put_fail(r, n);
        return n;
    }
    r->out0 = (uint64_t)n;
    r->payload_len = (uint32_t)n;
    (void)vn;
    return 0;
}

static int64_t vn_write(uint64_t ino, uint64_t off, const uint8_t *data,
                        uint32_t count, ufs_resp_hdr_t *r)
{
    vfile_t *vf;
    vnode_t *vn;
    int64_t rc = vn_rw_open(ino, 1, &vf, &vn);
    if (rc != 0) {
        put_fail(r, (int)rc);
        return rc;
    }
    if (vf->ops && vf->ops->lseek)
        vf->ops->lseek(vf, (long)off, 0);
    else
        vf->offset = off;
    int n = vf->ops && vf->ops->write ? vf->ops->write(vf,
                                                       (const char *)data,
                                                       count)
                                      : -U_ENOSYS;
    vn_close_temporary(vf);
    if (n < 0) {
        put_fail(r, n);
        return n;
    }
    if (vn->size < off + (uint64_t)n)
        vn->size = (size_t)(off + n);
    r->out0 = (uint64_t)n;
    return 0;
}

static int64_t vn_rename(uint64_t old_dir, const char *old_name,
                         uint64_t new_dir, const char *new_name,
                         ufs_resp_hdr_t *r)
{
    vnode_t *od = vn_map_get(old_dir);
    vnode_t *nd = vn_map_get(new_dir);
    if (!od || !nd) {
        put_fail(r, -U_ESTALE);
        return r->status;
    }
    if (g_readonly) {
        put_fail(r, -U_EROFS);
        return r->status;
    }
    if (!od->ops || !od->ops->rename) {
        put_fail(r, -U_ENOSYS);
        return r->status;
    }
    int rc = od->ops->rename(od, old_name, nd, new_name, 0);
    if (rc != 0)
        put_fail(r, rc);
    return rc;
}

static int64_t vn_sync(void)
{
    return g_bc ? bcache_sync_checked(g_bc) : -U_EIO;
}

static void vn_statfs(ufs_resp_hdr_t *r)
{
    if (!g_root || !g_root->ops || !g_root->ops->statfs)
        return;
    kstatfs_t ks;
    memset(&ks, 0, sizeof(ks));
    if (g_root->ops->statfs(g_root, &ks) != 0)
        return;
    r->out0 = ks.f_blocks * ks.f_bsize;
    r->out1 = ks.f_bfree * ks.f_bsize;
}

const ufs_backend_t UFS_BACKEND_VNFS = {
    .name     = "vnfs",
    .mount    = vnfs_mount_generic,
    .unmount  = vnfs_shutdown,
    .lookup   = vn_lookup,
    .getattr  = vn_getattr,
    .readdir  = vn_readdir,
    .create   = vn_create, .mknod = vn_mknod, .link = vnfs_link, .chmod = vn_chmod,
    .mkdir    = vn_mkdir,
    .unlink   = vn_unlink,
    .rmdir    = vn_rmdir,
    .truncate = vn_truncate,
    .read     = vn_read,
    .write    = vn_write,
    .rename   = vn_rename,
    .sync     = vn_sync,
    .open     = vnfs_inode_open,
    .close    = vnfs_inode_close,
    .close_confirm = vnfs_inode_close_confirm,
    .statfs   = vn_statfs,
};
