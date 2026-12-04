#include "quota.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <uapi/linux/btrfs_ioctl.h>

static int invalid(void) {
    errno = EINVAL;
    return -1;
}

int btrfs_group_id(const char *s, uint64_t *out) {
    char *slash, *end;
    errno = 0;
    if (*s < '0' || *s > '9')
        return invalid();
    unsigned long long level = strtoull(s, &slash, 10);
    if (errno || level > UINT16_MAX || *slash != '/' || slash[1] < '0' ||
        slash[1] > '9')
        return invalid();
    unsigned long long id = strtoull(slash + 1, &end, 10);
    if (errno || *end || id >= (UINT64_C(1) << 48) || (!id && !level))
        return invalid();
    *out = (level << 48) | id;
    return 0;
}

// The search header is native-endian and the quota item is little-endian.
static int read_record(int fd, uint32_t type, uint64_t id, uint64_t out[5],
                       size_t min) {
    struct {
        btrfs_search_key_t key;
        unsigned char data[4096 - sizeof(btrfs_search_key_t)];
    } query = {.key = {.tree = 8,
                       .min_offset = id,
                       .max_offset = id,
                       .min_type = type,
                       .max_type = type,
                       .max_gen = UINT64_MAX,
                       .count = 1}};
    if (ioctl(fd, BT_TREE_SEARCH, &query) < 0)
        return -1;
    if (!query.key.count) {
        errno = ENOENT;
        return -1;
    }
    uint32_t len;
    memcpy(&len, query.data + 28, sizeof(len));
    if (len < min || len > sizeof(query.data) - 32) {
        errno = EIO;
        return -1;
    }
    for (size_t i = 0; i < min / 8; i++) {
        uint64_t raw;
        memcpy(&raw, query.data + 32 + 8 * i, 8);
        out[i] = le64toh(raw);
    }
    return 0;
}

static int run(int fd, int argc, char **argv) {
    const char *cmd = argv[0];
    if (!strcmp(cmd, "quota-status") && argc == 2) {
        uint64_t status[5];
        if (read_record(fd, 240, 0, status, 32) < 0) {
            if (errno != ENOENT)
                return -1;
            puts("disabled");
        } else
            puts(!(status[2] & 1)  ? "disabled"
                 : (status[2] & 8) ? "simple"
                                   : "full");
        return 0;
    }
    if (!strcmp(cmd, "usage") && (argc == 2 || argc == 3)) {
        uint64_t id, record[5];
        if (argc == 2) {
            btrfs_root_info_t info = {0};
            if (ioctl(fd, BT_GETINFO, &info) < 0)
                return -1;
            id = info.id;
        } else if (btrfs_group_id(argv[1], &id) < 0)
            return -1;
        if (read_record(fd, 242, id, record, 40) < 0)
            return -1;
        printf("Referenced %" PRIu64 " bytes  exclusive %" PRIu64 " bytes\n",
               record[1], record[3]);
        return 0;
    }
    uint64_t args[6] = {0};
    if (!strcmp(cmd, "limit")) {
        int exclusive = argc > 1 && !strcmp(argv[1], "-e");
        if (exclusive) {
            argv++;
            argc--;
        }
        if (argc != 3 && argc != 4)
            return invalid();
        if (argc == 4 && btrfs_group_id(argv[2], &args[0]) < 0)
            return -1;
        args[1] = exclusive ? 2 : 1;
        uint64_t *limit = &args[exclusive ? 3 : 2];
        if (!strcmp(argv[1], "none"))
            *limit = UINT64_MAX;
        else {
            char *end;
            errno = 0;
            *limit = strtoull(argv[1], &end, 10);
            if (errno || *end || *argv[1] < '0' || *argv[1] > '9')
                return invalid();
        }
        return ioctl(fd, BT_QGROUP_LIMIT, args);
    }
    if (!strcmp(cmd, "qgroup") && argc >= 4) {
        const char *action = argv[1];
        if (btrfs_group_id(argv[2], &args[1]) < 0)
            return -1;
        if (argc == 4 &&
            (!strcmp(action, "create") || !strcmp(action, "destroy"))) {
            args[0] = !strcmp(action, "create");
            return ioctl(fd, BT_QGROUP_CREATE, args);
        }
        if (argc == 5 &&
            (!strcmp(action, "assign") || !strcmp(action, "remove"))) {
            if (btrfs_group_id(argv[3], &args[2]) < 0)
                return -1;
            args[0] = !strcmp(action, "assign");
            return ioctl(fd, BT_QGROUP_ASSIGN, args);
        }
        return invalid();
    }
    if (!strcmp(cmd, "quota-enable") && argc == 2)
        args[0] = 1;
    else if (!strcmp(cmd, "quota-disable") && argc == 2)
        args[0] = 2;
    else if (!strcmp(cmd, "quota-enable") && argc == 3 &&
             !strcmp(argv[1], "--simple"))
        args[0] = 4;
    else
        return invalid();
    return ioctl(fd, BT_QUOTA_CTL, args);
}

int quota_command(int argc, char **argv) {
    if (argc < 2)
        return invalid();
    int fd = open(argv[argc - 1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = run(fd, argc, argv);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}
