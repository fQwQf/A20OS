/* Run the same ioctl probe on A20OS and Linux. Export canonical metadata or
 * a measured digest to stdout so an independent implementation can compare. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <uapi/linux/btrfs_ioctl.h>
#include <uapi/linux/fsverity.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "line %d: %s, errno %d\n", __LINE__, #e, errno); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc >= 3);
    const char *path = argv[2];
    if (!strcmp(argv[1], "create-nocow")) {
        int wr = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
        CHECK(wr >= 0);
        unsigned flags = 0x800000; /* FS_NOCOW_FL */
        CHECK(ioctl(wr, BT_FS_SETFLAGS, &flags) == 0);
        unsigned char data[12288] = {0};
        for (size_t i = 0; i < 256; i++) data[8192+i] = (i * i + i * 13 + 51) % 251;
        CHECK(write(wr, data, sizeof(data)) == sizeof(data));
        return close(wr) < 0;
    }
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    if (!strcmp(argv[1], "enable") || !strcmp(argv[1], "enable-signed")) {
        CHECK(argc == 6);
        char *salt = argv[5];
        a20_verity_enable_t a = {.version = 1, .algorithm = atoi(argv[3]),
            .block_size = atoi(argv[4]), .salt_size = strlen(salt), .salt_ptr = (uintptr_t)salt};
        unsigned char signature[4601];
        if (!strcmp(argv[1], "enable-signed")) {
            for (size_t i = 0; i < sizeof(signature); i++) signature[i] = i % 253;
            a.sig_ptr = (uintptr_t)signature;
            a.sig_size = sizeof(signature);
        }
        int wr = open(path, O_RDWR);
        CHECK(wr >= 0);
        CHECK(ioctl(fd, A20_FS_IOC_ENABLE_VERITY, &a) < 0 && errno == ETXTBSY);
        struct stat st;
        CHECK(fstat(wr, &st) == 0);
        if (st.st_size > 0) {
            char *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, wr, 0);
            CHECK(map != MAP_FAILED);
            close(wr);
            CHECK(ioctl(fd, A20_FS_IOC_ENABLE_VERITY, &a) < 0 && errno == ETXTBSY);
            CHECK(munmap(map, 4096) == 0);
        } else close(wr);
        CHECK(ioctl(fd, A20_FS_IOC_ENABLE_VERITY, &a) == 0);
        CHECK(fsync(fd) == 0);
        CHECK(ioctl(fd, A20_FS_IOC_ENABLE_VERITY, &a) < 0 && errno == EEXIST);
    } else if (!strcmp(argv[1], "measure")) {
        struct { a20_verity_digest_t header; unsigned char bytes[64]; } digest = {0};
        CHECK(ioctl(fd, A20_FS_IOC_MEASURE_VERITY, &digest) < 0 && errno == EOVERFLOW);
        digest.header.size = sizeof(digest.bytes);
        CHECK(ioctl(fd, A20_FS_IOC_MEASURE_VERITY, &digest) == 0);
        CHECK(digest.header.size == 32 || digest.header.size == 64);
        for (size_t i = 0; i < digest.header.size; ++i) printf("%02x", digest.bytes[i]);
        puts("");
        uint32_t flags = 0;
        CHECK(ioctl(fd, BT_FS_GETFLAGS, &flags) == 0 && (flags & A20_FS_VERITY_FL));
        uint64_t statx[32];
        CHECK(syscall(SYS_statx, fd, "", AT_EMPTY_PATH, 0x7ff, statx) == 0);
        if (statx[7] & A20_FS_VERITY_FL) CHECK(statx[1] & A20_FS_VERITY_FL);
        CHECK(open(path, O_WRONLY) < 0 && (errno == EPERM || errno == EROFS));
        CHECK(open(path, O_RDONLY | O_TRUNC) < 0 && (errno == EPERM || errno == EROFS));
    } else if (!strcmp(argv[1], "unprotected")) {
        struct { a20_verity_digest_t header; unsigned char bytes[64]; } digest = {.header.size = 64};
        CHECK(ioctl(fd, A20_FS_IOC_MEASURE_VERITY, &digest) < 0 && errno == ENODATA);
    } else if (!strcmp(argv[1], "corrupt")) {
        unsigned char sample;
        CHECK(pread(fd, &sample, 1, 8192) == -1 && errno == EIO);
        CHECK(pread(fd, &sample, 1, 0) == 1);
        for (int shared = 0; shared <= 1; shared++) {
            pid_t pid = fork();
            CHECK(pid >= 0);
            if (!pid) {
                volatile unsigned char *p = mmap(NULL, 4096, PROT_READ,
                    shared ? MAP_SHARED : MAP_PRIVATE, fd, 8192);
                if (p == MAP_FAILED) _exit(2);
                (void)*p;
                _exit(3);
            }
            int status;
            CHECK(waitpid(pid, &status, 0) == pid);
            CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
        }
    } else if (!strcmp(argv[1], "metadata")) {
        CHECK(argc == 4);
        unsigned char buf[5003];
        a20_verity_metadata_t a = {.type = atoi(argv[3]), .length = sizeof(buf), .buf_ptr = (uintptr_t)buf};
        for (;;) {
            int n = ioctl(fd, A20_FS_IOC_READ_VERITY_METADATA, &a);
            if (a.type == 3 && n < 0 && errno == ENODATA) break;
            CHECK(n >= 0 && n <= (int)sizeof(buf));
            if (!n) break;
            CHECK(fwrite(buf, 1, n, stdout) == (size_t)n);
            a.offset += n;
        }
    } else return 2;
    return close(fd) < 0;
}
