/* Manage subvolumes from a minimal RAMFS using the Linux Btrfs ioctls. */
#include "btrfs/stream.h"
#include "btrfs/quota.h"
#include "btrfs/balance.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uapi/linux/btrfs_ioctl.h>
#include <uapi/linux/fsverity.h>

static int change(unsigned long req, const char *path, int source, int readonly, const btrfs_qgroup_inherit_t *inherit)
{
    char *copy = strdup(path);
    if (!copy) return -1;
    size_t n = strlen(copy);
    while (n && copy[n - 1] == '/') copy[--n] = 0;
    char *slash = strrchr(copy, '/');
    const char *name = slash ? slash + 1 : copy;
    btrfs_vol_args_v2_t args = {.fd = source, .flags = readonly ? 2 : 0};
    if (inherit) {
        args.flags |= BT_QGROUP_INHERIT;
        args.inherit_size = sizeof(*inherit) + inherit->count * sizeof(uint64_t);
        args.inherit_ptr = (uintptr_t)inherit;
    }
    if (!*name || strlen(name) > 255) {
        free(copy);
        errno = n ? ENAMETOOLONG : EINVAL;
        return -1;
    }
    strcpy(args.name, name);
    if (slash) *slash = 0;
    int parent = open(slash ? (*copy ? copy : "/") : ".", O_RDONLY | O_DIRECTORY);
    int rc = parent < 0 ? -1 : ioctl(parent, req, &args);
    int saved = errno;
    if (parent >= 0) close(parent);
    free(copy);
    errno = saved;
    return rc;
}

static int new_root(int argc, char **argv, int snapshot)
{
    int readonly = 0, source = -1, rc = -1;
    int paths = snapshot ? 2 : 1;
    btrfs_qgroup_inherit_t *inherit = NULL;
    while (argc > paths && argv[0][0] == '-') {
        if (!strcmp(argv[0], "--")) { argc--; argv++; break; }
        if (snapshot && !strcmp(argv[0], "-r")) readonly = 1;
        else if (!strcmp(argv[0], "-i") && argc >= 2) {
            if (!inherit) {
                inherit = calloc(1, sizeof(*inherit) + sizeof(uint64_t) * (size_t)argc);
                if (!inherit) goto done;
            }
            if (btrfs_group_id(argv[1], &inherit->groups[inherit->count]) < 0) goto done;
            inherit->count++;
            argc--; argv++;
        } else { errno = EINVAL; goto done; }
        argc--; argv++;
    }
    if (argc != paths) { errno = EINVAL; goto done; }
    if (snapshot && (source = open(argv[0], O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) goto done;
    rc = change(snapshot ? BT_SNAP_CREATE2 : BT_VOL_CREATE2, argv[argc-1], source, readonly, inherit);
done:;
    int saved = errno;
    if (source >= 0) close(source);
    free(inherit);
    errno = saved;
    return rc;
}

/* Search headers are native-endian. Packed root references contain little-endian
 * fields and the name immediately after the 18-byte prefix. */
static int list_roots(int fd)
{
    struct {
        btrfs_search_key_t key;
        unsigned char data[4096 - sizeof(btrfs_search_key_t)];
    } page = {.key = {.tree = 1, .min_object = 256, .max_object = ~0ull - 255,
                      .max_offset = ~0ull, .max_type = 255, .max_gen = ~0ull}};
    puts("ID  Parent  Directory  Name");
    for (;;) {
        page.key.count = 4096;
        if (ioctl(fd, BT_TREE_SEARCH, &page) < 0) return -1;
        if (!page.key.count) return 0;
        size_t pos = 0;
        for (unsigned int i = 0; i < page.key.count; i++) {
            struct { unsigned long long transid, id, offset; unsigned int type, size; } h;
            if (sizeof(page.data) - pos < sizeof(h)) { errno = EIO; return -1; }
            memcpy(&h, page.data + pos, sizeof(h));
            pos += sizeof(h);
            if (h.size > sizeof(page.data) - pos) { errno = EIO; return -1; }
            if (h.type == 144) {
                unsigned long long dir;
                unsigned short namesize;
                if (h.size < 18) { errno = EIO; return -1; }
                memcpy(&dir, page.data + pos, sizeof(dir));
                memcpy(&namesize, page.data + pos + 16, sizeof(namesize));
                if (namesize != h.size - 18) { errno = EIO; return -1; }
                printf("%llu  %llu  %llu  %.*s\n", h.id, h.offset, dir, (int)namesize,
                       (const char *)page.data + pos + 18);
            }
            pos += h.size;
            page.key.min_object = h.id;
            page.key.min_type = h.type;
            page.key.min_offset = h.offset + 1;
            if (page.key.min_offset == 0 && ++page.key.min_type > 255) {
                page.key.min_type = 0;
                if (++page.key.min_object == 0) return 0;
            }
        }
    }
}

static int walk_devices(int fd, int (*visit)(int, const btrfs_dev_info_t *, void *), void *context)
{
    struct {
        btrfs_search_key_t key;
        unsigned char data[4096 - sizeof(btrfs_search_key_t)];
    } page = {.key = {.tree = 3, .min_object = 1, .max_object = 1, .max_offset = ~0ull,
                      .min_type = 216, .max_type = 216, .max_gen = ~0ull}};
    for (;;) {
        page.key.count = 30;
        if (ioctl(fd, BT_TREE_SEARCH, &page) < 0) return -1;
        if (!page.key.count) return 0;
        size_t pos = 0;
        for (unsigned i = 0; i < page.key.count; i++) {
            struct { unsigned long long transid, object, offset; unsigned type, size; } h;
            if (sizeof(page.data) - pos < sizeof(h)) { errno = EIO; return -1; }
            memcpy(&h, page.data + pos, sizeof(h));
            pos += sizeof(h);
            if (h.size != 98 || h.size > sizeof(page.data) - pos) { errno = EIO; return -1; }
            pos += h.size;
            btrfs_dev_info_t info = {.id = h.offset};
            if (ioctl(fd, BT_DEV_INFO, &info) < 0) return -1;
            int rc = visit(fd, &info, context);
            if (rc) return rc;
            if (!(page.key.min_offset = h.offset + 1)) return 0;
        }
    }
}

static int print_device(int fd, const btrfs_dev_info_t *info, void *context)
{
    (void)fd;
    (void)context;
    printf("%llu  %llu  %llu  %s\n", (unsigned long long)info->id,
           (unsigned long long)info->used, (unsigned long long)info->total,
           info->path[0] ? info->path : "missing");
    return 0;
}

static int list_devices(int fd)
{
    puts("ID  Used bytes  Total bytes  Device");
    return walk_devices(fd, print_device, NULL);
}

static int filesystem_df(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    btrfs_space_args_t header = {0};
    btrfs_space_args_t *args = NULL;
    int rc = ioctl(fd, BT_SPACE_INFO, &header);
    if (rc < 0) goto out;
    // One extra slot detects a new profile between the count and data calls.
    for (;;) {
        if (header.count >= (SIZE_MAX - sizeof(*args)) / sizeof(args->spaces[0])) {
            errno = EOVERFLOW; rc = -1; goto out;
        }
        size_t slots = (size_t)header.count + 1;
        free(args);
        args = calloc(1, sizeof(*args) + slots * sizeof(args->spaces[0]));
        if (!args) { rc = -1; goto out; }
        args->slots = slots;
        rc = ioctl(fd, BT_SPACE_INFO, args);
        if (rc < 0) goto out;
        if (args->count < slots) break;
        header.count = args->count;
    }
    puts("Type  Profile  Total(bytes)  Used(bytes)");
    for (uint64_t i = 0; i < args->count; i++) {
        const btrfs_space_info_t *row = &args->spaces[i];
        const char *kind = "Unknown", *profile = "Unknown";
        switch (row->flags & 7) {
        case 1: kind = "Data"; break;
        case 2: kind = "System"; break;
        case 4: kind = "Metadata"; break;
        case 5: kind = "Data+Metadata"; break;
        }
        switch (row->flags & ~7ULL) {
        case 0: profile = "SINGLE"; break;
        case 8: profile = "RAID0"; break;
        case 16: profile = "RAID1"; break;
        case 32: profile = "DUP"; break;
        case 64: profile = "RAID10"; break;
        case 128: profile = "RAID5"; break;
        case 256: profile = "RAID6"; break;
        case 512: profile = "RAID1C3"; break;
        case 1024: profile = "RAID1C4"; break;
        case BT_SPACE_GLOBAL_RSV: kind = "GlobalReserve"; profile = "-"; break;
        }
        printf("%s  %s  %llu  %llu\n", kind, profile, (unsigned long long)row->total, (unsigned long long)row->used);
    }
out:
    {
        int saved = errno;
        free(args);
        close(fd);
        errno = saved;
    }
    return rc;
}

static int clone_file(const char *source, const char *dest, btrfs_clone_range_t *range)
{
    int src = open(source, O_RDONLY);
    if (src < 0) return -1;
    int dst = open(dest, range ? O_WRONLY : (O_WRONLY | O_CREAT | O_EXCL), 0666);
    int rc = -1;
    if (dst >= 0) {
        if (range) {
            range->fd = src;
            rc = ioctl(dst, BT_CLONE_RANGE, range);
        } else {
            rc = ioctl(dst, BT_CLONE, (unsigned long)src);
        }
    }
    int saved = errno;
    if (dst >= 0) close(dst);
    close(src);
    errno = saved;
    return rc;
}

static int parse_bytes(const char *str, __UINT64_TYPE__ *value)
{
    char *end;
    errno = 0;
    *value = strtoull(str, &end, 10);
    return !errno && *str >= '0' && *str <= '9' && !*end;
}

static int change_device(const char *operation, const char *device, const char *mount)
{
    union { btrfs_vol_args_t old; btrfs_vol_args_v2_t v2; } args = {0};
    unsigned long req = !strcmp(operation, "add") ? BT_ADD_DEV : BT_RM_DEV;
    if (req == BT_RM_DEV && parse_bytes(device, &args.v2.devid)) {
        args.v2.flags = BT_DEVICE_SPEC_BY_ID;
        req = BT_RM_DEV_V2;
    } else {
        if (strlen(device) >= sizeof(args.old.name)) { errno = ENAMETOOLONG; return -1; }
        strcpy(args.old.name, device);
    }
    int fd = open(mount, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = ioctl(fd, req, &args);
    int saved = errno;
    close(fd);
    if (rc > 0) {
        if (rc == 7) fputs("Cannot remove the last writable device\n", stderr);
        else if ((rc >= 1 && rc <= 4) || rc == 9 || rc == 10) {
            static const char *const profile[] = {
                [1] = "RAID1", [2] = "RAID10", [3] = "RAID5", [4] = "RAID6",
                [9] = "RAID1C3", [10] = "RAID1C4"
            };
            fprintf(stderr, "Too few remaining devices for %s\n", profile[rc]);
        }
        else if (rc == 8) fputs("Another device operation is in progress\n", stderr);
        else if (rc == 6) fputs("No missing device on this volume\n", stderr);
        else fprintf(stderr, "Device operation refused by the filesystem (Btrfs error %d)\n", rc);
    }
    errno = saved;
    return rc;
}

struct scrub_command {
    unsigned long request;
    int readonly;
    unsigned workers;
};

static int scrub_one(int fd, uint64_t id, const struct scrub_command *op)
{
    btrfs_scrub_args_t a = {.devid = id, .end = UINT64_MAX, .flags = op->readonly};
    int rc = ioctl(fd, op->request, &a);
    if (rc < 0 && errno == ENOTCONN && op->request == A20_SCRUB_STATUS) {
        printf("devid %llu  no scrub recorded\n", (unsigned long long)id);
        return 0;
    }
    if (rc < 0) {
        perror("scrub");
        return 1;
    }
    static const char *const states[] = {"finished", "running", "finished", "canceled", "failed"};
    btrfs_scrub_progress_t *p = &a.progress;
    printf("devid %llu  %s  data %llu bytes  metadata %llu bytes  physical %llu  "
           "read %llu  checksum %llu  verify %llu  super %llu  corrected %llu  uncorrectable %llu  no-csum %llu  unverified %llu\n",
           (unsigned long long)id, a.state < 5 ? states[a.state] : "unknown",
           (unsigned long long)p->data_bytes, (unsigned long long)p->tree_bytes,
           (unsigned long long)p->last_physical, (unsigned long long)p->read_errors,
           (unsigned long long)p->csum_errors, (unsigned long long)p->verify_errors,
           (unsigned long long)p->super_errors, (unsigned long long)p->corrected,
           (unsigned long long)p->uncorrectable, (unsigned long long)p->no_csum,
           (unsigned long long)p->unverified);
    if (op->request == A20_SCRUB_STATUS) return 0;
    return p->uncorrectable || p->super_errors ||
           ((a.flags & BT_SCRUB_READONLY) && (p->csum_errors || p->verify_errors || p->read_errors)) ? 3 : 0;
}

static int scrub_member(int fd, const btrfs_dev_info_t *info, void *context)
{
    struct scrub_command *op = context;
    if (!info->path[0]) return 0;
    if (op->request == A20_SCRUB_STATUS) return scrub_one(fd, info->id, op);
    if (op->request == A20_SCRUB_RESUME) {
        btrfs_scrub_args_t a = {.devid = info->id};
        if (ioctl(fd, A20_SCRUB_STATUS, &a) < 0) return errno == ENOTCONN ? 0 : -1;
        if (a.state != BT_SCRUB_CANCELED) return 0;
    }
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        int result = scrub_one(fd, info->id, op);
        fflush(stdout);
        _exit(result);
    }
    op->workers++;
    return 0;
}

static int scrub_command(int argc, char **argv)
{
    if (argc < 2) goto usage;
    struct scrub_command op = {0};
    if (!strcmp(argv[0], "start")) op.request = BT_SCRUB;
    else if (!strcmp(argv[0], "resume")) op.request = A20_SCRUB_RESUME;
    else if (!strcmp(argv[0], "status")) op.request = A20_SCRUB_STATUS;
    else if (!strcmp(argv[0], "cancel") && argc == 2) op.request = BT_SCRUB_CANCEL;
    else goto usage;
    __UINT64_TYPE__ id = 0;
    for (int i = 1; i < argc-1; i++) {
        if (op.request == BT_SCRUB && !strcmp(argv[i], "-r")) op.readonly = 1;
        else if (op.request == BT_SCRUB && !strcmp(argv[i], "-B")) continue;
        else if (!strcmp(argv[i], "--devid") && i+1 < argc-1 && parse_bytes(argv[++i], &id) && id) continue;
        else goto usage;
    }
    int fd = open(argv[argc-1], O_RDONLY | O_DIRECTORY);
    if (fd < 0) { perror("scrub"); return 1; }
    int rc;
    if (op.request == BT_SCRUB_CANCEL) rc = ioctl(fd, BT_SCRUB_CANCEL, 0);
    else if (id) rc = scrub_one(fd, id, &op);
    else rc = walk_devices(fd, scrub_member, &op);
    if (!id && !rc && op.request == A20_SCRUB_RESUME && !op.workers) {
        fputs("No canceled scrub to resume\n", stderr);
        rc = 1;
    }
    if (rc < 0) { perror("scrub"); rc = 1; }
    while (op.workers) {
        int status;
        if (waitpid(-1, &status, 0) < 0) {
            if (errno == EINTR) continue;
            perror("waitpid");
            rc = 1;
            break;
        }
        op.workers--;
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (code && !rc) rc = code;
    }
    close(fd);
    return rc;
usage:
    fputs("Usage: a20-btrfs scrub start [-B] [-r] [--devid ID] PATH | scrub status|resume [--devid ID] PATH | scrub cancel PATH\n", stderr);
    return 2;
}

static int replace_device(int argc, char **argv)
{
    btrfs_replace_args_t args = {0};
    if (argc == 2 && !strcmp(argv[0], "status")) args.cmd = BT_REPLACE_STATUS;
    else if (argc == 2 && !strcmp(argv[0], "cancel")) args.cmd = BT_REPLACE_CANCEL;
    else if ((argc == 4 || (argc == 5 && !strcmp(argv[1], "-r"))) && !strcmp(argv[0], "start")) {
        args.start.avoid = argc == 5;
        const char *source = argv[argc - 3], *target = argv[argc - 2];
        if (strlen(source) >= sizeof(args.start.source) || strlen(target) >= sizeof(args.start.target)) {
            errno = ENAMETOOLONG; return -1;
        }
        if (!parse_bytes(source, &args.start.id)) strcpy(args.start.source, source);
        strcpy(args.start.target, target);
    } else {
        fputs("Usage: a20-btrfs replace start [-r] DEVICE_OR_ID TARGET PATH | replace status|cancel PATH\n", stderr);
        return 2;
    }
    int fd = open(argv[argc - 1], O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = ioctl(fd, BT_DEV_REPLACE, &args);
    int saved = errno;
    close(fd);
    errno = saved;
    if (rc < 0) return rc;
    if (rc || args.result) {
        fputs(args.result == BT_REPLACE_NOT_STARTED ? "No replacement to cancel\n" : "Another device operation is in progress\n", stderr);
        return 1;
    }
    if (args.cmd == BT_REPLACE_STATUS) {
        static const char *const states[] = {"never started", "running", "finished", "canceled", "suspended"};
        printf("%s  %llu.%llu%%  write errors %llu  uncorrectable read errors %llu\n",
            args.status.state < 5 ? states[args.status.state] : "unknown",
            (unsigned long long)(args.status.progress / 10), (unsigned long long)(args.status.progress % 10),
            (unsigned long long)args.status.write_errors, (unsigned long long)args.status.read_errors);
    }
    return 0;
}

static int file_verity(const char *operation, const char *path)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    int rc;
    if (!strcmp(operation, "enable")) {
        a20_verity_enable_t a = {.version = 1, .algorithm = 1, .block_size = 4096};
        rc = ioctl(fd, A20_FS_IOC_ENABLE_VERITY, &a);
    } else {
        struct { a20_verity_digest_t header; uint8_t digest[64]; } d = {.header.size = 64};
        rc = ioctl(fd, A20_FS_IOC_MEASURE_VERITY, &d);
        if (!rc) {
            printf("sha%u:", d.header.algorithm == 1 ? 256 : 512);
            for (unsigned i = 0; i < d.header.size; ++i) printf("%02x", d.digest[i]);
            printf("  %s\n", path);
        }
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

int main(int argc, char **argv)
{
    int rc = -1;
    if (argc == 4 && !strcmp(argv[1], "verity") &&
        (!strcmp(argv[2], "enable") || !strcmp(argv[2], "measure"))) {
        rc = file_verity(argv[2], argv[3]);
    } else if (argc == 4 && !strcmp(argv[1], "filesystem") && !strcmp(argv[2], "df")) {
        rc = filesystem_df(argv[3]);
    } else if (argc >= 2 && !strcmp(argv[1], "scrub")) {
        return scrub_command(argc - 2, argv + 2);
    } else if (argc >= 2 && !strcmp(argv[1], "balance")) {
        rc = balance_command(argc - 2, argv + 2);
    } else if (argc >= 2 && !strcmp(argv[1], "replace")) {
        rc = replace_device(argc - 2, argv + 2);
    } else if (argc >= 3 && !strcmp(argv[1], "send")) {
        rc = send_stream(argc - 2, argv + 2);
    } else if (argc == 3 && !strcmp(argv[1], "receive")) {
        rc = receive_stream(argv[2]);
    } else if (argc == 5 && !strcmp(argv[1], "receive") && !strcmp(argv[2], "-f")) {
        int fd = open(argv[3], O_RDONLY);
        if (fd >= 0) {
            if (dup2(fd, STDIN_FILENO) >= 0) rc = receive_stream(argv[4]);
            int saved = errno;
            if (fd != STDIN_FILENO) close(fd);
            errno = saved;
        }
    } else if (((argc == 5 && !strcmp(argv[2], "get")) ||
                (argc == 6 && !strcmp(argv[2], "set") &&
                 (!strcmp(argv[5], "true") || !strcmp(argv[5], "false")))) &&
               !strcmp(argv[1], "property") && !strcmp(argv[4], "ro")) {
        int fd = open(argv[3], O_RDONLY | O_DIRECTORY);
        if (fd >= 0) {
            uint64_t flags = 0;
            if (argc == 5) {
                rc = ioctl(fd, BT_GETFLAGS, &flags);
                if (!rc) puts(flags & 2 ? "ro=true" : "ro=false");
            } else {
                flags = !strcmp(argv[5], "true") ? 2 : 0;
                rc = ioctl(fd, BT_SETFLAGS, &flags);
            }
            int saved = errno;
            close(fd);
            errno = saved;
        }
    } else if (argc == 5 && !strcmp(argv[1], "device") &&
               (!strcmp(argv[2], "add") || !strcmp(argv[2], "remove"))) {
        rc = change_device(argv[2], argv[3], argv[4]);
    } else if (argc == 4 && !strcmp(argv[1], "clone"))
        rc = clone_file(argv[2], argv[3], NULL);
    else if (argc == 7 && !strcmp(argv[1], "clone-range")) {
        btrfs_clone_range_t range = {0};
        if (!parse_bytes(argv[4], &range.src_offset) || !parse_bytes(argv[5], &range.length) ||
            !parse_bytes(argv[6], &range.dest_offset)) {
            fputs("Offsets and length must be byte counts\n", stderr);
            return 2;
        }
        rc = clone_file(argv[2], argv[3], &range);
    } else if (argc >= 2 && (!strcmp(argv[1], "create") || !strcmp(argv[1], "snapshot"))) {
        rc = new_root(argc - 2, argv + 2, !strcmp(argv[1], "snapshot"));
    } else if (argc == 3 && !strcmp(argv[1], "delete")) {
        rc = change(BT_SNAP_DESTROY2, argv[2], 0, 0, NULL);
    } else if (argc >= 2 && (!strcmp(argv[1], "quota-enable") || !strcmp(argv[1], "quota-disable") ||
               !strcmp(argv[1], "quota-status") || !strcmp(argv[1], "qgroup") ||
               !strcmp(argv[1], "usage") || !strcmp(argv[1], "limit"))) {
        rc = quota_command(argc - 1, argv + 1);
    } else if (argc == 3 && (!strcmp(argv[1], "show") || !strcmp(argv[1], "list") || !strcmp(argv[1], "devices") || !strcmp(argv[1], "set-default"))) {
        int fd = open(argv[2], O_RDONLY | O_DIRECTORY);
        if (fd >= 0) {
            if (!strcmp(argv[1], "list")) {
                rc = list_roots(fd);
            } else if (!strcmp(argv[1], "devices")) {
                rc = list_devices(fd);
            } else {
                btrfs_root_info_t info = {0};
                rc = ioctl(fd, BT_GETINFO, &info);
                if (!rc && !strcmp(argv[1], "show"))
                    printf("ID %llu  parent %llu  %s\n", (unsigned long long)info.id,
                           (unsigned long long)info.parent, info.flags & 1 ? "readonly" : "writable");
                else if (!rc)
                    rc = ioctl(fd, BT_DEFAULT, &info.id);
            }
            int saved = errno;
            close(fd);
            errno = saved;
        }
    } else {
        fputs("Usage: a20-btrfs delete|list|show|devices|set-default PATH\n"
              "       a20-btrfs filesystem df PATH\n"
              "       a20-btrfs scrub start [-B] [-r] [--devid ID] PATH | scrub status|resume [--devid ID] PATH | scrub cancel PATH\n"
              "       a20-btrfs balance start [-f] [-dFILTERS] [-mFILTERS] [-sFILTERS] PATH | balance status|pause|resume|cancel PATH\n"
              "       a20-btrfs device add DEVICE PATH | device remove DEVICE_OR_ID|cancel PATH\n"
              "       a20-btrfs replace start [-r] DEVICE_OR_ID TARGET PATH | replace status|cancel PATH\n"
              "       a20-btrfs create [-i LEVEL/ID] PATH\n"
              "       a20-btrfs snapshot [-r] [-i LEVEL/ID] SOURCE DESTINATION\n"
              "       a20-btrfs send [-p PARENT] [-c CLONE] [--proto 0|1|2|3] [--compressed] [-f FILE] SNAPSHOT\n"
              "       a20-btrfs receive [-f FILE] DIRECTORY\n"
              "       a20-btrfs verity enable|measure FILE\n"
              "       a20-btrfs property get PATH ro | property set PATH ro true|false\n"
              "       a20-btrfs clone SOURCE NEW_FILE\n"
              "       a20-btrfs clone-range SOURCE DEST SRC_OFFSET LENGTH DEST_OFFSET\n"
              "       a20-btrfs quota-enable [--simple] PATH | quota-disable PATH\n"
              "       a20-btrfs quota-status PATH | usage [LEVEL/ID] PATH\n"
              "       a20-btrfs qgroup create|destroy LEVEL/ID PATH\n"
              "       a20-btrfs qgroup assign|remove CHILD PARENT PATH\n"
              "       a20-btrfs limit [-e] BYTES|none [LEVEL/ID] PATH\n", stderr);
        return 2;
    }
    if (rc < 0) perror(argv[1]);
    return rc != 0;
}
