#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <uapi/linux/btrfs_ioctl.h>
#include "stream.h"

static int source_id(int fd, const unsigned char fsid[16], uint64_t *id) {
    btrfs_root_info_t info = {0};
    unsigned char fs[1024] = {0};
    if (ioctl(fd, BT_FS_INFO, fs) < 0 || ioctl(fd, BT_GETINFO, &info) < 0)
        return -1;
    if (memcmp(fsid, fs + 16, 16)) {
        errno = EXDEV;
        return -1;
    }
    if (!(info.flags & 1)) {
        errno = EINVAL;
        return -1;
    }
    *id = info.id;
    return 0;
}

int send_stream(int argc, char **argv) {
    if (argc < 1) {
        errno = EINVAL;
        return -1;
    }
    int root = open(argv[argc - 1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0)
        return -1;
    uint64_t *clones = calloc(argc, sizeof(*clones));
    unsigned char fs[1024] = {0};
    btrfs_send_args_t args = {.fd = STDOUT_FILENO};
    const char *output = NULL;
    int rc = -1;
    if (!clones || ioctl(root, BT_FS_INFO, fs) < 0)
        goto done;
    for (int i = 0; i < argc - 1; i++) {
        const char *opt = argv[i];
        if (!strcmp(opt, "--compressed")) {
            if (!(args.flags & 8)) args.version = 2;
            args.flags |= 16 | 8;
            continue;
        }
        if (++i >= argc - 1) {
            errno = EINVAL;
            goto done;
        }
        if (!strcmp(opt, "-f"))
            output = argv[i];
        else if (!strcmp(opt, "--proto")) {
            if (strlen(argv[i]) != 1 || argv[i][0] < '0' || argv[i][0] > '3') {
                errno = EINVAL;
                goto done;
            }
            args.flags |= 8;
            args.version = argv[i][0] - '0';
        } else if (!strcmp(opt, "-p") || !strcmp(opt, "-c")) {
            int fd = open(argv[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd < 0)
                goto done;
            uint64_t id;
            int read_id = source_id(fd, fs + 16, &id), e = errno;
            close(fd);
            errno = e;
            if (read_id < 0)
                goto done;
            if (opt[1] == 'p')
                args.parent = id;
            else
                clones[args.count++] = id;
        } else {
            errno = EINVAL;
            goto done;
        }
    }
    if (output &&
        (args.fd =
             open(output, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666)) < 0)
        goto done;
    args.clones = (uintptr_t)clones;
    rc = ioctl(root, BT_SEND, &args);
done:;
    int e = errno;
    if (output && args.fd >= 0 && args.fd != STDOUT_FILENO &&
        close(args.fd) < 0 && !rc) {
        rc = -1;
        e = errno;
    }
    free(clones);
    close(root);
    errno = e;
    return rc;
}
