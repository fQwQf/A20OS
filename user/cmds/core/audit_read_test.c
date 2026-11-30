/*
 * Native audit-ring conformance test.
 *
 * A root task reads the bounded security audit ring after exercising
 * setuid(2); the ring must contain credential events.  A root task that
 * drops its capabilities must lose access even though euid is still 0, and
 * a non-root task holding only ambient CAP_AUDIT_READ must gain it.  The
 * test executes itself once more to cross the exec boundary and prove that
 * the ambient grant, not the uid, is what the syscall checks.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "a20_types.h"

#ifndef SYS_a20_audit_read
#define SYS_a20_audit_read 926
#endif
#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#define PR_CAP_AMBIENT_RAISE 2
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#endif

#define CAP_SETGID 7
#define CAP_SETUID 6
#define CAP_AUDIT_READ 37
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
    memset(data, 0, sizeof(struct cap_data) * 2);
    struct cap_header hdr = { .version = CAP_VERSION_3, .pid = 0 };
    return (int)syscall(SYS_capget, &hdr, data);
}

static int cap_set(const struct cap_data data[2])
{
    struct cap_header hdr = { .version = CAP_VERSION_3, .pid = 0 };
    return (int)syscall(SYS_capset, &hdr, data);
}

static int64_t audit_read(struct a20_audit_read_args *args)
{
    return syscall(SYS_a20_audit_read, args);
}

static void init_args(struct a20_audit_read_args *args,
                      struct a20_audit_event *events)
{
    memset(args, 0, sizeof(*args));
    args->size = sizeof(*args);
    args->version = 1;
    args->events = (uint64_t)(uintptr_t)events;
    args->max_events = 16;
    args->after_seq = 0;
}

static int ambient_child(void)
{
    struct a20_audit_event events[16];
    struct a20_audit_read_args args;
    if (geteuid() == 0) {
        fprintf(stderr, "AUDIT_READ_TEST: ambient child still runs as root\n");
        return 20;
    }

    init_args(&args, events);
    memset(events, 0, sizeof(events));
    int64_t rc = audit_read(&args);
    if (rc != 0 || args.count == 0) {
        fprintf(stderr, "AUDIT_READ_TEST: ambient CAP_AUDIT_READ read failed "
                        "rc=%ld count=%u\n",
                (long)rc, args.count);
        return 21;
    }

    /* Ambient is a subset of permitted and inheritable, so clear it before
     * dropping the sets; otherwise capset rightly refuses the inconsistent
     * intermediate state.  The same euid must then be denied. */
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) < 0) {
        fprintf(stderr, "AUDIT_READ_TEST: ambient clear: %s\n",
                strerror(errno));
        return 22;
    }
    struct cap_data zero[2];
    memset(zero, 0, sizeof(zero));
    if (cap_set(zero) < 0) {
        fprintf(stderr, "AUDIT_READ_TEST: capset clear: %s\n",
                strerror(errno));
        return 23;
    }
    init_args(&args, events);
    errno = 0;
    int64_t rc2 = audit_read(&args);
    if (rc2 != -1 || errno != EACCES) {
        fprintf(stderr, "AUDIT_READ_TEST: no-capability read rc=%ld errno=%d\n",
                (long)rc2, errno);
        return 24;
    }
    puts("AUDIT_READ_TEST: PASS");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--ambient") == 0)
        return ambient_child();

    struct a20_audit_event events[16];
    struct a20_audit_read_args args;
    init_args(&args, events);

    /* Exercise the credential-transition hook. */
    if (setuid(getuid()) < 0) {
        perror("setuid");
        return 1;
    }

    memset(events, 0, sizeof(events));
    int64_t rc = audit_read(&args);
    if (rc != 0) {
        fprintf(stderr, "AUDIT_READ_TEST: root read failed rc=%ld\n",
                (long)rc);
        return 2;
    }
    if (args.count == 0) {
        fprintf(stderr, "AUDIT_READ_TEST: ring unexpectedly empty\n");
        return 3;
    }
    int saw_cred = 0;
    for (uint32_t i = 0; i < args.count && i < 16; i++)
        if (events[i].type == 1 /* SEC_AUDIT_CRED_SETUID */)
            saw_cred = 1;
    if (!saw_cred) {
        fprintf(stderr, "AUDIT_READ_TEST: no credential event in %u records\n",
                args.count);
        return 4;
    }

    /* An euid-0 task that drops every capability must lose access; euid is
     * not the authority.  Run it in a child so the parent keeps its full set
     * for the ambient case below. */
    {
        pid_t pid = fork();
        if (pid < 0)
            return 30;
        if (pid == 0) {
            struct cap_data zero[2];
            memset(zero, 0, sizeof(zero));
            (void)prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
            if (cap_set(zero) < 0)
                _exit(31);
            init_args(&args, events);
            errno = 0;
            int64_t zrc = audit_read(&args);
            _exit((zrc == -1 && errno == EACCES) ? 0 : 32);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "AUDIT_READ_TEST: euid-0/capability-drop status=%d\n",
                    status);
            return 33;
        }
    }

    /* Narrow to the capabilities needed for the drop plus CAP_AUDIT_READ,
     * retain permitted across setuid, then raise the ambient bit.  The exec
     * below recomputes P'=E'=ambient. */
    struct cap_data data[2];
    if (cap_get(data) < 0)
        return 5;
    uint32_t low = (1u << CAP_SETUID) | (1u << CAP_SETGID);
    uint32_t audit_word = 1u << (CAP_AUDIT_READ - 32);
    data[0].effective = low;
    data[0].permitted = low;
    data[0].inheritable = 0;
    data[1].effective = audit_word;
    data[1].permitted = audit_word;
    data[1].inheritable = audit_word;
    if (cap_set(data) < 0) {
        fprintf(stderr, "AUDIT_READ_TEST: capset narrow: %s\n",
                strerror(errno));
        return 6;
    }
    if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) < 0)
        return 7;
    if (setgid(1000) < 0 || setuid(1000) < 0) {
        fprintf(stderr, "AUDIT_READ_TEST: drop: %s\n", strerror(errno));
        return 8;
    }
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_AUDIT_READ, 0, 0) < 0) {
        fprintf(stderr, "AUDIT_READ_TEST: ambient raise: %s\n",
                strerror(errno));
        return 9;
    }

    char *child_argv[] = { argv[0], "--ambient", NULL };
    execv(argv[0], child_argv);
    fprintf(stderr, "AUDIT_READ_TEST: execv: %s\n", strerror(errno));
    return 10;
}
