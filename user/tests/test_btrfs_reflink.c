/* Run inside a mounted Btrfs volume with a writable "live" subvolume. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct file_clone_range {
    int64_t src_fd;
    uint64_t src_offset, src_length, dest_offset;
};
#define FICLONE _IOW(0x94, 9, int)
#define FICLONERANGE _IOW(0x94, 13, struct file_clone_range)

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; \
} } while (0)

int main(void)
{
    char page[4096], observed;
    int src = open("ref-source", O_RDWR | O_CREAT | O_EXCL, 0600);
    int dst = open("live/ref-dest", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(src >= 0 && dst >= 0);
    for (int i = 0; i < 3; i++) {
        memset(page, 'a' + i, sizeof(page));
        CHECK(write(src, page, sizeof(page)) == sizeof(page));
        memset(page, 'X', sizeof(page));
        CHECK(write(dst, page, sizeof(page)) == sizeof(page));
    }
    char *a = mmap(NULL, 3 * sizeof(page), PROT_READ | PROT_WRITE, MAP_SHARED, src, 0);
    char *b = mmap(NULL, 3 * sizeof(page), PROT_READ | PROT_WRITE, MAP_SHARED, dst, 0);
    char *private = mmap(NULL, 3 * sizeof(page), PROT_READ | PROT_WRITE, MAP_PRIVATE, dst, 0);
    CHECK(a != MAP_FAILED && b != MAP_FAILED && private != MAP_FAILED);
    a[4110] = 'S';
    b[22] = 'D';
    b[8192] = 'Y';
    private[8193] = 'P';
    struct file_clone_range range = {
        .src_fd = src, .src_offset = 4096, .dest_offset = 8192, .src_length = 4096,
    };
    CHECK(ioctl(dst, FICLONERANGE, &range) == 0);
    CHECK(b[0] == 'X' && b[22] == 'D' && b[8192] == 'b' && b[8206] == 'S');
    CHECK(private[8193] == 'P');
    b[8206] = 'M';
    CHECK(msync(b, 3 * sizeof(page), MS_SYNC) == 0);
    CHECK(a[4110] == 'S');
    CHECK(pread(dst, &observed, 1, 8206) == 1 && observed == 'M');
    CHECK(ioctl(dst, FICLONE, (unsigned long)src) == 0);
    CHECK(b[0] == 'a' && b[4110] == 'S' && b[8192] == 'c');
    int ro = open("live/ref-dest", O_RDONLY);
    int wo = open("ref-source", O_WRONLY);
    int append = open("live/ref-dest", O_WRONLY | O_APPEND);
    CHECK(ro >= 0 && wo >= 0 && append >= 0);
    CHECK(ioctl(ro, FICLONE, (unsigned long)src) == -1 && errno == EBADF);
    CHECK(ioctl(dst, FICLONE, (unsigned long)wo) == -1 && errno == EBADF);
    CHECK(ioctl(append, FICLONE, (unsigned long)src) == -1 && errno == EBADF);
    CHECK(ioctl(src, FICLONE, (unsigned long)src) == -1 && errno == EINVAL);
    CHECK(ioctl(dst, FICLONERANGE, (void *)1) == -1 && errno == EFAULT);
    CHECK(munmap(a, 3 * sizeof(page)) == 0 && munmap(b, 3 * sizeof(page)) == 0);
    CHECK(munmap(private, 3 * sizeof(page)) == 0);
    close(append); close(wo); close(ro); close(dst); close(src);
    return 0;
}
