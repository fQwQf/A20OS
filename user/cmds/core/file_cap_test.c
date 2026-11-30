/*
 * Minimal file-capability gate.
 *
 * As root, attach a revision-2 security.capability xattr to this binary,
 * exec it as uid 1000, and require the child to receive CAP_NET_BIND_SERVICE
 * in permitted/effective from the file masks.  The parent removes the xattr
 * afterwards so the image is not left modified.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_setxattr
#define SYS_setxattr 5
#endif
#ifndef SYS_removexattr
#define SYS_removexattr 14
#endif

#define CAP_NET_BIND_SERVICE 10
#define CAP_VERSION_3 0x20080522u
#define VFS_CAP_REVISION_2 0x02000000u
#define VFS_CAP_FLAGS_EFFECTIVE 0x00000001u

struct cap_header {
    uint32_t version;
    int pid;
};

struct cap_data {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int child_check(int expect_present)
{
    struct cap_header hdr = { .version = CAP_VERSION_3, .pid = 0 };
    struct cap_data data[2];
    memset(data, 0, sizeof(data));
    if (syscall(SYS_capget, &hdr, data) < 0) {
        fprintf(stderr, "FILE_CAP_TEST: child capget: %s\n", strerror(errno));
        return 1;
    }
    uint32_t bit = 1u << CAP_NET_BIND_SERVICE;
    int present = (data[0].permitted & bit) != 0 &&
                  (data[0].effective & bit) != 0;
    if (present != expect_present) {
        fprintf(stderr,
                "FILE_CAP_TEST: capability state wrong (p=%08x e=%08x)\n",
                data[0].permitted, data[0].effective);
        return 1;
    }
    puts(expect_present ? "FILE_CAP_TEST: child PASS"
                        : "FILE_CAP_TEST: no-file-cap child PASS");
    return 0;
}

static int run_child(const char *path, const char *mode)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            fprintf(stderr, "FILE_CAP_TEST: drop ids failed: %s\n",
                    strerror(errno));
            _exit(5);
        }
        char *args[3] = { (char *)path, (char *)mode, NULL };
        execv(path, args);
        fprintf(stderr, "FILE_CAP_TEST: execv: %s\n", strerror(errno));
        _exit(6);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--child") == 0)
        return child_check(1);
    if (argc == 2 && strcmp(argv[1], "--no-file-cap-child") == 0)
        return child_check(0);
    if (geteuid() != 0) {
        fprintf(stderr, "FILE_CAP_TEST: must start as root\n");
        return 77;
    }
    if (argc < 1 || !argv[0]) {
        fprintf(stderr, "FILE_CAP_TEST: no executable path\n");
        return 2;
    }

    uint8_t caps[20];
    put_le32(caps, VFS_CAP_REVISION_2 | VFS_CAP_FLAGS_EFFECTIVE);
    put_le32(caps + 4, 1u << CAP_NET_BIND_SERVICE);
    put_le32(caps + 8, 0);
    put_le32(caps + 12, 0);
    put_le32(caps + 16, 0);

    (void)syscall(SYS_removexattr, argv[0], "security.capability");
    long sr = syscall(SYS_setxattr, argv[0], "security.capability",
                      caps, sizeof(caps), 0);
    if (sr < 0) {
        fprintf(stderr, "FILE_CAP_TEST: setxattr: %s\n", strerror(errno));
        return 3;
    }

    int rc = run_child(argv[0], "--child");
    long rr = syscall(SYS_removexattr, argv[0], "security.capability");
    if (rc != 0) {
        fprintf(stderr, "FILE_CAP_TEST: file-cap child failed\n");
        return 9;
    }
    if (rr < 0 && errno != ENODATA) {
        fprintf(stderr, "FILE_CAP_TEST: removexattr: %s\n", strerror(errno));
        return 8;
    }
    rc = run_child(argv[0], "--no-file-cap-child");
    if (rc != 0) {
        fprintf(stderr, "FILE_CAP_TEST: capability survived removal\n");
        return 10;
    }
    puts("FILE_CAP_TEST: PASS");
    return 0;
}
