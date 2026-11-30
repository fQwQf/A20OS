/*
 * Ambient-capability and exec-channel conformance test.
 *
 * As root: narrow the permitted/inheritable sets to CAP_NET_BIND_SERVICE,
 * enable SECBIT_KEEP_CAPS, drop to uid 1000, raise the ambient bit, then exec
 * this same binary.  The child must see the capability in its effective set
 * even though the executable has no file capability and is not set-id.
 *
 * Also checks the PR_CAP_AMBIENT bounds and the lower/clear transitions.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#define PR_CAP_AMBIENT_IS_SET 1
#define PR_CAP_AMBIENT_RAISE 2
#define PR_CAP_AMBIENT_LOWER 3
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#endif

#define CAP_NET_BIND_SERVICE 10
#define CAP_LAST_CAP 40
#define CAP_VERSION_3 0x20080522u

struct cap_header {
    uint32_t version;
    int pid;
};

struct cap_data {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};

static int cap_get(struct cap_data data[2])
{
    struct cap_header hdr = { .version = CAP_VERSION_3, .pid = 0 };
    return (int)syscall(SYS_capget, &hdr, data);
}

static int cap_set(const struct cap_data data[2])
{
    struct cap_header hdr = { .version = CAP_VERSION_3, .pid = 0 };
    return (int)syscall(SYS_capset, &hdr, data);
}

static int child_check(void)
{
    struct cap_data data[2];
    memset(data, 0, sizeof(data));
    if (cap_get(data) < 0) {
        fprintf(stderr, "AMBIENT_CAP_TEST: child capget: %s\n", strerror(errno));
        return 1;
    }
    if (!(data[0].effective & (1u << CAP_NET_BIND_SERVICE))) {
        fprintf(stderr, "AMBIENT_CAP_TEST: ambient cap missing from effective "
                        "set after exec (eff=%08x)\n", data[0].effective);
        return 1;
    }
    int set = (int)prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET,
                         CAP_NET_BIND_SERVICE, 0, 0);
    if (set != 1) {
        fprintf(stderr, "AMBIENT_CAP_TEST: ambient bit not preserved (%d)\n",
                set);
        return 1;
    }
    puts("AMBIENT_CAP_TEST: PASS");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--child") == 0)
        return child_check();

    if (geteuid() != 0) {
        fprintf(stderr, "AMBIENT_CAP_TEST: must start as root\n");
        return 77;
    }

    struct cap_data data[2];
    memset(data, 0, sizeof(data));
    if (cap_get(data) < 0)
        return 2;
    uint32_t bit = 1u << CAP_NET_BIND_SERVICE;
    /* Keep CAP_SETUID/CAP_SETGID until the drop below succeeds; only the
     * bind-service bit is inheritable and therefore eligible for ambient. */
    uint32_t keep = (1u << 6) | (1u << 7) | bit;
    data[0].effective = keep;
    data[0].permitted = keep;
    data[0].inheritable = bit;
    data[1].effective = data[1].permitted = data[1].inheritable = 0;
    if (cap_set(data) < 0) {
        fprintf(stderr, "AMBIENT_CAP_TEST: capset: %s\n", strerror(errno));
        return 3;
    }

    /* Ambient is not allowed to exceed permitted/inheritable. */
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_BIND_SERVICE + 1,
              0, 0) != -1 || errno != EPERM) {
        fprintf(stderr, "AMBIENT_CAP_TEST: raise outside P&I not refused\n");
        return 4;
    }
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_LAST_CAP + 1, 0, 0) != -1
        || errno != EINVAL) {
        fprintf(stderr, "AMBIENT_CAP_TEST: out-of-range cap not EINVAL\n");
        return 5;
    }

    if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) < 0)
        return 6;
    if (setgid(1000) < 0 || setuid(1000) < 0)
        return 7;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_BIND_SERVICE,
              0, 0) < 0) {
        fprintf(stderr, "AMBIENT_CAP_TEST: raise after setuid: %s\n",
                strerror(errno));
        return 8;
    }
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_NET_BIND_SERVICE,
              0, 0) != 1)
        return 9;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, CAP_NET_BIND_SERVICE,
              0, 0) < 0)
        return 10;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_NET_BIND_SERVICE,
              0, 0) != 0)
        return 11;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_BIND_SERVICE,
              0, 0) < 0)
        return 12;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) < 0)
        return 13;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_BIND_SERVICE,
              0, 0) < 0)
        return 14;

    char *args[] = { argv[0], "--child", NULL };
    execv(argv[0], args);
    fprintf(stderr, "AMBIENT_CAP_TEST: execv: %s\n", strerror(errno));
    return 15;
}
