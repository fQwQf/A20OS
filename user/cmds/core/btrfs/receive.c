/* Apply a Btrfs stream to a private staging subvolume. Publish at each subvolume boundary.
 * All stream paths are walked relative to held directory descriptors. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <uapi/linux/btrfs_ioctl.h>
#include <uapi/linux/fsverity.h>
#include "stream.h"

enum {
    A_UUID = 1,
    A_TRANSID,
    A_INO,
    A_SIZE,
    A_MODE,
    A_UID,
    A_GID,
    A_RDEV,
    A_CTIME,
    A_MTIME,
    A_ATIME,
    A_OTIME,
    A_XNAME,
    A_XDATA,
    A_PATH,
    A_PATH_TO,
    A_LINK,
    A_OFFSET,
    A_DATA,
    A_CLONE_UUID,
    A_CLONE_TRANSID,
    A_CLONE_PATH,
    A_CLONE_OFFSET,
    A_CLONE_LEN,
    A_FALLOC_MODE,
    A_FILEATTR,
    A_FILE_LEN,
    A_RAM_LEN,
    A_RAM_OFFSET,
    A_COMPRESSION,
    A_ENCRYPTION, A_VERITY_ALGORITHM, A_VERITY_BLOCK, A_VERITY_SALT, A_VERITY_SIG
};
enum {
    C_SUBVOL = 1,
    C_SNAPSHOT,
    C_MKFILE,
    C_MKDIR,
    C_MKNOD,
    C_MKFIFO,
    C_MKSOCK,
    C_SYMLINK,
    C_RENAME,
    C_HARDLINK,
    C_UNLINK,
    C_RMDIR,
    C_SETXATTR,
    C_REMOVEXATTR,
    C_WRITE,
    C_CLONE,
    C_TRUNCATE,
    C_CHMOD,
    C_CHOWN,
    C_UTIMES,
    C_END,
    C_UPDATE_EXTENT,
    C_FALLOCATE,
    C_FILE_ATTR,
    C_ENCODED_WRITE, C_ENABLE_VERITY
};
typedef struct {
    const unsigned char *p;
    size_t n;
} field;
typedef struct {
    int dir;
    char name[NAME_MAX + 1];
} location;
struct receive {
    int dest, stage, root, created_root;
    char stage_name[64], name[NAME_MAX + 1];
    btrfs_received_t info;
};

static int fail(int e) {
    errno = e;
    return -1;
}
static uint64_t little(const unsigned char *p, size_t n) {
    uint64_t v = 0;
    while (n)
        v = (v << 8) | p[--n];
    return v;
}
static uint64_t number(field f) {
    return little(f.p, f.n);
}
static int read_exact(void *buf, size_t n, int allow_eof) {
    size_t pos = 0;
    while (pos < n) {
        ssize_t got = read(STDIN_FILENO, (char *)buf + pos, n - pos);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            return -1;
        if (!got)
            return pos == 0 && allow_eof ? 0 : fail(EBADMSG);
        pos += got;
    }
    return 1;
}
static uint32_t crc32c(uint32_t crc, const unsigned char *data, size_t n) {
    static uint32_t table[256];
    if (!table[1])
        for (unsigned i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int b = 0; b < 8; b++)
                c = (c >> 1) ^ (0x82f63b78u & -(c & 1));
            table[i] = c;
        }
    while (n--)
        crc = (crc >> 8) ^ table[(crc ^ *data++) & 255];
    return crc;
}
static int unpack(unsigned version, unsigned cmd, unsigned char *p, size_t n,
                  field a[A_VERITY_SIG + 1]) {
    static const unsigned char required[][10] = {
        [C_SUBVOL] = {A_PATH, A_UUID, A_TRANSID},
        [C_SNAPSHOT] = {A_PATH, A_UUID, A_TRANSID, A_CLONE_UUID,
                        A_CLONE_TRANSID},
        [C_MKFILE] = {A_PATH, A_INO},
        [C_MKDIR] = {A_PATH, A_INO},
        [C_MKNOD] = {A_PATH, A_INO, A_MODE, A_RDEV},
        [C_MKFIFO] = {A_PATH, A_INO},
        [C_MKSOCK] = {A_PATH, A_INO},
        [C_SYMLINK] = {A_PATH, A_INO, A_LINK},
        [C_RENAME] = {A_PATH, A_PATH_TO},
        [C_HARDLINK] = {A_PATH, A_LINK},
        [C_UNLINK] = {A_PATH},
        [C_RMDIR] = {A_PATH},
        [C_SETXATTR] = {A_PATH, A_XNAME, A_XDATA},
        [C_REMOVEXATTR] = {A_PATH, A_XNAME},
        [C_WRITE] = {A_PATH, A_OFFSET, A_DATA},
        [C_CLONE] = {A_PATH, A_OFFSET, A_CLONE_UUID, A_CLONE_TRANSID,
                     A_CLONE_PATH, A_CLONE_OFFSET, A_CLONE_LEN},
        [C_TRUNCATE] = {A_PATH, A_SIZE},
        [C_CHMOD] = {A_PATH, A_MODE},
        [C_CHOWN] = {A_PATH, A_UID, A_GID},
        [C_UTIMES] = {A_PATH, A_ATIME, A_MTIME, A_CTIME},
        [C_END] = {0},
        [C_UPDATE_EXTENT] = {A_PATH, A_OFFSET, A_SIZE},
        [C_FALLOCATE] = {A_PATH, A_FALLOC_MODE, A_OFFSET, A_SIZE},
        [C_FILE_ATTR] = {A_PATH, A_FILEATTR},
        [C_ENCODED_WRITE] = {A_PATH, A_OFFSET, A_DATA, A_FILE_LEN, A_RAM_LEN,
                             A_RAM_OFFSET},
        [C_ENABLE_VERITY] = {A_PATH, A_VERITY_ALGORITHM, A_VERITY_BLOCK, A_VERITY_SALT, A_VERITY_SIG}};
    if (!cmd || cmd > (version == 1 ? C_UPDATE_EXTENT : version == 2 ? C_ENCODED_WRITE : C_ENABLE_VERITY))
        return fail(EOPNOTSUPP);
    size_t pos = 0;
    while (pos < n) {
        if (n - pos < 2)
            return fail(EBADMSG);
        unsigned id = little(p + pos, 2);
        pos += 2;
        size_t len = n - pos;
        if (version < 2 || id != A_DATA) {
            if (n - pos < 2)
                return fail(EBADMSG);
            len = little(p + pos, 2);
            pos += 2;
        }
        if (len > n - pos || !id)
            return fail(EBADMSG);
        if (id <= A_VERITY_SIG) {
            if (a[id].p)
                return fail(EBADMSG);
            unsigned width = 0;
            switch (id) {
                case A_UUID:
                case A_CLONE_UUID:
                    width = 16;
                    break;
                case A_ATIME:
                case A_MTIME:
                case A_CTIME:
                case A_OTIME:
                    width = 12;
                    break;
                case A_VERITY_ALGORITHM:
                    width = 1;
                    break;
                case A_VERITY_SALT:
                    if (len > 32) return fail(EBADMSG);
                    break;
                case A_VERITY_SIG:
                    if (len > 16128) return fail(EBADMSG);
                    break;
                case A_VERITY_BLOCK:
                case A_COMPRESSION:
                case A_ENCRYPTION:
                case A_FALLOC_MODE:
                    width = 4;
                    break;
                case A_PATH:
                case A_PATH_TO:
                case A_LINK:
                case A_CLONE_PATH:
                case A_XNAME:
                    if (memchr(p + pos, 0, len))
                        return fail(EBADMSG);
                    break;
                case A_DATA:
                case A_XDATA:
                    break;
                default:
                    width = 8;
            }
            if (width && width != len)
                return fail(EBADMSG);
            a[id] = (field){p + pos, len};
        }
        pos += len;
    }
    for (const unsigned char *i = required[cmd]; *i; i++)
        if (!a[*i].p)
            return fail(EBADMSG);
    return 0;
}
static int component(field f, char name[NAME_MAX + 1]) {
    if (!f.n || f.n > NAME_MAX || memchr(f.p, '/', f.n) ||
        (f.n == 1 && f.p[0] == '.') || (f.n == 2 && !memcmp(f.p, "..", 2)))
        return fail(EINVAL);
    memcpy(name, f.p, f.n);
    name[f.n] = 0;
    return 0;
}
static int locate(int root, field path, location *out, int allow_root) {
    if (path.n >= PATH_MAX)
        return fail(ENAMETOOLONG);
    struct stat st;
    if (fstat(root, &st) < 0)
        return -1;
    dev_t device = st.st_dev;
    int dir = dup(root);
    if (dir < 0)
        return -1;
    if (allow_root && (!path.n || (path.n == 1 && path.p[0] == '.'))) {
        out->dir = dir;
        strcpy(out->name, ".");
        return 0;
    }
    for (;;) {
        const unsigned char *slash = memchr(path.p, '/', path.n);
        size_t len = slash ? (size_t)(slash - path.p) : path.n;
        if (component((field){path.p, len}, out->name) < 0)
            break;
        if (!slash) {
            out->dir = dir;
            return 0;
        }
        int next = openat(dir, out->name,
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0)
            break;
        close(dir);
        dir = next;
        if (fstat(dir, &st) < 0)
            break;
        if (st.st_dev != device) {
            errno = EXDEV;
            break;
        }
        path.p += len + 1;
        path.n -= len + 1;
    }
    int e = errno;
    close(dir);
    return fail(e);
}
static int subvol_op(int dir, const char *name, unsigned long req, int source) {
    btrfs_vol_args_v2_t args = {.fd = source};
    strcpy(args.name, name);
    return ioctl(dir, req, &args);
}
/* UUID tree items contain root ids. Follow root and directory backreferences
 * to the visible mount root, without walking unrelated files or bind mounts. */
struct query {
    btrfs_search_key_t key;
    uint64_t capacity;
    unsigned char data[65536 + 32];
};
struct hit {
    uint64_t generation, object, offset;
    uint32_t type, length;
};
static int find_item(int fd, struct query *q, uint64_t tree, uint64_t object,
                     unsigned type, uint64_t low, uint64_t high,
                     struct hit *h) {
    q->key = (btrfs_search_key_t){.tree = tree,
                                  .min_object = object,
                                  .max_object = object,
                                  .min_offset = low,
                                  .max_offset = high,
                                  .min_type = type,
                                  .max_type = type,
                                  .max_gen = ~0ull,
                                  .count = 1};
    q->capacity = sizeof(q->data);
    if (ioctl(fd, BT_TREE_SEARCH2, q) < 0)
        return -1;
    if (q->key.count == 0)
        return fail(ENOENT);
    memcpy(h, q->data, sizeof(*h));
    if (h->object != object || h->type != type ||
        h->length > sizeof(q->data) - sizeof(*h))
        return fail(EIO);
    return 0;
}
static int mount_anchor(int dest, const unsigned char *fsid, struct stat *st) {
    int fd = dup(dest);
    if (fd < 0)
        return -1;
    while (fstat(fd, st) == 0) {
        int up = openat(fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (up < 0)
            break;
        unsigned char info[1024] = {0};
        struct stat parent;
        if (fstat(up, &parent) < 0) {
            int e = errno;
            close(up);
            errno = e;
            break;
        }
        if ((parent.st_dev == st->st_dev && parent.st_ino == st->st_ino) ||
            ioctl(up, BT_FS_INFO, info) < 0 || memcmp(info + 16, fsid, 16)) {
            close(up);
            return fd;
        }
        close(fd);
        fd = up;
    }
    int e = errno;
    close(fd);
    return fail(e);
}
static int open_root_id(int anchor, uint64_t anchor_tree, uint64_t anchor_ino,
                        struct query *q, uint64_t tree) {
    char path[PATH_MAX];
    size_t start = sizeof(path) - 1;
    path[start] = 0;
    uint64_t dir = 256;
    while (tree != anchor_tree || dir != anchor_ino) {
        struct hit h;
        const unsigned char *record = q->data + sizeof(h);
        size_t prefix;
        if (dir == 256) {
            if (tree == 5 || tree == anchor_tree)
                return fail(ENOENT);
            if (find_item(anchor, q, 1, tree, 144, 0, ~0ull, &h) < 0)
                return -1;
            if (h.length < 18)
                return fail(EIO);
            tree = h.offset;
            dir = little(record, 8);
            prefix = 18;
        } else {
            if (find_item(anchor, q, tree, dir, 12, 0, ~0ull, &h) < 0)
                return -1;
            if (h.length < 10)
                return fail(EIO);
            dir = h.offset;
            prefix = 10;
        }
        size_t n = little(record + prefix - 2, 2);
        if (!n || n > NAME_MAX || prefix + n != h.length ||
            memchr(record + prefix, 0, n) || memchr(record + prefix, '/', n) ||
            (n == 1 && record[prefix] == '.') ||
            (n == 2 && !memcmp(record + prefix, "..", 2)))
            return fail(EIO);
        if (start <= n)
            return fail(ENAMETOOLONG);
        if (path[start])
            path[--start] = '/';
        start -= n;
        memcpy(path + start, record + prefix, n);
    }
    int fd = dup(anchor);
    if (fd < 0)
        return -1;
    char *p = path + start;
    while (*p) {
        char *slash = strchr(p, '/');
        if (slash)
            *slash = 0;
        int next =
            openat(fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int e = errno;
        close(fd);
        if (next < 0)
            return fail(e);
        fd = next;
        if (!slash)
            break;
        p = slash + 1;
    }
    return fd;
}
static int source_root(struct receive *r, field uuid, uint64_t generation) {
    unsigned char fs[1024] = {0};
    if (ioctl(r->dest, BT_FS_INFO, fs) < 0)
        return -1;
    struct stat st;
    int anchor = mount_anchor(r->dest, fs + 16, &st);
    if (anchor < 0)
        return -1;
    btrfs_root_info_t top = {0};
    struct query *q = malloc(sizeof(*q));
    int result = -1;
    if (!q || ioctl(anchor, BT_GETINFO, &top) < 0)
        goto done;
    for (unsigned kind = 252; kind >= 251; kind--) {
        struct hit h;
        uint64_t offset = little(uuid.p + 8, 8);
        if (find_item(anchor, q, 9, little(uuid.p, 8), kind, offset, offset,
                      &h) < 0) {
            if (errno == ENOENT)
                continue;
            goto done;
        }
        if (!h.length || h.length % 8) {
            errno = EIO;
            goto done;
        }
        /* Resolving a path reuses the search buffer. */
        unsigned char *ids = malloc(h.length);
        if (!ids)
            goto done;
        memcpy(ids, q->data + sizeof(h), h.length);
        int e = ENOENT;
        for (unsigned i = 0; i < h.length; i += 8) {
            uint64_t id = little(ids + i, 8);
            int fd = open_root_id(anchor, top.id, st.st_ino, q, id);
            if (fd < 0) {
                if (errno != ENOENT) {
                    e = errno;
                    break;
                }
                continue;
            }
            unsigned char info[1024] = {0};
            btrfs_root_info_t item = {0};
            if (ioctl(fd, BT_FS_INFO, info) == 0 &&
                !memcmp(fs + 16, info + 16, 16) &&
                ioctl(fd, BT_GETINFO, &item) == 0 && item.id == id &&
                (item.flags & 1) &&
                !memcmp(item.uuids + (kind == 252 ? 32 : 0), uuid.p, 16) &&
                item.transids[kind == 252 ? 2 : 0] == generation) {
                result = fd;
                break;
            }
            close(fd);
        }
        free(ids);
        if (result >= 0 || e != ENOENT) {
            errno = e;
            goto done;
        }
    }
    errno = ENOENT;
done:;
    int e = errno;
    free(q);
    close(anchor);
    errno = e;
    return result;
}
static int begin_root(struct receive *r, unsigned cmd, field *a) {
    if (component(a[A_PATH], r->name) < 0)
        return -1;
    int parent = -1;
    if (cmd == C_SNAPSHOT &&
        (parent = source_root(r, a[A_CLONE_UUID], number(a[A_CLONE_TRANSID]))) <
            0)
        return -1;
    int rc =
        subvol_op(r->stage, "root",
                  cmd == C_SUBVOL ? BT_VOL_CREATE2 : BT_SNAP_CREATE2, parent);
    int e = errno;
    if (parent >= 0)
        close(parent);
    if (rc < 0)
        return fail(e);
    r->created_root = 1;
    r->root = openat(r->stage, "root",
                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (r->root < 0)
        return -1;
    memset(&r->info, 0, sizeof(r->info));
    memcpy(r->info.uuid, a[A_UUID].p, 16);
    r->info.stransid = number(a[A_TRANSID]);
    return 0;
}
static int finish(struct receive *r) {
    uint64_t ro = 2;
    if (ioctl(r->root, BT_SET_RECEIVED, &r->info) < 0 ||
        ioctl(r->root, BT_SETFLAGS, &ro) < 0)
        return -1;
    if (syscall(SYS_renameat2, r->stage, "root", r->dest, r->name, 1) < 0)
        return -1;
    close(r->root);
    r->root = -1;
    r->created_root = 0;
    return 0;
}
static int xattr_at(location *l, field name, field value, int remove) {
    char attr[NAME_MAX + 1];
    if (!name.n || name.n > NAME_MAX)
        return fail(EINVAL);
    memcpy(attr, name.p, name.n);
    attr[name.n] = 0;
    int cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cwd < 0)
        return -1;
    int rc = fchdir(l->dir);
    if (!rc)
        rc = remove ? lremovexattr(l->name, attr)
                    : lsetxattr(l->name, attr, value.p, value.n, 0);
    int e = errno;
    if (fchdir(cwd) < 0) {
        e = errno;
        rc = -1;
    }
    close(cwd);
    errno = e;
    return rc;
}
static int write_at(int fd, field data, uint64_t off) {
    if (off > INT64_MAX || data.n > (uint64_t)INT64_MAX - off)
        return fail(EFBIG);
    while (data.n) {
        ssize_t n = pwrite(fd, data.p, data.n, off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? -1 : fail(EIO);
        off += n;
        data.p += n;
        data.n -= n;
    }
    return 0;
}
static int inode_data_policy(int fd, struct query *q, uint64_t *policy) {
    struct stat st;
    struct hit h;
    if (fstat(fd, &st) < 0 || find_item(fd, q, 0, st.st_ino, 1, 0, 0, &h) < 0)
        return -1;
    if (h.length < 72)
        return fail(EIO);
    *policy = little(q->data + sizeof(h) + 64, 8) & 3;
    return 0;
}
/* Linux send can issue CLONE before FILEATTR. Convert just that range in an
 * unlinked scratch file so other ranges in the destination keep their policy. */
static int clone_mixed_policy(int stage, int out, const btrfs_clone_range_t *range) {
    uint64_t src, dst;
    struct query *q = malloc(sizeof(*q));
    if (!q) return -1;
    int rc = inode_data_policy(range->fd, q, &src);
    if (!rc) rc = inode_data_policy(out, q, &dst);
    free(q);
    if (rc < 0) return rc;
    if (!((src ^ dst) & 1)) return fail(EINVAL);

    int tmp = openat(stage, "clone", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (tmp < 0) return -1;
    rc = unlinkat(stage, "clone", 0);
    btrfs_clone_range_t into_tmp = *range;
    into_tmp.dest_offset = 0;
    btrfs_clone_range_t from_tmp = *range;
    from_tmp.fd = tmp;
    from_tmp.src_offset = 0;
    if (!rc) rc = ioctl(tmp, A20_BTRFS_RECEIVE_FILEATTR, &src);
    if (!rc) rc = ioctl(tmp, BT_CLONE_RANGE, &into_tmp);
    if (!rc) rc = ioctl(tmp, A20_BTRFS_RECEIVE_FILEATTR, &dst);
    if (!rc) rc = ioctl(out, BT_CLONE_RANGE, &from_tmp);
    int saved = errno;
    close(tmp);
    errno = saved;
    return rc;
}
static int clone_data(struct receive *r, int out, field *a) {
    int same = !memcmp(r->info.uuid, a[A_CLONE_UUID].p, 16) &&
               r->info.stransid == number(a[A_CLONE_TRANSID]);
    int root =
        same ? dup(r->root)
             : source_root(r, a[A_CLONE_UUID], number(a[A_CLONE_TRANSID]));
    if (root < 0)
        return -1;
    location l;
    int rc = locate(root, a[A_CLONE_PATH], &l, 0);
    if (!rc) {
        struct stat st;
        int stat_ok = fstatat(l.dir, l.name, &st, AT_SYMLINK_NOFOLLOW);
        if (stat_ok < 0 || !S_ISREG(st.st_mode)) {
            int e = stat_ok < 0 ? errno : EINVAL;
            close(l.dir);
            close(root);
            return fail(e ? e : EINVAL);
        }
        int fd = openat(l.dir, l.name,
                        O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            rc = -1;
        else {
            btrfs_clone_range_t range = {.fd = fd,
                                         .src_offset =
                                             number(a[A_CLONE_OFFSET]),
                                         .length = number(a[A_CLONE_LEN]),
                                         .dest_offset = number(a[A_OFFSET])};
            rc = range.length ? ioctl(out, BT_CLONE_RANGE, &range) : 0;
            if (rc < 0 && errno == EINVAL)
                rc = clone_mixed_policy(r->stage, out, &range);
            int e = errno;
            close(fd);
            errno = e;
        }
        int e = errno;
        close(l.dir);
        errno = e;
    }
    int e = errno;
    close(root);
    errno = e;
    return rc;
}
static int file_flags(location *l, uint64_t btrfs) {
    static const unsigned flags[] = {0,  0x800000, 0,  0x400, 0,       8,
                                     16, 32,       64, 128,   0x10000, 4};
    unsigned value = 0;
    for (unsigned i = 0; i < 12; i++)
        if (btrfs & (1ull << i))
            value |= flags[i];
    struct stat st;
    if (fstatat(l->dir, l->name, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
        return fail(EINVAL);
    int fd =
        openat(l->dir, l->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = ioctl(fd, A20_BTRFS_RECEIVE_FILEATTR, &btrfs);
    if (rc < 0 && errno == ENOTTY) {
        /* Linux's generic ioctl exposes neither a standalone NODATASUM flag nor
         * the ability to change NODATACOW after extents have been allocated. */
        unsigned before = 0;
        if ((btrfs & ~(0xfffull | (1ull << 32))) || (btrfs & 4) ||
            (btrfs & 3) == 1 || (S_ISREG(st.st_mode) && (btrfs & 3) == 2)) {
            rc = fail(EOPNOTSUPP);
        } else if (!(rc = ioctl(fd, BT_FS_GETFLAGS, &before))) {
            value |= before & A20_FS_VERITY_FL;
            if (value != before) {
                rc = ioctl(fd, BT_FS_SETFLAGS, &value);
                if (!rc) rc = ioctl(fd, BT_FS_GETFLAGS, &before);
                if (!rc && before != value) rc = fail(EOPNOTSUPP);
            }
        }
    }
    int e = errno;
    close(fd);
    errno = e;
    return rc;
}
static int operate(struct receive *r, unsigned cmd, field *a) {
    location l, other;
    int metadata = cmd == C_CHMOD || cmd == C_CHOWN || cmd == C_UTIMES ||
                   cmd == C_SETXATTR || cmd == C_REMOVEXATTR ||
                   cmd == C_FILE_ATTR;
    if (locate(r->root, a[A_PATH], &l, metadata) < 0)
        return -1;
    int rc = -1, fd = -1;
    switch (cmd) {
        case C_MKDIR:
            rc = mkdirat(l.dir, l.name, 0700);
            break;
        case C_MKFILE:
            fd = openat(l.dir, l.name,
                        O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC,
                        0600);
            if (fd >= 0)
                rc = 0;
            break;
        case C_MKFIFO:
        case C_MKSOCK:
        case C_MKNOD: {
            uint64_t mode = number(a[A_MODE]), dev = number(a[A_RDEV]);
            if (cmd == C_MKNOD && (mode > UINT16_MAX || dev > UINT32_MAX ||
                                   (!S_ISCHR(mode) && !S_ISBLK(mode)))) {
                errno = EBADMSG;
                break;
            }
            mode_t type = cmd == C_MKFIFO ? S_IFIFO : cmd == C_MKSOCK ? S_IFSOCK : mode & S_IFMT;
            rc = mknodat(l.dir, l.name, type | 0600, cmd == C_MKNOD ? dev : 0);
            break;
        }
        case C_SYMLINK: {
            if (a[A_LINK].n >= PATH_MAX) {
                errno = ENAMETOOLONG;
                break;
            }
            char *target = strndup((const char *)a[A_LINK].p, a[A_LINK].n);
            if (target) {
                rc = symlinkat(target, l.dir, l.name);
                free(target);
            }
            break;
        }
        case C_RENAME:
        case C_HARDLINK:
            if (locate(r->root, a[cmd == C_RENAME ? A_PATH_TO : A_LINK], &other,
                       0) < 0)
                break;
            rc = cmd == C_RENAME
                     ? renameat(l.dir, l.name, other.dir, other.name)
                     : linkat(other.dir, other.name, l.dir, l.name, 0);
            {
                int e = errno;
                close(other.dir);
                errno = e;
            }
            break;
        case C_UNLINK:
        case C_RMDIR:
            rc = unlinkat(l.dir, l.name, cmd == C_RMDIR ? AT_REMOVEDIR : 0);
            break;
        case C_SETXATTR:
        case C_REMOVEXATTR:
            rc = xattr_at(&l, a[A_XNAME], a[A_XDATA], cmd == C_REMOVEXATTR);
            break;
        case C_CHOWN:
            if (number(a[A_UID]) >= UINT32_MAX ||
                number(a[A_GID]) >= UINT32_MAX) {
                errno = EOVERFLOW;
                break;
            }
            rc = fchownat(l.dir, l.name, number(a[A_UID]), number(a[A_GID]),
                          AT_SYMLINK_NOFOLLOW);
            break;
        case C_UTIMES: {
            struct timespec times[2];
            for (unsigned i = 0; i < 2; i++) {
                field f = a[i ? A_MTIME : A_ATIME];
                times[i] =
                    (struct timespec){little(f.p, 8), little(f.p + 8, 4)};
            }
            rc = utimensat(l.dir, l.name, times, AT_SYMLINK_NOFOLLOW);
            break;
        }
        case C_FILE_ATTR:
            rc = file_flags(&l, number(a[A_FILEATTR]));
            break;
        case C_UPDATE_EXTENT:
            errno = ENODATA;
            break;
        case C_CHMOD: {
            struct stat st;
            if (fstatat(l.dir, l.name, &st, AT_SYMLINK_NOFOLLOW) < 0)
                break;
            if (S_ISLNK(st.st_mode)) {
                errno = ELOOP;
                break;
            }
            // The staging directory is private. chmod must not open device nodes.
            rc = fchmodat(l.dir, l.name, number(a[A_MODE]) & 07777, 0);
            break;
        }
        default: {
            struct stat st;
            if (fstatat(l.dir, l.name, &st, AT_SYMLINK_NOFOLLOW) < 0)
                break;
            if (!S_ISREG(st.st_mode)) {
                errno = EINVAL;
                break;
            }
            fd = openat(l.dir, l.name,
                        (cmd == C_ENABLE_VERITY ? O_RDONLY : O_WRONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0)
                break;
            if (cmd == C_ENABLE_VERITY) {
                a20_verity_enable_t args = {.version = 1, .algorithm = number(a[A_VERITY_ALGORITHM]),
                    .block_size = number(a[A_VERITY_BLOCK]), .salt_size = a[A_VERITY_SALT].n,
                    .salt_ptr = (uintptr_t)a[A_VERITY_SALT].p, .sig_size = a[A_VERITY_SIG].n,
                    .sig_ptr = (uintptr_t)a[A_VERITY_SIG].p};
                rc = ioctl(fd, A20_FS_IOC_ENABLE_VERITY, &args);
            } else if (cmd == C_WRITE)
                rc = write_at(fd, a[A_DATA], number(a[A_OFFSET]));
            else if (cmd == C_TRUNCATE)
                rc = ftruncate(fd, number(a[A_SIZE]));
            else if (cmd == C_CLONE)
                rc = clone_data(r, fd, a);
            else if (cmd == C_ENCODED_WRITE) {
                struct iovec iov = {(void *)a[A_DATA].p, a[A_DATA].n};
                btrfs_encoded_io_t io = {.iov = (uintptr_t)&iov,
                                         .count = 1,
                                         .offset = number(a[A_OFFSET]),
                                         .length = number(a[A_FILE_LEN]),
                                         .ram = number(a[A_RAM_LEN]),
                                         .within = number(a[A_RAM_OFFSET]),
                                         .compression =
                                             number(a[A_COMPRESSION]),
                                         .encryption = number(a[A_ENCRYPTION])};
                ssize_t n = ioctl(fd, BT_ENCODED_WRITE, &io);
                rc = n == (ssize_t)iov.iov_len ? 0 : n < 0 ? -1 : fail(EIO);
            } else if (cmd == C_FALLOCATE)
                rc = fallocate(fd, number(a[A_FALLOC_MODE]),
                               number(a[A_OFFSET]), number(a[A_SIZE]));
            else
                errno = EOPNOTSUPP;
        }
    }
    int e = errno;
    if (fd >= 0)
        close(fd);
    close(l.dir);
    errno = e;
    return rc;
}
static int consume(struct receive *r) {
    unsigned version = 0, completed = 0;
    for (;;) {
        unsigned char head[17];
        int got = read_exact(head, 10, 1);
        if (got <= 0)
            return got == 0 && completed && r->root < 0 ? 0
                   : got < 0                            ? -1
                                                        : fail(EBADMSG);
        if (!memcmp(head, "btrfs-stre", 10)) {
            if (r->root >= 0 || read_exact(head + 10, 7, 0) < 0 ||
                memcmp(head, "btrfs-stream\0", 13))
                return fail(EBADMSG);
            version = little(head + 13, 4);
            if (version < 1 || version > 3)
                return fail(EOPNOTSUPP);
            got = read_exact(head, 10, 0);
            if (got < 0)
                return -1;
        }
        if (!version)
            return fail(EBADMSG);
        size_t len = little(head, 4);
        unsigned cmd = little(head + 4, 2);
        uint32_t wanted = little(head + 6, 4);
        memset(head + 6, 0, 4);
        if (version == 1 && len > 65536 - 10)
            return fail(EBADMSG);
        unsigned char *payload = malloc(len ? len : 1);
        if (!payload)
            return -1;
        field attrs[A_VERITY_SIG + 1] = {0};
        int rc = read_exact(payload, len, 0);
        if (rc >= 0 && crc32c(crc32c(0, head, 10), payload, len) != wanted)
            rc = fail(EBADMSG);
        if (rc >= 0)
            rc = unpack(version, cmd, payload, len, attrs);
        if (!rc) {
            if (cmd == C_SUBVOL || cmd == C_SNAPSHOT) {
                if (r->root >= 0) {
                    rc = finish(r);
                    if (!rc)
                        completed++;
                }
                if (!rc)
                    rc = begin_root(r, cmd, attrs);
            } else if (r->root < 0)
                rc = fail(EBADMSG);
            else if (cmd == C_END) {
                rc = finish(r);
                if (!rc)
                    completed++;
            } else
                rc = operate(r, cmd, attrs);
        }
        int e = errno;
        free(payload);
        if (rc < 0) {
            fprintf(stderr, "receive command %u: %s\n", cmd, strerror(e));
            return fail(e);
        }
    }
}
int receive_stream(const char *destination) {
    struct receive r = {.root = -1, .stage = -1};
    r.dest = open(destination, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (r.dest < 0)
        return -1;
    int rc = -1, created = 0;
    for (;;) {
        uint64_t random;
        if (getrandom(&random, sizeof(random), 0) != (ssize_t)sizeof(random))
            break;
        snprintf(r.stage_name, sizeof(r.stage_name), ".a20-receive-%016llx",
                 (unsigned long long)random);
        if (mkdirat(r.dest, r.stage_name, 0700) == 0) {
            created = 1;
            break;
        }
        if (errno != EEXIST)
            break;
    }
    if (created)
        r.stage = openat(r.dest, r.stage_name,
                         O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (r.stage >= 0) {
        struct stat st;
        if (fstat(r.stage, &st) == 0) {
            if (st.st_uid != geteuid() || (st.st_mode & 077) != 0)
                rc = fail(EPERM);
            else
                rc = consume(&r);
        }
    }
    int e = errno;
    if (r.root >= 0)
        close(r.root);
    if (r.stage >= 0) {
        if (r.created_root)
            subvol_op(r.stage, "root", BT_SNAP_DESTROY2, 0);
        close(r.stage);
    }
    if (created && unlinkat(r.dest, r.stage_name, AT_REMOVEDIR) < 0 && !rc) {
        rc = -1;
        e = errno;
    }
    close(r.dest);
    errno = e;
    return rc;
}
