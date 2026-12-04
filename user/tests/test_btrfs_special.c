/* Exercise the same Btrfs inode and endpoint ABI on Linux and A20OS. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "%d: %s (errno %d)\n", __LINE__, #e, errno); return 1; } } while (0)

struct node {
    const char *name;
    unsigned mode, major, minor, dtype;
};

static const struct node nodes[] = {
    {"fifo", S_IFIFO | 0640, 0, 0, DT_FIFO},
    {"socket", S_IFSOCK | 0600, 0, 0, DT_SOCK},
    {"wide-char", S_IFCHR | 0624, 0xabc, 0xabcde, DT_CHR},
    {"wide-block", S_IFBLK | 0644, 0xfed, 0xdead0, DT_BLK},
    {"zero", S_IFCHR | 0666, 1, 5, DT_CHR},
};

static int create_nodes(void)
{
    umask(0);
    for (size_t i = 0; i < sizeof(nodes) / sizeof(*nodes); i++) {
        const struct node *n = &nodes[i];
        if (n->dtype == DT_SOCK) {
            umask(0077);
            int fd = socket(AF_UNIX, SOCK_STREAM, 0);
            struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "socket"};
            CHECK(fd >= 0 && bind(fd, (void *)&address, offsetof(struct sockaddr_un, sun_path) + 7) == 0);
            CHECK(listen(fd, 1) == 0);
            int client = socket(AF_UNIX, SOCK_STREAM, 0);
            CHECK(client >= 0 && connect(client, (void *)&address, offsetof(struct sockaddr_un, sun_path) + 7) == 0);
            int peer = accept(fd, NULL, NULL);
            char byte;
            CHECK(peer >= 0 && write(client, "S", 1) == 1 && read(peer, &byte, 1) == 1 && byte == 'S');
            CHECK(close(client) == 0 && close(peer) == 0 && close(fd) == 0);
            CHECK(chmod(n->name, n->mode & 07777) == 0);
            umask(0);
        } else {
            CHECK(mknod(n->name, n->mode, makedev(n->major, n->minor)) == 0);
        }
    }
    CHECK(link("fifo", "alias") == 0);
    CHECK(link("wide-char", "devlink") == 0);
    return 0;
}

static int verify(int updated)
{
    unsigned seen = 0;
    DIR *dir = opendir(".");
    CHECK(dir);
    for (struct dirent *de; (de = readdir(dir));) {
        for (size_t i = 0; i < sizeof(nodes) / sizeof(*nodes); i++) {
            const struct node *n = &nodes[i];
            const char *name = updated && n->dtype == DT_BLK ? "moved" : n->name;
            if (strcmp(name, de->d_name)) continue;
            CHECK(de->d_type == n->dtype);
            struct stat st;
            CHECK(lstat(name, &st) == 0 && st.st_mode == n->mode);
            unsigned minor_id = updated && n->dtype == DT_BLK ? 0xff001 : n->minor;
            CHECK(major(st.st_rdev) == n->major && minor(st.st_rdev) == minor_id);
            uint32_t sx[64];
            CHECK(syscall(SYS_statx, AT_FDCWD, name, AT_SYMLINK_NOFOLLOW, 0x7ff, sx) == 0);
            CHECK(sx[32] == n->major && sx[33] == minor_id);
            seen |= 1U << i;
        }
    }
    CHECK(closedir(dir) == 0 && seen == (1U << (sizeof(nodes) / sizeof(*nodes))) - 1);
    struct stat a, b;
    CHECK(stat("fifo", &a) == 0 && stat("alias", &b) == 0 && a.st_ino == b.st_ino && b.st_nlink == 2);
    CHECK(stat("wide-char", &a) == 0 && stat("devlink", &b) == 0 && a.st_ino == b.st_ino && b.st_nlink == 2);
    return 0;
}

static int endpoints(int nodev, int snapshot)
{
    char byte = 1;
    int fd = open("wide-char", O_PATH | O_NOFOLLOW);
    struct stat st;
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && minor(st.st_rdev) == 0xabcde);
    CHECK(read(fd, &byte, 1) == -1 && errno == EBADF);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EBADF);
    CHECK(close(fd) == 0);
    CHECK(open("socket", O_RDWR | O_NONBLOCK) == -1 && errno == ENXIO);
    if (nodev) {
        CHECK(open("zero", O_RDONLY) == -1 && errno == EACCES);
        fd = open("zero", O_PATH);
        CHECK(fd >= 0);
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
        CHECK(open(path, O_RDONLY) == -1 && errno == EACCES);
        CHECK(close(fd) == 0);
    } else {
        fd = open("zero", O_RDWR);
        CHECK(fd >= 0 && read(fd, &byte, 1) == 1 && byte == 0);
        CHECK(write(fd, "A", 1) == 1 && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_size == 0);
        CHECK(close(fd) == 0);
        CHECK(open("wide-char", O_RDONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    }
    CHECK(open("alias", O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    int reader = open("fifo", O_RDONLY | O_NONBLOCK);
    int writer = open("alias", O_WRONLY | O_NONBLOCK);
    CHECK(reader >= 0);
    CHECK(writer >= 0);
    ssize_t sent = write(writer, "X", 1);
    if (snapshot) CHECK(sent == -1 && errno == EROFS);
    else CHECK(sent == 1);
    CHECK(read(reader, &byte, 1) == 1 && byte == 'X');
    CHECK(close(reader) == 0 && close(writer) == 0);
    return 0;
}

int main(int argc, char **argv)
{
    CHECK(argc >= 3 && chdir(argv[2]) == 0);
    if (!strcmp(argv[1], "create")) return create_nodes();
    if (!strcmp(argv[1], "verify")) return verify(argc > 3);
    if (!strcmp(argv[1], "io")) return endpoints(argc > 3 && !strcmp(argv[3], "nodev"),
                                                    argc > 3 && !strcmp(argv[3], "snapshot"));
    if (!strcmp(argv[1], "update")) {
        umask(0);
        CHECK(unlink("wide-block") == 0);
        CHECK(mknod("moved", nodes[3].mode, makedev(nodes[3].major, 0xff001)) == 0);
        return 0;
    }
    if (!strcmp(argv[1], "unlinked")) {
        CHECK(mknod("open-fifo", S_IFIFO | 0600, 0) == 0);
        int fd = open("open-fifo", O_RDWR | O_NONBLOCK);
        struct stat st;
        char byte;
        CHECK(fd >= 0 && unlink("open-fifo") == 0);
        CHECK(fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) && st.st_nlink == 0);
        CHECK(write(fd, "U", 1) == 1 && read(fd, &byte, 1) == 1 && byte == 'U');
        CHECK(close(fd) == 0);
        return 0;
    }
    if (!strcmp(argv[1], "unprivileged")) {
        CHECK(setuid(65534) == 0);
        CHECK(mknod("denied", S_IFCHR | 0666, makedev(1, 5)) == -1 && errno == EPERM);
        CHECK(mknod("allowed-fifo", S_IFIFO | 0666, 0) == 0);
        CHECK(unlink("allowed-fifo") == 0);
        return 0;
    }
    if (!strcmp(argv[1], "isolate")) {
        CHECK(argc == 4);
        int reader = open("fifo", O_RDONLY | O_NONBLOCK);
        CHECK(reader >= 0 && open(argv[3], O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
        CHECK(close(reader) == 0);
        return 0;
    }
    return 2;
}
