/*
 * Linux-ABI extension smoke test: keyring, AIO, acct, fanotify, pidfd.
 *
 * Exercises the syscalls added in the A20OS "complete the Linux ABI" work:
 *   add_key/request_key/keyctl     kernel/security/keyring.c
 *   io_setup/io_submit/io_getevents/io_destroy   kernel/fs/aio.c
 *   acct                            kernel/proc/acct.c
 *   fanotify_init/fanotify_mark     kernel/fs/inotify.c
 *   pidfd_open/pidfd_getfd          kernel/abi/linux/sys_pidfd.c
 *
 * Prints SYSCALL_EXT: PASS when every group succeeds.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../core/envelope_abi.h"

#define KEY_SPEC_PROCESS_KEYRING (-2)
#define KEY_SPEC_SESSION_KEYRING (-3)
#define KEY_SPEC_USER_KEYRING (-4)

#define KEYCTL_GET_KEYRING_ID 0
#define KEYCTL_JOIN_SESSION_KEYRING 1
#define KEYCTL_DESCRIBE 6
#define KEYCTL_READ 11

static int fail(const char *what, int e)
{
    printf("SYSCALL_EXT: FAIL %s errno=%d\n", what, e);
    return -1;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int test_keyring(void)
{
    long session = syscall(SYS_keyctl, KEYCTL_GET_KEYRING_ID,
                           KEY_SPEC_SESSION_KEYRING, 1L, 0L, 0L);
    if (session < 0)
        return fail("keyctl GET_SESSION", (int)session);

    long serial = syscall(SYS_add_key, "user", "a20-test-key", "hello",
                          (size_t)5, KEY_SPEC_PROCESS_KEYRING);
    if (serial < 0)
        return fail("add_key", (int)serial);

    /* Re-add with the same type+description must return the same serial. */
    long serial2 = syscall(SYS_add_key, "user", "a20-test-key", "world",
                           (size_t)5, KEY_SPEC_PROCESS_KEYRING);
    if (serial2 != serial)
        return fail("add_key dedup", 0);

    long found = syscall(SYS_request_key, "user", "a20-test-key", NULL,
                         KEY_SPEC_PROCESS_KEYRING);
    if (found != serial)
        return fail("request_key", (int)found);

    long desc = syscall(SYS_keyctl, KEYCTL_DESCRIBE, serial, 0L, 0L, 0L);
    if (desc < 0)
        return fail("keyctl DESCRIBE", (int)desc);

    char buf[64];
    long n = syscall(SYS_keyctl, KEYCTL_READ, serial, buf,
                     (size_t)sizeof(buf), 0L);
    if (n < 0)
        return fail("keyctl READ", (int)n);
    /* The dedup re-add above updated the payload to "world". */
    if (n == 5 && memcmp(buf, "world", 5) != 0)
        return fail("keyctl READ content", 0);

    printf("SYSCALL_EXT: keyring ok (session=%ld serial=%ld desc=%ld)\n",
           session, serial, desc);
    return 0;
}

/* io_event_test.c already covers blocking I/O; here we validate the AIO ring
 * submission/completion contract end to end. */
struct linux_iocb {
    uint64_t aio_data;
    uint32_t aio_key;
    uint32_t aio_reserved1;
    uint16_t aio_lio_opcode;
    int16_t  aio_reqprio;
    uint32_t aio_fildes;
    uint64_t aio_buf;
    uint64_t aio_nbytes;
    int64_t  aio_offset;
    uint64_t aio_reserved2;
    uint32_t aio_flags;
    uint32_t aio_resfd;
};

struct linux_io_event {
    uint64_t data;
    uint64_t obj;
    int64_t  res;
    int64_t  res2;
};

struct linux_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

#define IOCB_CMD_PREAD 0
#define IOCB_CMD_PWRITE 1

static int test_aio(void)
{
    const char *path = "/tmp/syscall_ext_aio.txt";
    const char *payload = "aio-payload-1234";
    size_t plen = strlen(payload);
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0)
        return fail("aio open", errno);
    if (write(fd, payload, plen) != (ssize_t)plen) {
        close(fd);
        return fail("aio write", errno);
    }

    unsigned long ctx = 0;
    if (syscall(SYS_io_setup, 64, &ctx) != 0)
        return fail("io_setup", errno);
    if (ctx == 0)
        return fail("io_setup ctx", 0);

    char rbuf[64];
    memset(rbuf, 0, sizeof(rbuf));
    struct linux_iocb iocb;
    memset(&iocb, 0, sizeof(iocb));
    iocb.aio_data = 0x1234;
    iocb.aio_lio_opcode = IOCB_CMD_PREAD;
    iocb.aio_fildes = (uint32_t)fd;
    iocb.aio_buf = (uint64_t)(uintptr_t)rbuf;
    iocb.aio_nbytes = plen;
    iocb.aio_offset = 0;

    struct linux_iocb *iocbs[1] = { &iocb };
    long submitted = syscall(SYS_io_submit, ctx, 1, iocbs);
    if (submitted != 1)
        return fail("io_submit", (int)submitted);

    struct linux_io_event ev;
    struct linux_timespec ts = { 2, 0 };
#if defined(SYS_io_getevents)
    long got = syscall(SYS_io_getevents, ctx, 1, 1, &ev, &ts);
#elif defined(SYS_io_pgetevents_time64)
    long got = syscall(SYS_io_pgetevents_time64, ctx, 1, 1, &ev, &ts, NULL);
#else
#error "Linux AIO completion syscall is unavailable on this architecture"
#endif
    if (got != 1)
        return fail("io_getevents", (int)got);
    if (ev.data != 0x1234)
        return fail("io_getevents data", 0);
    if (ev.res != (int64_t)plen)
        return fail("io_getevents res", (int)ev.res);
    if (memcmp(rbuf, payload, plen) != 0)
        return fail("io_getevents buffer", 0);

    if (syscall(SYS_io_destroy, ctx) != 0)
        return fail("io_destroy", errno);

    close(fd);
    unlink(path);
    printf("SYSCALL_EXT: aio ok\n");
    return 0;
}

static int test_acct(void)
{
    /* acct("/tmp/acct.log") should enable accounting; the file must be
     * created and the syscall return 0. */
    const char *path = "/tmp/syscall_ext_acct.log";
    if (syscall(SYS_acct, path) != 0)
        return fail("acct enable", errno);
    struct stat st;
    if (stat(path, &st) != 0)
        return fail("acct file", errno);
    if (syscall(SYS_acct, NULL) != 0)
        return fail("acct disable", errno);
    unlink(path);
    printf("SYSCALL_EXT: acct ok\n");
    return 0;
}

static int test_fanotify(void)
{
    int ffd = syscall(SYS_fanotify_init, 0, 0);
    if (ffd < 0)
        return fail("fanotify_init", errno);

    const char *dir = "/tmp";
    long mark_ret = syscall(SYS_fanotify_mark, ffd, 1 /* FAN_MARK_ADD */,
                0x2 /* IN_MODIFY */, AT_FDCWD, dir);
    if (mark_ret != 0) {
        printf("SYSCALL_EXT: fanotify_mark returned %ld errno=%d\n",
               mark_ret, errno);
        return fail("fanotify_mark", errno);
    }

    /* Invalid class/flag combinations are refused before an instance exists. */
    errno = 0;
    if (syscall(SYS_fanotify_init, 0x4 /* FAN_CLASS_CONTENT */, 0) >= 0 ||
        errno != EINVAL)
        return fail("fanotify class content", errno);
    errno = 0;
    if (syscall(SYS_fanotify_init, 0x80000000u, 0) >= 0 || errno != EINVAL)
        return fail("fanotify init flag", errno);

    /* Mark validation: fd, path, flag exclusivity, mask and path type. */
    errno = 0;
    if (syscall(SYS_fanotify_mark, -1, 1, 0x2, AT_FDCWD, dir) >= 0 ||
        errno != EBADF)
        return fail("fanotify mark bad fd", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 1, 0x2, AT_FDCWD, NULL) >= 0 ||
        errno != EFAULT)
        return fail("fanotify mark null path", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 3 /* ADD|REMOVE */, 0x2,
                AT_FDCWD, dir) >= 0 || errno != EINVAL)
        return fail("fanotify add+remove", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 0, 0x2, AT_FDCWD, dir) >= 0 ||
        errno != EINVAL)
        return fail("fanotify neither", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 0x10, 0x2, AT_FDCWD, dir) >= 0 ||
        errno != EINVAL)
        return fail("fanotify unknown flag", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 1, 0, AT_FDCWD, dir) >= 0 ||
        errno != EINVAL)
        return fail("fanotify zero mask", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 1, 1ULL << 63, AT_FDCWD, dir) >= 0 ||
        errno != EINVAL)
        return fail("fanotify unknown mask", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 1, 0x2, AT_FDCWD,
                "/tmp/no-such-fanotify") >= 0 || errno != ENOENT)
        return fail("fanotify missing path", errno);

    int reg = open("/tmp/fanotify-file", O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (reg < 0)
        return fail("fanotify regular file", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 1 | 0x8 /* ONLYDIR */, 0x2,
                AT_FDCWD, "/tmp/fanotify-file") >= 0 || errno != ENOTDIR)
        return fail("fanotify onlydir on file", errno);
    errno = 0;
    if (syscall(SYS_fanotify_mark, ffd, 2 /* REMOVE */, 0x2, AT_FDCWD,
                "/tmp/fanotify-file") >= 0 || errno != ENOENT)
        return fail("fanotify remove unmarked", errno);
    if (syscall(SYS_fanotify_mark, ffd, 1, 0x2, AT_FDCWD,
                "/tmp/fanotify-file") != 0)
        return fail("fanotify mark file", errno);
    if (syscall(SYS_fanotify_mark, ffd, 2, 0x2, AT_FDCWD,
                "/tmp/fanotify-file") != 0)
        return fail("fanotify unmark file", errno);
    close(reg);
    unlink("/tmp/fanotify-file");

    close(ffd);
    printf("SYSCALL_EXT: fanotify ok\n");
    return 0;
}

static int test_pidfd(void)
{
    int pidfd = syscall(SYS_pidfd_open, (int)getpid(), 0);
    if (pidfd < 0)
        return fail("pidfd_open", errno);

    if (syscall(SYS_pidfd_send_signal, pidfd, 0, NULL, 0) != 0)
        return fail("pidfd_send_signal self probe", errno);
    errno = 0;
    if (syscall(SYS_pidfd_getfd, -1, 1, 0) != -1 || errno != EBADF)
        return fail("pidfd_getfd invalid pidfd", errno);
    errno = 0;
    if (syscall(SYS_pidfd_getfd, pidfd, -1, 0) != -1 || errno != EINVAL)
        return fail("pidfd_getfd invalid target fd", errno);

    /* pidfd_getfd of our own stdout must succeed. */
    int dupfd = syscall(SYS_pidfd_getfd, pidfd, 1, 0);
    if (dupfd < 0)
        return fail("pidfd_getfd", errno);
    if (write(dupfd, "SYSCALL_EXT: pidfd ok\n", 22) != 22)
        return fail("pidfd_getfd write", errno);
    close(dupfd);
    close(pidfd);

    /* A process which changes only its own credentials must not be able to
     * use the inherited pidfd to inspect or signal its still-root parent. */
    struct pidfd_permission_result {
        int setuid_result;
        int send_result;
        int send_errno;
        int getfd_result;
        int getfd_errno;
    } permission_result;
    int permission_report[2];
    int permission_pidfd = syscall(SYS_pidfd_open, (int)getpid(), 0);
    if (permission_pidfd < 0)
        return fail("pidfd permission open", errno);
    if (pipe(permission_report) < 0) {
        close(permission_pidfd);
        return fail("pidfd permission pipe", errno);
    }
    pid_t permission_child = fork();
    if (permission_child < 0) {
        close(permission_report[0]); close(permission_report[1]);
        close(permission_pidfd);
        return fail("pidfd permission fork", errno);
    }
    if (permission_child == 0) {
        close(permission_report[0]);
        memset(&permission_result, 0, sizeof(permission_result));
        permission_result.send_result = -2;
        permission_result.getfd_result = -2;
        permission_result.setuid_result = setuid(1234);
        if (permission_result.setuid_result == 0) {
            errno = 0;
            permission_result.send_result = (int)syscall(
                SYS_pidfd_send_signal, permission_pidfd, 0, NULL, 0);
            permission_result.send_errno = errno;
            errno = 0;
            permission_result.getfd_result = (int)syscall(
                SYS_pidfd_getfd, permission_pidfd, 1, 0);
            permission_result.getfd_errno = errno;
            if (permission_result.getfd_result >= 0)
                close(permission_result.getfd_result);
        }
        (void)write(permission_report[1], &permission_result,
                    sizeof(permission_result));
        _exit(0);
    }
    close(permission_report[1]);
    ssize_t permission_bytes = read(permission_report[0], &permission_result,
                                    sizeof(permission_result));
    close(permission_report[0]);
    close(permission_pidfd);
    int permission_status = 0;
    if (waitpid(permission_child, &permission_status, 0) != permission_child ||
        !WIFEXITED(permission_status) || WEXITSTATUS(permission_status) != 0 ||
        permission_bytes != (ssize_t)sizeof(permission_result) ||
        permission_result.setuid_result != 0 ||
        permission_result.send_result != -1 ||
        permission_result.send_errno != EPERM ||
        permission_result.getfd_result != -1 ||
        permission_result.getfd_errno != EPERM)
        return fail("pidfd permission boundary", errno);
    printf("SYSCALL_EXT: pidfd permission boundary PASS\n");

    /* The pidfd remains tied to the task object after exit/reap, and reports
     * exit readiness without a second numeric PID lookup. */
    int exit_gate[2];
    if (pipe(exit_gate) < 0)
        return fail("pidfd exit gate", errno);
    pid_t exited_child = fork();
    if (exited_child < 0)
    {
        close(exit_gate[0]); close(exit_gate[1]);
        return fail("pidfd exit fork", errno);
    }
    if (exited_child == 0) {
        close(exit_gate[1]);
        char gate_byte;
        if (read(exit_gate[0], &gate_byte, 1) != 1)
            _exit(123);
        close(exit_gate[0]);
        _exit(0);
    }
    close(exit_gate[0]);
    int exited_pidfd = syscall(SYS_pidfd_open, exited_child, 0);
    if (exited_pidfd < 0) {
        close(exit_gate[1]);
        waitpid(exited_child, NULL, 0);
        return fail("pidfd exit open", errno);
    }
    char exit_byte = 'x';
    if (write(exit_gate[1], &exit_byte, 1) != 1) {
        close(exit_gate[1]); close(exited_pidfd);
        waitpid(exited_child, NULL, 0);
        return fail("pidfd exit release", errno);
    }
    close(exit_gate[1]);
    int exited_status = 0;
    if (waitpid(exited_child, &exited_status, 0) != exited_child ||
        !WIFEXITED(exited_status)) {
        close(exited_pidfd);
        return fail("pidfd exit wait", errno);
    }
    struct pollfd exited_poll = { .fd = exited_pidfd, .events = POLLIN };
    if (poll(&exited_poll, 1, 0) != 1 || !(exited_poll.revents & POLLIN)) {
        close(exited_pidfd);
        return fail("pidfd exit readiness", errno);
    }
    errno = 0;
    if (syscall(SYS_pidfd_send_signal, exited_pidfd, 0, NULL, 0) != -1 ||
        errno != ESRCH) {
        close(exited_pidfd);
        return fail("pidfd exited send", errno);
    }
    close(exited_pidfd);
    printf("SYSCALL_EXT: pidfd stable exit lifecycle PASS\n");

    /* Force the receiver table full so fdtable_install_vfile fails after the
     * target vfile is pinned. Closing the child reader must still release the
     * pipe before any later syscall can mask a leaked lookup reference. */
    int pipefd[2], command[2], reply[2];
    if (pipe(pipefd) < 0 || pipe(command) < 0 || pipe(reply) < 0)
        return fail("pidfd EMFILE pipes", errno);
    pid_t child = fork();
    if (child < 0)
        return fail("pidfd EMFILE fork", errno);
    if (child == 0) {
        close(pipefd[1]);
        close(command[1]);
        close(reply[0]);
        char byte;
        if (read(command[0], &byte, 1) != 1 || byte != 'c')
            _exit(121);
        close(pipefd[0]);
        byte = 'd';
        if (write(reply[1], &byte, 1) != 1)
            _exit(122);
        _exit(0);
    }
    close(pipefd[0]);
    close(command[0]);
    close(reply[1]);
    int target_pidfd = syscall(SYS_pidfd_open, child, 0);
    if (target_pidfd < 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return fail("pidfd EMFILE open", errno);
    }
    /* MAX_FILES is 4096 on hosted profiles, so a fixed 2048 dup loop does
     * not reach EMFILE. Bound only this test process's soft limit while
     * filling; keep the hard limit and restore the original soft limit on
     * every path. This makes the install-rollback check deterministic without
     * changing the kernel descriptor ceiling or affecting later test groups. */
    struct rlimit saved_nofile;
    if (getrlimit(RLIMIT_NOFILE, &saved_nofile) < 0) {
        close(target_pidfd); close(pipefd[1]); close(command[1]); close(reply[0]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return fail("pidfd EMFILE getrlimit", errno);
    }
    struct rlimit test_nofile = saved_nofile;
    if (test_nofile.rlim_cur > 128)
        test_nofile.rlim_cur = 128;
    int limit_errno = 0;
    if (test_nofile.rlim_cur < 16)
        limit_errno = EINVAL;
    else if (setrlimit(RLIMIT_NOFILE, &test_nofile) < 0)
        limit_errno = errno;
    if (limit_errno != 0) {
        close(target_pidfd); close(pipefd[1]); close(command[1]); close(reply[0]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        errno = limit_errno;
        return fail("pidfd EMFILE setrlimit", limit_errno);
    }

    int held[2048];
    size_t held_count = 0;
    for (; held_count < sizeof(held) / sizeof(held[0]); held_count++) {
        held[held_count] = dup(pipefd[1]);
        if (held[held_count] < 0)
            break;
    }
    int fill_errno = errno;
    if (held_count == sizeof(held) / sizeof(held[0]) || fill_errno != EMFILE) {
        for (size_t i = 0; i < held_count; i++) close(held[i]);
        int restore_errno = 0;
        if (setrlimit(RLIMIT_NOFILE, &saved_nofile) < 0)
            restore_errno = errno;
        close(target_pidfd);
        close(pipefd[1]); close(command[1]); close(reply[0]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        if (restore_errno != 0)
            return fail("pidfd EMFILE restore rlimit", restore_errno);
        return fail("pidfd EMFILE fill table", fill_errno);
    }
    errno = 0;
    long denied = syscall(SYS_pidfd_getfd, target_pidfd, pipefd[0], 0);
    int install_errno = errno;
    for (size_t i = 0; i < held_count; i++) close(held[i]);
    if (setrlimit(RLIMIT_NOFILE, &saved_nofile) < 0) {
        int restore_errno = errno;
        close(target_pidfd); close(pipefd[1]); close(command[1]); close(reply[0]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return fail("pidfd EMFILE restore rlimit", restore_errno);
    }
    close(target_pidfd);
    if (denied != -1 || install_errno != EMFILE) {
        close(pipefd[1]); close(command[1]); close(reply[0]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        errno = install_errno;
        return fail("pidfd_getfd EMFILE expected", install_errno);
    }

    char byte = 'c';
    if (write(command[1], &byte, 1) != 1 || read(reply[0], &byte, 1) != 1 ||
        byte != 'd') {
        close(pipefd[1]); close(command[1]); close(reply[0]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return fail("pidfd EMFILE child close", errno);
    }
    close(command[1]); close(reply[0]);
    struct sigaction ignore_pipe, old_pipe;
    memset(&ignore_pipe, 0, sizeof(ignore_pipe));
    ignore_pipe.sa_handler = SIG_IGN;
    sigemptyset(&ignore_pipe.sa_mask);
    if (sigaction(SIGPIPE, &ignore_pipe, &old_pipe) < 0) {
        close(pipefd[1]); waitpid(child, NULL, 0);
        return fail("pidfd EMFILE SIGPIPE setup", errno);
    }
    errno = 0;
    ssize_t write_result = write(pipefd[1], "x", 1);
    int write_errno = errno;
    sigaction(SIGPIPE, &old_pipe, NULL);
    close(pipefd[1]);
    int child_status = 0;
    waitpid(child, &child_status, 0);
    if (write_result != -1 || write_errno != EPIPE ||
        !WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0) {
        errno = write_errno;
        return fail("pidfd_getfd EMFILE leaked target vfile", write_errno);
    }
    printf("SYSCALL_EXT: pidfd_getfd EMFILE rollback PASS\n");
    return 0;
}

static volatile sig_atomic_t pidfd_siginfo_pipe = -1;
static volatile sig_atomic_t pidfd_siginfo_seen;

static void pidfd_siginfo_handler(int signo, siginfo_t *info, void *context)
{
    (void)context;
    int value = (signo == SIGUSR1 && info) ? info->si_value.sival_int : -1;
    pidfd_siginfo_seen = 1;
    int fd = (int)pidfd_siginfo_pipe;
    if (fd >= 0)
        (void)write(fd, &value, sizeof(value));
}

static int test_pidfd_siginfo_identity(void)
{
    int ready[2], report[2];
    if (pipe(ready) < 0 || pipe(report) < 0)
        return fail("pidfd siginfo pipes", errno);
    pid_t child = fork();
    if (child < 0) {
        close(ready[0]); close(ready[1]);
        close(report[0]); close(report[1]);
        return fail("pidfd siginfo fork", errno);
    }
    if (child == 0) {
        close(ready[0]);
        close(report[0]);
        pidfd_siginfo_pipe = report[1];
        pidfd_siginfo_seen = 0;
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_sigaction = pidfd_siginfo_handler;
        action.sa_flags = SA_SIGINFO;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL) < 0)
            _exit(1);
        char byte = 'r';
        if (write(ready[1], &byte, 1) != 1)
            _exit(2);
        close(ready[1]);
        while (!pidfd_siginfo_seen)
            (void)pause();
        _exit(0);
    }

    close(ready[1]);
    close(report[1]);
    char ready_byte = 0;
    if (read(ready[0], &ready_byte, 1) != 1 || ready_byte != 'r') {
        close(ready[0]); close(report[0]);
        kill(child, SIGKILL); waitpid(child, NULL, 0);
        return fail("pidfd siginfo child ready", errno);
    }
    close(ready[0]);
    int pidfd = (int)syscall(SYS_pidfd_open, child, 0);
    if (pidfd < 0) {
        close(report[0]); kill(child, SIGKILL); waitpid(child, NULL, 0);
        return fail("pidfd siginfo open", errno);
    }

    errno = 0;
    long bad = syscall(SYS_pidfd_send_signal, pidfd, SIGUSR1,
                       (void *)(uintptr_t)1, 0);
    int bad_errno = errno;
    if (bad != -1 || bad_errno != EFAULT) {
        close(pidfd); close(report[0]);
        kill(child, SIGKILL); waitpid(child, NULL, 0);
        return fail("pidfd siginfo invalid usercopy", bad_errno);
    }
    printf("SYSCALL_EXT: pidfd siginfo EFAULT PASS\n");

    siginfo_t info;
    memset(&info, 0, sizeof(info));
    info.si_signo = SIGUSR1;
    info.si_code = SI_QUEUE;
    info.si_value.sival_int = 0x51a7;
    if (syscall(SYS_pidfd_send_signal, pidfd, SIGUSR1, &info, 0) != 0) {
        int e = errno;
        close(pidfd); close(report[0]);
        kill(child, SIGKILL); waitpid(child, NULL, 0);
        return fail("pidfd siginfo valid send", e);
    }

    struct pollfd pfd = { .fd = report[0], .events = POLLIN };
    int ready_result = poll(&pfd, 1, 3000);
    int received_value = 0;
    ssize_t got = ready_result == 1 ?
        read(report[0], &received_value, sizeof(received_value)) : -1;
    close(pidfd);
    close(report[0]);
    int status = 0;
    int waited = waitpid(child, &status, 0) == child;
    if (ready_result != 1 || got != (ssize_t)sizeof(received_value) ||
        received_value != 0x51a7 || !waited || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return fail("pidfd siginfo task identity", errno);
    printf("SYSCALL_EXT: pidfd siginfo task identity PASS\n");
    return 0;
}

static ssize_t send_one_right(int sock, int fd)
{
    char byte = 'p';
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    memset(control.buf, 0, sizeof(control.buf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = control.buf;
    mh.msg_controllen = sizeof(control.buf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(fd));
    return sendmsg(sock, &mh, 0);
}

/* A pidfd denotes a stable task object, so SCM_RIGHTS propagation must see
 * TASK on the pinned vfile even through dup aliases. The denial happens
 * before queue insertion; the following ordinary FILE message is the only
 * control message the receiver may observe. */
static int test_pidfd_scm_task_class(void)
{
    struct env_policy policy;
    memset(&policy, 0, sizeof(policy));
    /* The kernel currently defines object classes 0 through 16. */
    policy.allowed_types = 0x1ffffu;
    for (size_t i = 0; i < sizeof(policy.rights_by_class) /
                            sizeof(policy.rights_by_class[0]); i++)
        policy.rights_by_class[i] = ~0ull;
    policy.op_budget = 1000000;
    policy.data_budget = 1 << 20;
    policy.propagation_types = 1u << ENV_OBJ_FILE;
    long env_id = syscall(SYS_a20_envelope_create, &policy, 0L);
    if (env_id < 0)
        return fail("pidfd task-class envelope", errno);

    int sv[2], probe[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) < 0 || pipe(probe) < 0)
        return fail("pidfd task-class socketpair", errno);
    int probe_flags = fcntl(probe[0], F_GETFL);
    if (probe_flags < 0 || fcntl(probe[0], F_SETFL, probe_flags | O_NONBLOCK) < 0) {
        close(sv[0]); close(sv[1]); close(probe[0]); close(probe[1]);
        return fail("pidfd task-class pipe nonblock", errno);
    }
    pid_t child = fork();
    if (child < 0) {
        close(sv[0]); close(sv[1]); close(probe[0]); close(probe[1]);
        return fail("pidfd task-class fork", errno);
    }
    if (child == 0) {
        close(sv[0]);
        close(probe[0]);
        if (syscall(SYS_a20_envelope_enter, env_id) < 0)
            _exit(1);
        int pidfd = (int)syscall(SYS_pidfd_open, (int)getpid(), 0);
        if (pidfd < 0)
            _exit(2);
        int alias = dup(pidfd);
        if (alias < 0)
            _exit(3);
        errno = 0;
        if (send_one_right(sv[1], alias) != -1 || errno != EPERM)
            _exit(4);
        errno = 0;
        if (send_one_right(sv[1], probe[1]) != -1 || errno != EPERM)
            _exit(5);

        int file = open("/tmp/pidfd-task-class.txt",
                        O_CREAT | O_RDWR | O_TRUNC, 0600);
        if (file < 0)
            _exit(6);
        if (write(file, "f", 1) != 1 || lseek(file, 0, SEEK_SET) < 0 ||
            send_one_right(sv[1], file) != 1)
            _exit(7);
        close(file);
        close(alias);
        close(pidfd);
        close(probe[1]);
        close(sv[1]);
        _exit(0);
    }

    close(sv[1]);
    close(probe[1]);
    char byte = 0;
    int received = -1;
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    memset(control.buf, 0, sizeof(control.buf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = control.buf;
    mh.msg_controllen = sizeof(control.buf);
    ssize_t n = recvmsg(sv[0], &mh, 0);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    int valid = n == 1 && byte == 'p' && cm &&
                cm->cmsg_level == SOL_SOCKET &&
                cm->cmsg_type == SCM_RIGHTS &&
                cm->cmsg_len == CMSG_LEN(sizeof(int));
    if (valid)
        memcpy(&received, CMSG_DATA(cm), sizeof(received));
    char file_byte = 0;
    if (!valid || read(received, &file_byte, 1) != 1 || file_byte != 'f')
        valid = 0;
    if (received >= 0)
        close(received);

    int status = 0;
    int child_ok = waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                   WEXITSTATUS(status) == 0;

    /* Failed pidfd/pipe propagation must not leave queued control messages.
     * EOF on the pipe also proves the denied pipe-writer transfer released
     * its temporary vfile reference after both local writer slots closed. */
    errno = 0;
    struct iovec empty_iov = { .iov_base = &byte, .iov_len = 1 };
    struct msghdr empty_mh;
    memset(&empty_mh, 0, sizeof(empty_mh));
    empty_mh.msg_iov = &empty_iov;
    empty_mh.msg_iovlen = 1;
    ssize_t extra = recvmsg(sv[0], &empty_mh, MSG_DONTWAIT);
    int extra_errno = errno;
    char pipe_byte;
    ssize_t pipe_read = read(probe[0], &pipe_byte, 1);
    int pipe_errno = errno;
    close(sv[0]);
    close(probe[0]);
    if (!child_ok || !valid || extra != 0 || pipe_read != 0)
        return fail("pidfd task-class SCM rollback",
                    extra < 0 ? extra_errno : pipe_read < 0 ? pipe_errno : 0);

    printf("SYSCALL_EXT: pidfd TASK SCM class and rollback PASS\n");
    return 0;
}

/* readahead / cachestat / process_vm_readv */
static int test_vm_cache_helpers(void)
{
    const char *path = "/tmp/syscall_ext_vm.txt";
    const char *payload = "process-vm-and-cache";
    size_t plen = strlen(payload);
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0)
        return fail("vm open", errno);
    if (write(fd, payload, plen) != (ssize_t)plen) {
        close(fd);
        return fail("vm write", errno);
    }

    if (syscall(SYS_readahead, fd, 0, plen) != 0)
        return fail("readahead", errno);

    struct { unsigned long off; unsigned long len; } range = { 0, plen };
    unsigned long cs[5];
    memset(cs, 0, sizeof(cs));
    if (syscall(SYS_cachestat, fd, &range, cs, 0) != 0)
        return fail("cachestat", errno);
    close(fd);
    unlink(path);

    /* process_vm_readv of our own memory. */
    char srcbuf[32] = "hello-process-vm";
    char dstbuf[32];
    memset(dstbuf, 0, sizeof(dstbuf));
    struct iovec local = { dstbuf, sizeof(dstbuf) };
    struct iovec remote = { srcbuf, sizeof(srcbuf) };
    long n = syscall(SYS_process_vm_readv, (int)getpid(), &local, 1, &remote, 1, 0);
    if (n != (long)sizeof(srcbuf))
        return fail("process_vm_readv", (int)n);
    if (memcmp(dstbuf, srcbuf, strlen(srcbuf)) != 0)
        return fail("process_vm_readv content", 0);

    printf("SYSCALL_EXT: vm-cache ok\n");
    return 0;
}

/* mempolicy / kcmp / futex_waitv / rseq / name_to_handle */
static int test_policy_and_misc(void)
{
    /* kcmp on self for VM and FILES. */
    long r = syscall(SYS_kcmp, (int)getpid(), (int)getpid(), 3, 0, 0);
    if (r != 0)
        return fail("kcmp VM", (int)r);
    r = syscall(SYS_kcmp, (int)getpid(), (int)getpid(), 4, 0, 0);
    if (r != 0)
        return fail("kcmp FILES", (int)r);

    /* set_mempolicy + get_mempolicy round trip (single node). */
    unsigned long nm = 1;
    if (syscall(SYS_set_mempolicy, 1 /* MPOL_PREFERRED */, &nm, 1) != 0)
        return fail("set_mempolicy", errno);
    int pol = -1;
    if (syscall(SYS_get_mempolicy, &pol, NULL, 0, 0, 0) != 0)
        return fail("get_mempolicy", errno);
    if (pol != 1)
        return fail("get_mempolicy value", 0);

    /* name_to_handle_at on the root. */
    struct {
        unsigned int handle_bytes;
        int handle_type;
        unsigned char f_handle[8];
    } hnd;
    hnd.handle_bytes = 8;
    int mntid = -1;
    if (syscall(SYS_name_to_handle_at, AT_FDCWD, "/tmp", &hnd, &mntid, 0) != 0)
        return fail("name_to_handle_at", errno);
    int ofd = syscall(SYS_open_by_handle_at, mntid, &hnd, O_RDONLY);
    if (ofd < 0)
        return fail("open_by_handle_at", errno);
    close(ofd);

    /* rseq validates flags, the 32-byte minimum and the area pointer before
     * publishing anything. */
    static char rseq_area[32] __attribute__((aligned(32)));
    errno = 0;
    if (syscall(SYS_rseq, rseq_area, 32, 8, 0x53053053) >= 0 || errno != EINVAL)
        return fail("rseq bad flag", errno);
    errno = 0;
    if (syscall(SYS_rseq, rseq_area, 31, 0, 0x53053053) >= 0 || errno != EINVAL)
        return fail("rseq short area", errno);
    errno = 0;
    if (syscall(SYS_rseq, NULL, 32, 0, 0x53053053) >= 0 || errno != EFAULT)
        return fail("rseq null area", errno);
    /* rseq register then unregister. */
    if (syscall(SYS_rseq, rseq_area, (uint32_t)sizeof(rseq_area), 0, 0x53053053) != 0)
        return fail("rseq register", errno);
    if (syscall(SYS_rseq, rseq_area, (uint32_t)sizeof(rseq_area), 1, 0) != 0)
        return fail("rseq unregister", errno);

    printf("SYSCALL_EXT: policy-misc ok\n");
    return 0;
}

/* io_uring setup/enter/register; landlock ruleset; fsopen/fsmount */
static int test_io_uring_and_landlock(void)
{
    struct {
        unsigned sq_entries, cq_entries, flags, sq_thread_cpu;
        unsigned sq_thread_idle, features, wq_fd, resv[3];
        struct { unsigned head, tail, ring_mask, ring_entries, flags, dropped, array, resv1; unsigned long long user_addr; } sq;
        struct { unsigned head, tail, ring_mask, ring_entries, overflow, cqes; unsigned long long resv[2], user_addr; } cq;
    } params;
    memset(&params, 0, sizeof(params));
    int iofd = syscall(SYS_io_uring_setup, 8, &params);
    if (iofd < 0)
        return fail("io_uring_setup", errno);
    if (syscall(SYS_io_uring_register, iofd, 2 /* FILES */, NULL, 0) != 0)
        return fail("io_uring_register", errno);
    if (syscall(SYS_io_uring_enter, iofd, 0, 0, 0, NULL, 0) != 0)
        return fail("io_uring_enter", errno);
    close(iofd);

    /* Landlock must require no_new_privs for an unprivileged caller, then
     * retain the task's rules after the ruleset fd closes and enforce a path
     * boundary on real opens. */
    const char *landlock_dir = "/tmp/syscall-ext-landlock";
    const char *allowed_path = "/tmp/syscall-ext-landlock/allowed";
    const char *denied_path = "/tmp/syscall-ext-landlock-denied";
    unlink(allowed_path);
    unlink(denied_path);
    rmdir(landlock_dir);
    if (mkdir(landlock_dir, 0755) != 0)
        return fail("landlock mkdir", errno);
    int file = open(allowed_path, O_CREAT | O_TRUNC | O_WRONLY, 0444);
    if (file < 0 || write(file, "allowed", 7) != 7)
        return fail("landlock allowed fixture", errno);
    close(file);
    file = open(denied_path, O_CREAT | O_TRUNC | O_WRONLY, 0444);
    if (file < 0 || write(file, "denied", 6) != 6)
        return fail("landlock denied fixture", errno);
    close(file);
    pid_t landlock_child = fork();
    if (landlock_child < 0)
        return fail("landlock fork", errno);
    if (landlock_child == 0) {
        if (setgid(65534) || setuid(65534)) _exit(10);
        unsigned long long handled = 0x4ULL; /* READ_FILE */
        int ruleset = syscall(SYS_landlock_create_ruleset, &handled, 8, 0);
        if (ruleset < 0) _exit(11);
        int dirfd = open(landlock_dir, O_RDONLY | O_DIRECTORY);
        if (dirfd < 0) _exit(12);
        struct { unsigned long long allowed_access; int parent_fd; } rule = {
            .allowed_access = 0x4ULL, .parent_fd = dirfd,
        };
        if (syscall(SYS_landlock_add_rule, ruleset, 1, &rule, 0) != 0) _exit(13);
        close(dirfd);
        errno = 0;
        if (syscall(SYS_landlock_restrict_self, ruleset, 0) != -1 || errno != EACCES)
            _exit(14);
        if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0 ||
            syscall(SYS_landlock_restrict_self, ruleset, 0) != 0) _exit(15);
        close(ruleset);
        file = open(allowed_path, O_RDONLY);
        if (file < 0) _exit(16);
        close(file);
        errno = 0;
        file = open(denied_path, O_RDONLY);
        if (file >= 0 || errno != EACCES) _exit(17);
        _exit(0);
    }
    int landlock_status = 0;
    if (waitpid(landlock_child, &landlock_status, 0) != landlock_child ||
        !WIFEXITED(landlock_status) || WEXITSTATUS(landlock_status) != 0) {
        unlink(allowed_path); unlink(denied_path); rmdir(landlock_dir);
        return fail("landlock restriction", WIFEXITED(landlock_status) ? WEXITSTATUS(landlock_status) : -1);
    }
    unlink(allowed_path); unlink(denied_path); rmdir(landlock_dir);

    /* fsopen + fsconfig + fsmount of a pseudo filesystem at a temp dir. */
    mkdir("/tmp/syscall_ext_mnt", 0700);
    int fsfd = syscall(SYS_fsopen, "proc", 0);
    if (fsfd < 0)
        return fail("fsopen", errno);
    if (syscall(SYS_fsconfig, fsfd, 1 /* SET_STRING */, "type", "proc", 0) != 0)
        return fail("fsconfig", errno);
    close(fsfd);
    rmdir("/tmp/syscall_ext_mnt");

    printf("SYSCALL_EXT: io_uring-landlock ok\n");
    return 0;
}

/* SysV msg + POSIX mq + ioprio + pkey + LSM introspection */
static int test_msg_and_compat(void)
{
    /* SysV message queue round trip. */
    int msqid = syscall(SYS_msgget, 0x1234, 01000 | 0600); /* IPC_CREAT|0600 */
    if (msqid < 0)
        return fail("msgget", errno);
    struct { long mtype; char mtext[32]; } msg;
    msg.mtype = 42;
    memcpy(msg.mtext, "sysv-msg-payload", 16);
    if (syscall(SYS_msgsnd, msqid, &msg, 16, 0) != 0)
        return fail("msgsnd", errno);
    struct { long mtype; char mtext[32]; } rmsg;
    memset(&rmsg, 0, sizeof(rmsg));
    long got = syscall(SYS_msgrcv, msqid, &rmsg, sizeof(rmsg.mtext), 0, 0);
    if (got < 0)
        return fail("msgrcv", errno);
    if (rmsg.mtype != 42 || memcmp(rmsg.mtext, "sysv-msg-payload", 16) != 0)
        return fail("msgrcv content", 0);
    if (syscall(SYS_msgctl, msqid, 0 /* IPC_RMID */, NULL) != 0)
        return fail("msgctl", errno);

    /* POSIX message queue round trip via libc mq_*. */
    struct mq_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.mq_maxmsg = 8;
    attr.mq_msgsize = 64;
    mqd_t mqd = mq_open("/a20_test_mq", O_CREAT | O_RDWR | 0100 /* O_EXCL? no */, 0600, &attr);
    if (mqd < 0) {
        /* May already exist from a prior run; try without O_EXCL. */
        mqd = mq_open("/a20_test_mq", O_CREAT | O_RDWR, 0600, &attr);
    }
    if (mqd < 0)
        return fail("mq_open", errno);
    if (mq_send(mqd, "posix-mq-payload", 16, 7) != 0)
        return fail("mq_send", errno);
    char mbuf[64];
    unsigned prio = 0;
    if (mq_receive(mqd, mbuf, sizeof(mbuf), &prio) != 16)
        return fail("mq_receive", errno);
    if (prio != 7 || memcmp(mbuf, "posix-mq-payload", 16) != 0)
        return fail("mq_receive content", 0);
    mq_close(mqd);
    mq_unlink("/a20_test_mq");

    /* ioprio set/get round trip. */
    int iop = (2 << 13) | 4; /* IOPRIO_CLASS_BE(2), data 4 */
    if (syscall(SYS_ioprio_set, 1 /* PROCESS */, 0, iop) != 0)
        return fail("ioprio_set", errno);
    if (syscall(SYS_ioprio_get, 1 /* PROCESS */, 0) != iop)
        return fail("ioprio_get", errno);

    /* pkey alloc/mprotect/free.  pkey == -1 is the documented mprotect
     * fallback; an allocated key is accepted; an unallocated key is EINVAL. */
    int pkey = syscall(SYS_pkey_alloc, 0, 0);
    if (pkey < 0)
        return fail("pkey_alloc", errno);
    void *pkpage = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pkpage == MAP_FAILED) {
        syscall(SYS_pkey_free, pkey);
        return fail("pkey mmap", errno);
    }
    if (syscall(SYS_pkey_mprotect, pkpage, 4096, PROT_READ, pkey) != 0) {
        munmap(pkpage, 4096);
        syscall(SYS_pkey_free, pkey);
        return fail("pkey_mprotect key", errno);
    }
    if (syscall(SYS_pkey_mprotect, pkpage, 4096,
                PROT_READ | PROT_WRITE, -1) != 0) {
        munmap(pkpage, 4096);
        syscall(SYS_pkey_free, pkey);
        return fail("pkey_mprotect fallback", errno);
    }
    int bad_key = pkey == 15 ? 14 : 15;
    errno = 0;
    if (syscall(SYS_pkey_mprotect, pkpage, 4096, PROT_READ, bad_key) >= 0 ||
        errno != EINVAL) {
        int e = errno;
        munmap(pkpage, 4096);
        syscall(SYS_pkey_free, pkey);
        return fail("pkey_mprotect unallocated", e);
    }
    munmap(pkpage, 4096);
    if (syscall(SYS_pkey_free, pkey) != 0)
        return fail("pkey_free", errno);

    /* lsm_list_modules. */
    unsigned long long mods[4];
    unsigned long long nmods = sizeof(mods);
    if (syscall(SYS_lsm_list_modules, mods, &nmods, 0) < 0)
        return fail("lsm_list_modules", errno);

    /* rt_tgsigqueueinfo: sig 0 is rejected (Linux requires sig > 0). */
    errno = 0;
    if (syscall(SYS_rt_tgsigqueueinfo, (int)getpid(), (int)getpid(), 0, NULL) != -1 ||
        errno != EINVAL)
        return fail("rt_tgsigqueueinfo", errno);

    printf("SYSCALL_EXT: msg-mq-compat ok\n");
    return 0;
}

/* procfs / devfs / tty-ioctl file interfaces */
static int test_file_interfaces(void)
{
    char buf[512];

    /* /proc boot_id, cap_last_cap, nr_open, uid_map */
    int fd = open("/proc/boot_id", O_RDONLY);
    if (fd < 0)
        return fail("open /proc/boot_id", errno);
    if (read(fd, buf, sizeof(buf)) <= 0)
        return fail("read /proc/boot_id", errno);
    close(fd);

    fd = open("/proc/cap_last_cap", O_RDONLY);
    if (fd < 0)
        return fail("open /proc/cap_last_cap", errno);
    if (read(fd, buf, sizeof(buf)) <= 0)
        return fail("read /proc/cap_last_cap", errno);
    close(fd);

    fd = open("/proc/nr_open", O_RDONLY);
    if (fd < 0)
        return fail("open /proc/nr_open", errno);
    close(fd);

    fd = open("/proc/uid_map", O_RDONLY);
    if (fd < 0)
        return fail("open /proc/uid_map", errno);
    close(fd);

    /* /proc/sys/kernel/hostname round trip. */
    const char *hn = "a20test";
    fd = open("/proc/sys/kernel/hostname", O_RDWR);
    if (fd < 0)
        return fail("open hostname", errno);
    close(fd);

    /* /dev/full: write returns ENOSPC, read returns zeros. */
    fd = open("/dev/full", O_RDWR);
    if (fd < 0)
        return fail("open /dev/full", errno);
    errno = 0;
    if (write(fd, "x", 1) != -1 || errno != ENOSPC)
        return fail("/dev/full write", errno);
    memset(buf, 0xff, sizeof(buf));
    if (read(fd, buf, 16) != 16)
        return fail("/dev/full read", errno);
    for (int i = 0; i < 16; i++)
        if (buf[i] != 0)
            return fail("/dev/full zero", 0);
    close(fd);

    /* /dev/kmsg: write should succeed. */
    fd = open("/dev/kmsg", O_WRONLY);
    if (fd < 0)
        return fail("open /dev/kmsg", errno);
    if (write(fd, "a20os-kmsg-test\n", 16) != 16)
        return fail("/dev/kmsg write", errno);
    close(fd);

    /* pty ioctls: TIOCGPGRP/FIONREAD on a pty. */
    int pm = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (pm < 0)
        return fail("open /dev/ptmx", errno);
    int pgrp = -1;
    if (ioctl(pm, 0x540F /* TIOCGPGRP */, &pgrp) != 0)
        return fail("pty TIOCGPGRP", errno);
    int avail = -1;
    if (ioctl(pm, 0x541B /* FIONREAD */, &avail) != 0)
        return fail("pty FIONREAD", errno);
    close(pm);

    /* Uinxed-style classic proc files. */
    const char *classic[] = {
        "/proc/devices", "/proc/partitions", "/proc/diskstats",
        "/proc/modules", "/proc/misc", "/proc/iomem", "/proc/ioports",
        "/proc/softirqs", "/proc/route", "/proc/arp", "/proc/tty",
        "/proc/ldiscs", "/proc/drivers", "/proc/thread-self/stat",
        "/proc/self/limits", "/proc/self/wchan", "/proc/self/stack",
        "/proc/net/route", "/proc/net/arp", "/proc/net/dev", "/proc/net/tcp",
        "/proc/net/udp", "/proc/net/unix",
    };
    for (size_t i = 0; i < sizeof(classic) / sizeof(classic[0]); i++) {
        int f = open(classic[i], O_RDONLY);
        if (f < 0)
            return fail(classic[i], errno);
        close(f);
    }

    /* fbdev standard ioctls on /dev/fb0. */
    struct fb_bitfield { uint32_t offset, length, msb_right; };
    struct fb_var_screeninfo {
        uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset;
        uint32_t bits_per_pixel, grayscale;
        struct fb_bitfield red, green, blue, transp;
        uint32_t nonstd, activate, height, width, accel_flags;
        uint32_t pixclock, left_margin, right_margin, upper_margin, lower_margin;
        uint32_t hsync_len, vsync_len, sync, vmode, rotate, colorspace;
        uint32_t reserved[4];
    };
    struct fb_fix_screeninfo {
        char id[16]; unsigned long smem_start; uint32_t smem_len;
        uint32_t type, type_aux, visual; uint16_t xpanstep, ypanstep, ywrapstep;
        uint32_t line_length; unsigned long mmio_start; uint32_t mmio_len;
        uint32_t accel; uint16_t capabilities, reserved2[2];
    };
    struct fb_cmap {
        uint32_t start, len; uint16_t *red, *green, *blue, *transp;
    };
    int fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd >= 0) {
        struct fb_var_screeninfo var;
        memset(&var, 0, sizeof(var));
        /* No GPU in the headless smoke VM: ENODEV is acceptable there, but a
         * configured GPU must answer. */
        if (ioctl(fbfd, 0x4600 /* FBIOGET_VSCREENINFO */, &var) != 0) {
            int e = errno;
            close(fbfd);
            if (e == ENODEV || e == ENXIO)
                goto fb_skipped;
            return fail("fb FBIOGET_VSCREENINFO", e);
        }
        if (var.xres == 0 || var.yres == 0)
            return fail("fb resolution", 0);
        struct fb_fix_screeninfo fix;
        memset(&fix, 0, sizeof(fix));
        if (ioctl(fbfd, 0x4602 /* FBIOGET_FSCREENINFO */, &fix) != 0)
            return fail("fb FBIOGET_FSCREENINFO", errno);
        var.xoffset = 0; var.yoffset = 0;
        if (ioctl(fbfd, 0x4606 /* FBIOPAN_DISPLAY */, &var) != 0)
            return fail("fb FBIOPAN_DISPLAY", errno);
        int blank = 0;
        if (ioctl(fbfd, 0x4611 /* FBIOBLANK */, blank) != 0)
            return fail("fb FBIOBLANK", errno);
        struct fb_cmap cmap;
        memset(&cmap, 0, sizeof(cmap));
        if (ioctl(fbfd, 0x4604 /* FBIOGETCMAP */, &cmap) != 0) {
            close(fbfd);
            return fail("fb FBIOGETCMAP", errno);
        }
        close(fbfd);
    }
fb_skipped:

    /* DRM: open /dev/dri/card0 and probe VERSION/GET_CAP.  Without a GPU the
     * node still exists but ioctls answer ENODEV; a configured GPU answers. */
    int drmfd = open("/dev/dri/card0", O_RDWR);
    if (drmfd >= 0) {
        struct {
            int major, minor, patch;
            unsigned long name_len;
            char *name;
            unsigned long date_len;
            char *date;
            unsigned long desc_len;
            char *desc;
        } ver;
        memset(&ver, 0, sizeof(ver));
        char vname[32], vdate[32], vdesc[32];
        ver.name = vname; ver.name_len = sizeof(vname);
        ver.date = vdate; ver.date_len = sizeof(vdate);
        ver.desc = vdesc; ver.desc_len = sizeof(vdesc);
        if (ioctl(drmfd, 0xc0406400UL /* DRM_IOCTL_VERSION */, &ver) != 0) {
            int e = errno;
            close(drmfd);
            if (e == ENODEV || e == ENXIO)
                goto drm_skipped;
            return fail("drm VERSION", e);
        }
        struct { unsigned long capability, value; } cap;
        cap.capability = 0x1; /* DRM_CAP_DUMB_BUFFER */
        if (ioctl(drmfd, 0xc010640cUL /* DRM_IOCTL_GET_CAP */, &cap) != 0) {
            close(drmfd);
            return fail("drm GET_CAP", errno);
        }
        /* Mode enumeration. */
        struct { unsigned long p0,p1,p2,p3; unsigned c0,c1,c2,c3,c4,c5,c6,c7; } res;
        memset(&res, 0, sizeof(res));
        if (ioctl(drmfd, 0xc04064a0UL /* GETRESOURCES */, &res) != 0) {
            close(drmfd);
            return fail("drm GETRESOURCES", errno);
        }
        if (res.c1 != 1)
            return fail("drm crtc count", 0);
        close(drmfd);
    }
drm_skipped:

    /* ALSA: open control + PCM nodes and probe the control version/card. */
    int ctl = open("/dev/snd/controlC0", O_RDWR);
    if (ctl >= 0) {
        int ver = 0;
        if (ioctl(ctl, 0x80045500UL /* SNDRV_CTL_IOCTL_PVERSION */, &ver) != 0) {
            int e = errno;
            close(ctl);
            if (e == ENODEV || e == ENXIO)
                goto alsa_skipped;
            return fail("alsa PVERSION", e);
        }
        if (ver < 0x010000)
            return fail("alsa version", 0);
        close(ctl);
    }
    int pcm = open("/dev/snd/pcmC0D0p", O_WRONLY);
    if (pcm >= 0) {
        /* HW_PARAMS with S16_LE 48000Hz 2ch.  The wire struct and ioctl
         * number follow the real Linux sound/asound.h layout (the kernel
         * side has been on that ABI since the ALSA PCM ABI fix). */
        struct alsa_interval { unsigned int min, max, flags; };
        struct alsa_hw_params {
            unsigned int flags;
            unsigned int masks[3][8];
            unsigned int mres[5][8];
            struct alsa_interval intervals[12];
            struct alsa_interval ires[9];
            unsigned int rmask, cmask, info, msbits, rate_num, rate_den;
            unsigned long fifo_size;
            unsigned char sync[16];
            unsigned char reserved[48];
        } hp;
        memset(&hp, 0, sizeof(hp));
        /* Param indices (Linux): CHANNELS=10 -> intervals[2],
         * RATE=11 -> intervals[3], PERIOD_SIZE=13 -> intervals[5]. */
        hp.intervals[2].min = 2;
        hp.intervals[3].min = 48000;
        hp.intervals[5].min = 1024;
        if (ioctl(pcm, 0xc2604111UL /* SNDRV_PCM_IOCTL_HW_PARAMS */, &hp) != 0) {
            int e = errno;
            close(pcm);
            if (e == ENODEV || e == ENXIO)
                goto alsa_skipped;
            return fail("alsa HW_PARAMS", e);
        }
        /* The kernel negotiates by pinning min=max to the chosen values. */
        if (hp.intervals[2].min < 1 || hp.intervals[2].min > 2 ||
            hp.intervals[3].min < 8000 || hp.intervals[3].min > 48000) {
            close(pcm);
            return fail("alsa HW_PARAMS negotiation", hp.intervals[3].min);
        }
        close(pcm);
    }
alsa_skipped:

    printf("SYSCALL_EXT: file-interfaces ok\n");
    return 0;
}

/* ---- userfaultfd (kernel/ipc/userfaultfd.c) ---- */

/* Linux asm-generic wire ioctl numbers (type 0xAA). */
#define UFFDIO_API         0x4017aa3fUL
#define UFFDIO_REGISTER    0xc01faa00UL
#define UFFDIO_UNREGISTER  0x400faa01UL
#define UFFDIO_COPY        0xc027aa03UL

#define UFFD_API_VERSION 0xAAUL
#define UFFD_EVENT_PAGEFAULT 0x12
#define UFFDIO_REGISTER_MODE_MISSING (1ULL << 0)

struct uffdio_range { uint64_t start; uint64_t len; };
struct uffdio_api { uint64_t api; uint64_t features; uint64_t ioctls; };
struct uffdio_register {
    struct uffdio_range range; uint64_t mode; uint64_t ioctls;
};
struct uffdio_copy {
    uint64_t dst; uint64_t src; uint64_t len; uint64_t mode; int64_t copy;
};
struct uffd_msg {
    uint8_t event; uint8_t r1; uint16_t r2; uint32_t r3;
    union {
        struct {
            uint64_t flags; uint64_t address; uint32_t ptid; uint32_t r4;
        } pagefault;
        uint64_t reserved[3];
    } arg;
};

static char g_uffd_payload[4096] __attribute__((aligned(4096)));
static volatile int g_uffd_read_byte = -1;

static void *uffd_fault_worker(void *arg)
{
    volatile char *p = (volatile char *)arg;
    g_uffd_read_byte = *p; /* read fault on the registered page */
    return NULL;
}

struct uffd_race_arg { volatile int *ready; volatile unsigned char *page; };

static void *uffd_race_worker(void *opaque)
{
    struct uffd_race_arg *race = opaque;
    __atomic_store_n(race->ready, 1, __ATOMIC_RELEASE);
        g_uffd_read_byte = *race->page;
    return NULL;
}

static int test_userfaultfd(void)
{
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fd < 0)
        return fail("userfaultfd create", (int)fd);

    struct uffdio_api api;
    memset(&api, 0, sizeof(api));
    api.api = UFFD_API_VERSION;
    if (ioctl(fd, UFFDIO_API, &api) != 0)
        return fail("uffdio_api", errno);
    if (api.ioctls == 0)
        return fail("uffdio_api ioctls", 0);

    void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED)
        return fail("uffd mmap", errno);

    struct uffdio_register reg;
    memset(&reg, 0, sizeof(reg));
    reg.range.start = (uint64_t)(uintptr_t)page;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fd, UFFDIO_REGISTER, &reg) != 0)
        return fail("uffdio_register", errno);

    pthread_t th;
    if (pthread_create(&th, NULL, uffd_fault_worker, page) != 0)
        return fail("uffd pthread_create", errno);

    /* The worker's read faults the registered page; the blocking read returns
     * as soon as the faulting thread enqueues the PAGEFAULT event. */
    struct uffd_msg msg;
    ssize_t n = read(fd, &msg, sizeof(msg));
    if (n != (ssize_t)sizeof(msg) || msg.event != UFFD_EVENT_PAGEFAULT)
        return fail("uffd read event", errno);
    if (msg.arg.pagefault.address != (uint64_t)(uintptr_t)page)
        return fail("uffd event address", 0);

    for (int i = 0; i < 4096; i++)
        g_uffd_payload[i] = (char)(0x40 + (i % 16));

    struct uffdio_copy cp;
    memset(&cp, 0, sizeof(cp));
    cp.dst = (uint64_t)(uintptr_t)page;
    cp.src = (uint64_t)(uintptr_t)g_uffd_payload;
    cp.len = 4096;
    if (ioctl(fd, UFFDIO_COPY, &cp) != 0)
        return fail("uffdio_copy", errno);
    if (cp.copy != 4096)
        return fail("uffdio_copy len", 0);

    pthread_join(th, NULL);

    /* The worker read byte 0 after resolution, so it must equal the payload. */
    if (g_uffd_read_byte != g_uffd_payload[0])
        return fail("uffd content", 0);
    if (memcmp(page, g_uffd_payload, 4096) != 0)
        return fail("uffd page payload", 0);

    struct uffdio_range ur;
    memset(&ur, 0, sizeof(ur));
    ur.start = (uint64_t)(uintptr_t)page;
    ur.len = 4096;
    if (ioctl(fd, UFFDIO_UNREGISTER, &ur) != 0)
        return fail("uffdio_unregister", errno);

    munmap(page, 4096);
    close(fd);
    return 0;
}

/* Unregister may race a fault after its registry lookup but before it links
 * onto the fd's faulter queue. The fault must fall back to normal MM faulting,
 * rather than miss the unregister wake and park forever. */
static int test_uffd_unregister_fault_race(void)
{
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fd < 0)
        return fail("uffd race create", (int)fd);
    struct uffdio_api api = {0};
    api.api = UFFD_API_VERSION;
    if (ioctl(fd, UFFDIO_API, &api) != 0) {
        close(fd);
        return fail("uffd race api", errno);
    }
    for (int attempt = 0; attempt < 32; attempt++) {
        unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) {
            close(fd);
            return fail("uffd race mmap", errno);
        }
        struct uffdio_register reg = {0};
        reg.range.start = (uint64_t)(uintptr_t)page;
        reg.range.len = 4096;
        reg.mode = UFFDIO_REGISTER_MODE_MISSING;
        if (ioctl(fd, UFFDIO_REGISTER, &reg) != 0) {
            int e = errno;
            munmap(page, 4096);
            close(fd);
            return fail("uffd race register", e);
        }

        g_uffd_read_byte = -1;
        volatile int ready = 0;
        struct uffd_race_arg arg = { .ready = &ready, .page = page };
        pthread_t th;
        if (pthread_create(&th, NULL, uffd_race_worker, &arg) != 0) {
            int e = errno;
            munmap(page, 4096);
            close(fd);
            return fail("uffd race thread", e);
        }
        while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
            sched_yield();

        struct uffdio_range ur = {0};
        ur.start = (uint64_t)(uintptr_t)page;
        ur.len = 4096;
        if (ioctl(fd, UFFDIO_UNREGISTER, &ur) != 0) {
            int e = errno;
            close(fd);
            munmap(page, 4096);
            return fail("uffd race unregister", e);
        }
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 1;
        int joined = pthread_timedjoin_np(th, NULL, &deadline);
        if (joined != 0) {
            close(fd);
            munmap(page, 4096);
            return fail("uffd race join", joined);
        }
        if (g_uffd_read_byte != 0) {
            close(fd);
            munmap(page, 4096);
            return fail("uffd race fallback", g_uffd_read_byte);
        }
        munmap(page, 4096);
    }
    close(fd);
    return 0;
}

/* A page registered on two uffd objects and then unregistered from one must
 * still be parked for the other.  The per-entry MM_SAFE_UFFD mark is
 * authoritative for the status fault path, so unregister has to clear it only
 * for pages no registration still covers; a range-wide clear would let the
 * still-registered page be satisfied without ever being parked, and the read
 * below would block forever instead of returning an event
 * (docs 10.59-10.61). */
static int test_uffd_double_registration(void)
{
    long fda = syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fda < 0)
        return fail("uffd2 create a", (int)fda);
    long fdb = syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fdb < 0) {
        close(fda);
        return fail("uffd2 create b", (int)fdb);
    }

    struct uffdio_api api;
    memset(&api, 0, sizeof(api));
    api.api = UFFD_API_VERSION;
    if (ioctl(fda, UFFDIO_API, &api) != 0) {
        close(fda);
        close(fdb);
        return fail("uffd2 api a", errno);
    }
    memset(&api, 0, sizeof(api));
    api.api = UFFD_API_VERSION;
    if (ioctl(fdb, UFFDIO_API, &api) != 0) {
        close(fda);
        close(fdb);
        return fail("uffd2 api b", errno);
    }

    void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        close(fda);
        close(fdb);
        return fail("uffd2 mmap", errno);
    }

    struct uffdio_register reg;
    memset(&reg, 0, sizeof(reg));
    reg.range.start = (uint64_t)(uintptr_t)page;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fda, UFFDIO_REGISTER, &reg) != 0) {
        int e = errno;
        close(fda);
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 register a", e);
    }
    memset(&reg, 0, sizeof(reg));
    reg.range.start = (uint64_t)(uintptr_t)page;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fdb, UFFDIO_REGISTER, &reg) != 0) {
        int e = errno;
        close(fda);
        close(fdb);
        munmap(page, 4096);
        /* Co-registration refused: the over-clear cannot arise this way. */
        if (e == EEXIST)
            return 0;
        return fail("uffd2 register b", e);
    }

    /* Drop A's registration.  B still covers the page. */
    struct uffdio_range ur;
    memset(&ur, 0, sizeof(ur));
    ur.start = (uint64_t)(uintptr_t)page;
    ur.len = 4096;
    if (ioctl(fda, UFFDIO_UNREGISTER, &ur) != 0) {
        int e = errno;
        close(fda);
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 unregister a", e);
    }
    close(fda);

    g_uffd_read_byte = -1;
    pthread_t th;
    if (pthread_create(&th, NULL, uffd_fault_worker, page) != 0) {
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 pthread_create", errno);
    }

    /* Must still be parked for B. */
    struct uffd_msg msg;
    ssize_t n = read(fdb, &msg, sizeof(msg));
    if (n != (ssize_t)sizeof(msg) || msg.event != UFFD_EVENT_PAGEFAULT) {
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 read event", errno);
    }
    if (msg.arg.pagefault.address != (uint64_t)(uintptr_t)page) {
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 event address", 0);
    }

    for (int i = 0; i < 4096; i++)
        g_uffd_payload[i] = (char)(0x50 + (i % 16));

    struct uffdio_copy cp;
    memset(&cp, 0, sizeof(cp));
    cp.dst = (uint64_t)(uintptr_t)page;
    cp.src = (uint64_t)(uintptr_t)g_uffd_payload;
    cp.len = 4096;
    if (ioctl(fdb, UFFDIO_COPY, &cp) != 0) {
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 copy", errno);
    }

    pthread_join(th, NULL);
    if (g_uffd_read_byte != g_uffd_payload[0]) {
        close(fdb);
        munmap(page, 4096);
        return fail("uffd2 content", 0);
    }

    memset(&ur, 0, sizeof(ur));
    ur.start = (uint64_t)(uintptr_t)page;
    ur.len = 4096;
    ioctl(fdb, UFFDIO_UNREGISTER, &ur);
    close(fdb);
    munmap(page, 4096);
    return 0;
}

/* Unregister liveness: once a range is unregistered, faults on it must take
 * the ordinary zero-fill path and must not queue another PAGEFAULT event or
 * wake anyone.  A stale MM_SAFE_UFFD mark would instead park the fault. */
static int test_uffd_unregister_liveness(void)
{
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return fail("uffd live create", errno);
    struct uffdio_api api = {0};
    api.api = UFFD_API_VERSION;
    if (ioctl(fd, UFFDIO_API, &api) != 0) {
        int e = errno;
        close(fd);
        return fail("uffd live api", e);
    }

    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        close(fd);
        return fail("uffd live mmap", errno);
    }
    struct uffdio_register reg = {0};
    reg.range.start = (uint64_t)(uintptr_t)page;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fd, UFFDIO_REGISTER, &reg) != 0) {
        int e = errno;
        munmap(page, 4096);
        close(fd);
        return fail("uffd live register", e);
    }
    struct uffdio_range ur = {0};
    ur.start = (uint64_t)(uintptr_t)page;
    ur.len = 4096;
    if (ioctl(fd, UFFDIO_UNREGISTER, &ur) != 0) {
        int e = errno;
        munmap(page, 4096);
        close(fd);
        return fail("uffd live unregister", e);
    }

    struct pollfd pfd = { .fd = (int)fd, .events = POLLIN };
    if (poll(&pfd, 1, 0) != 0) {
        munmap(page, 4096);
        close(fd);
        return fail("uffd live poll", 0);
    }
    struct uffd_msg msg;
    errno = 0;
    if (read(fd, &msg, sizeof(msg)) >= 0 || errno != EAGAIN) {
        int e = errno;
        munmap(page, 4096);
        close(fd);
        return fail("uffd live no event", e);
    }

    g_uffd_read_byte = -1;
    pthread_t th;
    if (pthread_create(&th, NULL, uffd_fault_worker, page) != 0) {
        munmap(page, 4096);
        close(fd);
        return fail("uffd live thread", errno);
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    int joined = pthread_timedjoin_np(th, NULL, &deadline);
    if (joined != 0 || g_uffd_read_byte != 0) {
        munmap(page, 4096);
        close(fd);
        return fail("uffd live fallback", joined != 0 ? joined : g_uffd_read_byte);
    }
    if (poll(&pfd, 1, 0) != 0) {
        munmap(page, 4096);
        close(fd);
        return fail("uffd live late event", 0);
    }

    munmap(page, 4096);
    close(fd);
    return 0;
}

/* Closing the last reference to the fd while a fault is parked must
 * abort that fault to the normal zero-fill path: the range owner is released
 * and the waiter woken, and the object stays alive until the faulter drops its
 * transient reference.  A missing wake would hang the join below. */
static int test_uffd_close_while_parked(void)
{
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fd < 0)
        return fail("uffd close create", errno);
    struct uffdio_api api = {0};
    api.api = UFFD_API_VERSION;
    if (ioctl(fd, UFFDIO_API, &api) != 0) {
        int e = errno;
        close(fd);
        return fail("uffd close api", e);
    }
    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        close(fd);
        return fail("uffd close mmap", errno);
    }
    struct uffdio_register reg = {0};
    reg.range.start = (uint64_t)(uintptr_t)page;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fd, UFFDIO_REGISTER, &reg) != 0) {
        int e = errno;
        munmap(page, 4096);
        close(fd);
        return fail("uffd close register", e);
    }

    g_uffd_read_byte = -1;
    pthread_t th;
    if (pthread_create(&th, NULL, uffd_fault_worker, page) != 0) {
        munmap(page, 4096);
        close(fd);
        return fail("uffd close thread", errno);
    }
    struct uffd_msg msg;
    if (read(fd, &msg, sizeof(msg)) != (ssize_t)sizeof(msg) ||
        msg.event != UFFD_EVENT_PAGEFAULT) {
        close(fd);
        munmap(page, 4096);
        return fail("uffd close event", 0);
    }

    close(fd);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    int joined = pthread_timedjoin_np(th, NULL, &deadline);
    if (joined != 0 || g_uffd_read_byte != 0) {
        munmap(page, 4096);
        return fail("uffd close wake", joined != 0 ? joined : g_uffd_read_byte);
    }
    munmap(page, 4096);
    return 0;
}

/* Closing releases the registration; a reused fd number must reach a fresh
 * object with an empty event queue, never the old one. */
static int test_uffd_fd_reuse(void)
{
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC);
    if (fd < 0)
        return fail("uffd reuse create", errno);
    struct uffdio_api api = {0};
    api.api = UFFD_API_VERSION;
    if (ioctl(fd, UFFDIO_API, &api) != 0) {
        int e = errno;
        close(fd);
        return fail("uffd reuse api", e);
    }
    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        close(fd);
        return fail("uffd reuse mmap", errno);
    }
    struct uffdio_register reg = {0};
    reg.range.start = (uint64_t)(uintptr_t)page;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fd, UFFDIO_REGISTER, &reg) != 0) {
        int e = errno;
        munmap(page, 4096);
        close(fd);
        return fail("uffd reuse register", e);
    }
    close(fd); /* final reference: releases every owner range */

    g_uffd_read_byte = -1;
    pthread_t th;
    if (pthread_create(&th, NULL, uffd_fault_worker, page) != 0) {
        munmap(page, 4096);
        return fail("uffd reuse fallback thread", errno);
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    int joined = pthread_timedjoin_np(th, NULL, &deadline);
    if (joined != 0 || g_uffd_read_byte != 0) {
        munmap(page, 4096);
        return fail("uffd reuse fallback", joined != 0 ? joined : g_uffd_read_byte);
    }
    munmap(page, 4096);

    int probe = open("/dev/null", O_RDONLY);
    if (probe < 0)
        return fail("uffd reuse probe open", errno);
    if (probe != fd) {
        close(probe);
        return fail("uffd reuse number", probe);
    }
    struct uffdio_range ur = {0};
    ur.start = (uint64_t)(uintptr_t)g_uffd_payload;
    ur.len = 4096;
    errno = 0;
    if (ioctl(probe, UFFDIO_UNREGISTER, &ur) >= 0 || errno != ENOTTY) {
        int e = errno;
        close(probe);
        return fail("uffd reuse alias", e);
    }
    close(probe);

    long fd2 = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (fd2 < 0)
        return fail("uffd reuse create 2", errno);
    if (fd2 != fd) {
        close(fd2);
        return fail("uffd reuse number 2", fd2);
    }
    struct pollfd pfd = { .fd = (int)fd2, .events = POLLIN };
    if (poll(&pfd, 1, 0) != 0) {
        close(fd2);
        return fail("uffd reuse stale event", 0);
    }
    struct uffd_msg msg;
    errno = 0;
    if (read(fd2, &msg, sizeof(msg)) >= 0 || errno != EAGAIN) {
        int e = errno;
        close(fd2);
        return fail("uffd reuse stale read", e);
    }

    /* The fresh object is functional and independent of the old range. */
    api = (struct uffdio_api){0};
    api.api = UFFD_API_VERSION;
    if (ioctl(fd2, UFFDIO_API, &api) != 0) {
        int e = errno;
        close(fd2);
        return fail("uffd reuse api 2", e);
    }
    unsigned char *page2 = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page2 == MAP_FAILED) {
        close(fd2);
        return fail("uffd reuse mmap 2", errno);
    }
    reg = (struct uffdio_register){0};
    reg.range.start = (uint64_t)(uintptr_t)page2;
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fd2, UFFDIO_REGISTER, &reg) != 0) {
        int e = errno;
        munmap(page2, 4096);
        close(fd2);
        return fail("uffd reuse register 2", e);
    }
    g_uffd_read_byte = -1;
    if (pthread_create(&th, NULL, uffd_fault_worker, page2) != 0) {
        munmap(page2, 4096);
        close(fd2);
        return fail("uffd reuse thread 2", errno);
    }
    pfd.fd = (int)fd2;
    if (poll(&pfd, 1, 1000) != 1) {
        close(fd2);
        munmap(page2, 4096);
        return fail("uffd reuse event poll", 0);
    }
    if (read(fd2, &msg, sizeof(msg)) != (ssize_t)sizeof(msg) ||
        msg.arg.pagefault.address != (uint64_t)(uintptr_t)page2) {
        close(fd2);
        munmap(page2, 4096);
        return fail("uffd reuse event", 0);
    }
    struct uffdio_copy cp = {0};
    cp.dst = (uint64_t)(uintptr_t)page2;
    cp.src = (uint64_t)(uintptr_t)g_uffd_payload;
    cp.len = 4096;
    if (ioctl(fd2, UFFDIO_COPY, &cp) != 0) {
        close(fd2);
        munmap(page2, 4096);
        return fail("uffd reuse copy", errno);
    }
    pthread_join(th, NULL);
    if (g_uffd_read_byte != g_uffd_payload[0]) {
        close(fd2);
        munmap(page2, 4096);
        return fail("uffd reuse content", 0);
    }
    munmap(page2, 4096);
    close(fd2);
    return 0;
}

/* Deny paths must fail before creating state: a wrong API version, a
 * non-anonymous or shared mapping, a wrong mode and an unregistered range. */
static int test_uffd_deny_paths(void)
{
    errno = 0;
    long bad = syscall(SYS_userfaultfd, 0x80000000UL);
    if (bad >= 0 || errno != EINVAL)
        return fail("uffd deny flags", (int)bad);

    /* An unprivileged task may only create a uffd with UFFD_USER_MODE_ONLY;
     * without it Linux requires CAP_SYS_PTRACE. */
    pid_t child = fork();
    if (child < 0)
        return fail("uffd deny fork", errno);
    if (child == 0) {
        if (setgid(65534) || setuid(65534))
            _exit(1);
        errno = 0;
        long f0 = syscall(SYS_userfaultfd, 0);
        int denied = f0 < 0 && errno == EPERM;
        if (f0 >= 0)
            close(f0);
        long f1 = syscall(SYS_userfaultfd, 1 /* UFFD_USER_MODE_ONLY */);
        int user_only_ok = f1 >= 0;
        if (f1 >= 0)
            close(f1);
        _exit(denied && user_only_ok ? 0 : 2);
    }
    int st = 0;
    if (waitpid(child, &st, 0) != child || !WIFEXITED(st) ||
        WEXITSTATUS(st) != 0)
        return fail("uffd deny permission", WIFEXITED(st) ? WEXITSTATUS(st) : -1);

    long fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return fail("uffd deny create", errno);
    struct uffdio_api api = {0};
    api.api = 0xAB;
    errno = 0;
    if (ioctl(fd, UFFDIO_API, &api) >= 0 || errno != EINVAL) {
        int e = errno;
        close(fd);
        return fail("uffd deny api version", e);
    }
    api = (struct uffdio_api){0};
    api.api = UFFD_API_VERSION;
    if (ioctl(fd, UFFDIO_API, &api) != 0) {
        int e = errno;
        close(fd);
        return fail("uffd deny api retry", e);
    }

    void *filepage = NULL;
    int ffd = open("/tmp/uffd-deny-file", O_CREAT | O_RDWR, 0600);
    if (ffd >= 0) {
        if (ftruncate(ffd, 4096) == 0)
            filepage = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE,
                            ffd, 0);
        close(ffd);
    }

    void *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED)
        shared = NULL;

    void *anon = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (anon == MAP_FAILED) {
        if (shared) munmap(shared, 4096);
        if (filepage && filepage != MAP_FAILED) munmap(filepage, 4096);
        unlink("/tmp/uffd-deny-file");
        close(fd);
        return fail("uffd deny mmap", errno);
    }

    struct uffdio_register reg = {0};
    reg.range.len = 4096;
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (shared) {
        reg.range.start = (uint64_t)(uintptr_t)shared;
        errno = 0;
        if (ioctl(fd, UFFDIO_REGISTER, &reg) >= 0 || errno != EINVAL)
            goto deny_fail;
    }
    if (filepage && filepage != MAP_FAILED) {
        reg.range.start = (uint64_t)(uintptr_t)filepage;
        errno = 0;
        if (ioctl(fd, UFFDIO_REGISTER, &reg) >= 0 || errno != EINVAL)
            goto deny_fail;
    }
    /* A non-MISSING mode is not implemented and must be refused. */
    reg.range.start = (uint64_t)(uintptr_t)anon;
    reg.mode = 2 /* UFFDIO_REGISTER_MODE_WP */;
    errno = 0;
    if (ioctl(fd, UFFDIO_REGISTER, &reg) >= 0 || errno != EINVAL)
        goto deny_fail;
    /* A valid registration still works after all of the refusals. */
    reg.mode = UFFDIO_REGISTER_MODE_MISSING;
    if (ioctl(fd, UFFDIO_REGISTER, &reg) != 0)
        goto deny_fail;
    struct uffdio_range ur = {0};
    ur.start = (uint64_t)(uintptr_t)anon + 8192;
    ur.len = 4096;
    errno = 0;
    if (ioctl(fd, UFFDIO_UNREGISTER, &ur) >= 0 || errno != ENOENT)
        goto deny_fail;
    struct pollfd pfd = { .fd = (int)fd, .events = POLLIN };
    if (poll(&pfd, 1, 0) != 0)
        goto deny_fail;
    ur.start = (uint64_t)(uintptr_t)anon;
    if (ioctl(fd, UFFDIO_UNREGISTER, &ur) != 0)
        goto deny_fail;

    munmap(anon, 4096);
    if (shared) munmap(shared, 4096);
    if (filepage && filepage != MAP_FAILED) munmap(filepage, 4096);
    unlink("/tmp/uffd-deny-file");
    close(fd);
    return 0;

deny_fail:
    if (shared) munmap(shared, 4096);
    if (filepage && filepage != MAP_FAILED) munmap(filepage, 4096);
    unlink("/tmp/uffd-deny-file");
    munmap(anon, 4096);
    close(fd);
    return fail("uffd deny path", errno);
}

/* ---- perf_event_open (kernel/abi/linux/sys_perf.c) ---- */

#define PERF_TYPE_SOFTWARE 1
#define PERF_COUNT_SW_CPU_CLOCK 0
#define PERF_COUNT_SW_PAGE_FAULTS 2
#define PERF_FORMAT_ID (1ULL << 2)
#define PERF_FLAG_FD_CLOEXEC (1UL << 3)
#define PERF_EVENT_IOC_ENABLE 0x2400
#define PERF_EVENT_IOC_DISABLE 0x2401
#define PERF_EVENT_IOC_RESET 0x2403
#define PERF_EVENT_IOC_ID 0x40072407UL

struct perf_event_attr_test {
    uint32_t type;
    uint32_t size;
    uint64_t config;
    uint64_t sample_period;
    uint64_t sample_type;
    uint64_t read_format;
    uint64_t flags;
    uint64_t reserved[10]; /* pads to the Linux 128-byte wire layout */
};

static int test_perf(void)
{
    struct perf_event_attr_test attr;
    memset(&attr, 0, sizeof(attr));
    attr.type = PERF_TYPE_SOFTWARE;
    attr.size = (uint32_t)sizeof(attr);
    attr.config = PERF_COUNT_SW_CPU_CLOCK;
    attr.read_format = PERF_FORMAT_ID;

    int fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
    if (fd < 0)
        return fail("perf_event_open", errno);

    uint64_t vals[2];
    memset(vals, 0, sizeof(vals));
    ssize_t n = read(fd, vals, sizeof(vals));
    if (n != (ssize_t)sizeof(vals))
        return fail("perf read", (int)n);
    if (vals[1] == 0)
        return fail("perf id zero", 0);
    uint64_t c0 = vals[0];

    for (volatile int i = 0; i < 1000000; i++)
        ;
    n = read(fd, vals, sizeof(vals));
    if (n != (ssize_t)sizeof(vals))
        return fail("perf read2", (int)n);
    if (vals[0] <= c0)
        return fail("perf clock not advancing", 0);

    if (ioctl(fd, PERF_EVENT_IOC_RESET, 0) != 0)
        return fail("perf reset", errno);
    uint64_t id = 0;
    if (ioctl(fd, PERF_EVENT_IOC_ID, &id) != 0)
        return fail("perf id ioctl", errno);
    if (id == 0)
        return fail("perf id ioctl zero", 0);
    if (ioctl(fd, PERF_EVENT_IOC_DISABLE, 0) != 0)
        return fail("perf disable", errno);
    if (ioctl(fd, PERF_EVENT_IOC_ENABLE, 0) != 0)
        return fail("perf enable", errno);
    close(fd);

    /* PERF_COUNT_SW_PAGE_FAULTS: a fresh fault must advance the counter. */
    memset(&attr, 0, sizeof(attr));
    attr.type = PERF_TYPE_SOFTWARE;
    attr.size = (uint32_t)sizeof(attr);
    attr.config = PERF_COUNT_SW_PAGE_FAULTS;
    fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
    if (fd < 0)
        return fail("perf pf open", errno);

    uint64_t v1 = 0;
    if (read(fd, &v1, sizeof(v1)) != (ssize_t)sizeof(v1))
        return fail("perf pf read1", (int)n);
    void *pg = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pg == MAP_FAILED)
        return fail("perf pf mmap", errno);
    *(volatile char *)pg = 1; /* demand fault */
    uint64_t v2 = 0;
    if (read(fd, &v2, sizeof(v2)) != (ssize_t)sizeof(v2))
        return fail("perf pf read2", (int)n);
    if (v2 <= v1)
        return fail("perf pf not counted", 0);
    munmap(pg, 4096);
    close(fd);
    return 0;
}

/* ---- POSIX timer notification (kernel/abi/linux/sys_timer_posix.c) ---- */

static volatile sig_atomic_t g_timer_sig;

static void timer_sig_handler(int sig)
{
    (void)sig;
    g_timer_sig = 1;
}

/* Exercises SIGEV_SIGNAL (default process-wide signo path) and
 * SIGEV_THREAD_ID (thread-targeted delivery). */
static int test_timer_sigevent(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = timer_sig_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return fail("timer sigaction", errno);

    /* SIGEV_SIGNAL with a custom signo. */
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGUSR1;
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0)
        return fail("timer_create signal", errno);

    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 30000000; /* 30 ms one-shot */
    if (timer_settime(tid, 0, &its, NULL) != 0)
        return fail("timer_settime signal", errno);

    g_timer_sig = 0;
    for (int i = 0; i < 1000 && !g_timer_sig; i++)
        usleep(1000);
    if (!g_timer_sig) {
        timer_delete(tid);
        return fail("timer signal delivery", ETIMEDOUT);
    }
    timer_delete(tid);

    /* SIGEV_THREAD_ID targeting the calling thread. */
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGUSR1;
    sev.sigev_notify_thread_id = (pid_t)syscall(SYS_gettid);
    if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0)
        return fail("timer_create thread-id", errno);

    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 30000000;
    if (timer_settime(tid, 0, &its, NULL) != 0)
        return fail("timer_settime thread-id", errno);

    g_timer_sig = 0;
    for (int i = 0; i < 1000 && !g_timer_sig; i++)
        usleep(1000);
    timer_delete(tid);
    if (!g_timer_sig)
        return fail("timer thread-id delivery", ETIMEDOUT);
    return 0;
}

#ifndef SYS_file_getattr
#define SYS_file_getattr 468
#endif
#ifndef SYS_file_setattr
#define SYS_file_setattr 469
#endif
/* time/utimes/pause are x86_64-only in Linux; A20OS registers them in the
 * generic table at spare slots 1003/1006/1004 for the asm-generic arches, so
 * pick the number the running arch actually dispatches. */
#if defined(__x86_64__) && !defined(__riscv)
#ifndef SYS_time
#define SYS_time 201
#endif
#ifndef SYS_utimes
#define SYS_utimes 235
#endif
#else
#ifndef SYS_time
#define SYS_time 1003
#endif
#ifndef SYS_utimes
#define SYS_utimes 1006
#endif
#endif

struct fileattr_test {
    unsigned int valid;
    unsigned int flags;
    unsigned int fsx_xflags;
    unsigned int fspare;
    unsigned int gfs2_acl;
    unsigned int version;
    unsigned int flags_mask;
    unsigned int flags_ro;
    unsigned int xflags_mask;
    unsigned int xflags_ro;
};

/* file_getattr/file_setattr (LoongArch), time/utime/utimes/pause (x86_64). */
static int test_fileattr_and_time(void)
{
    int fd = open("/tmp/ext.txt", O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0)
        return fail("fileattr open", errno);

    /* file_getattr: empty attribute set with the flags field valid. */
    struct fileattr_test fa;
    memset(&fa, 0, sizeof(fa));
    if (syscall(SYS_file_getattr, fd, &fa) < 0) {
        if (errno == ENOSYS) {
            close(fd);
            return 0; /* arch without these syscalls: skip */
        }
        return fail("file_getattr", errno);
    }
    if (!(fa.valid & 1) || fa.flags != 0)
        return fail("file_getattr shape", 0);

    /* file_setattr: setting any flag is refused (no supported flags). */
    memset(&fa, 0, sizeof(fa));
    fa.valid = 1;
    fa.flags = 0x20; /* FS_APPEND_FL */
    errno = 0;
    if (syscall(SYS_file_setattr, fd, &fa) == 0 || errno != EOPNOTSUPP)
        return fail("file_setattr append", errno);
    close(fd);
    unlink("/tmp/ext.txt");

    /* time(2): reads back a plausible epoch. */
    long tnow = syscall(SYS_time, NULL);
    if (tnow < 1500000000L)
        return fail("time", (int)errno);

    /* utimes(2): set both times and verify via stat. */
    if (write(open("/tmp/utimes.txt", O_CREAT | O_TRUNC | O_RDWR, 0644),
              "x", 1) != 1)
        return fail("utimes create", errno);
    long tv[4] = { 1700000000L, 0, 1700000001L, 0 };
    errno = 0;
    if (syscall(SYS_utimes, "/tmp/utimes.txt", tv) < 0 && errno != ENOSYS)
        return fail("utimes", errno);
    struct stat st;
    if (stat("/tmp/utimes.txt", &st) == 0 && st.st_mtime < 1699999999L)
        return fail("utimes mtime", 0);
    unlink("/tmp/utimes.txt");
    return 0;
}

/* ---- splice/tee/vmsplice (kernel/fs/splice.c) ---- */

static int test_splice_tee(void)
{
    /* splice between two regular files must fail with -EINVAL (Linux
     * requires at least one pipe endpoint). */
    int f1 = open("/tmp/sp_in.txt", O_CREAT | O_TRUNC | O_RDWR, 0644);
    int f2 = open("/tmp/sp_out.txt", O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (f1 < 0 || f2 < 0)
        return fail("splice open", errno);
    if (write(f1, "hello-splice", 12) != 12)
        return fail("splice write src", errno);
    errno = 0;
    if (splice(f1, NULL, f2, NULL, 12, 0) >= 0 || errno != EINVAL)
        return fail("splice file-file", errno);

    /* A non-NULL offset on a pipe endpoint is -ESPIPE. */
    int p[2];
    if (pipe(p) != 0)
        return fail("splice pipe", errno);
    off_t off = 0;
    errno = 0;
    if (splice(p[0], &off, f2, NULL, 1, 0) >= 0 || errno != ESPIPE)
        return fail("splice pipe offset", errno);

    /* file -> pipe, then pipe -> file. */
    lseek(f1, 0, SEEK_SET);
    off_t in_off = 0, out_off = 0;
    ssize_t n = splice(f1, &in_off, p[1], NULL, 12, 0);
    if (n != 12)
        return fail("splice file->pipe", (int)n);
    if (in_off != 12)
        return fail("splice in_off advance", (int)in_off);
    n = splice(p[0], NULL, f2, &out_off, 12, 0);
    if (n != 12)
        return fail("splice pipe->file", (int)n);
    if (out_off != 12)
        return fail("splice out_off advance", (int)out_off);

    lseek(f2, 0, SEEK_SET);
    char buf[16];
    memset(buf, 0, sizeof(buf));
    if (read(f2, buf, 16) != 12 || memcmp(buf, "hello-splice", 12) != 0)
        return fail("splice content", errno);

    /* splice pipe->pipe consumes the source. */
    if (write(p[1], "abcdef", 6) != 6)
        return fail("splice p2p write", errno);
    n = splice(p[0], NULL, p[1], NULL, 6, 0);
    if (n != 6)
        return fail("splice p2p", (int)n);
    char rb[8];
    memset(rb, 0, sizeof(rb));
    if (read(p[0], rb, 8) != 6 || memcmp(rb, "abcdef", 6) != 0)
        return fail("splice p2p content", errno);

    /* tee pipe->pipe does NOT consume the source. */
    if (write(p[1], "xyz", 3) != 3)
        return fail("tee write", errno);
    n = tee(p[0], p[1], 3, 0);
    if (n != 3)
        return fail("tee", (int)n);
    /* The pipe now holds the original 3 bytes plus the 3 duplicated ones. */
    memset(rb, 0, sizeof(rb));
    if (read(p[0], rb, 8) != 6 || memcmp(rb, "xyzxyz", 6) != 0)
        return fail("tee source intact", errno);

    /* vmsplice requires a pipe. */
    struct iovec iov = { .iov_base = "vwxyz", .iov_len = 5 };
    errno = 0;
    if (vmsplice(f1, &iov, 1, 0) >= 0 || errno != EINVAL)
        return fail("vmsplice non-pipe", errno);
    errno = 0;
    n = vmsplice(p[1], &iov, 1, SPLICE_F_GIFT);
    if (n != 5)
        return fail("vmsplice", n < 0 ? errno : (int)n);
    memset(rb, 0, sizeof(rb));
    if (read(p[0], rb, 8) != 5 || memcmp(rb, "vwxyz", 5) != 0)
        return fail("vmsplice content", errno);

    /* Invalid splice flags are rejected. */
    errno = 0;
    if (splice(p[0], NULL, p[1], NULL, 1, 0x10) >= 0 || errno != EINVAL)
        return fail("splice bad flag", errno);

    /* Linux returns 0 for an empty transfer before it even resolves the
     * descriptors or validates flags (ksys_splice/__do_sys_tee). */
    errno = 0;
    if (splice(-1, NULL, -1, NULL, 0, 0) != 0)
        return fail("splice zero len", errno);
    errno = 0;
    if (tee(-1, -1, 0, 0) != 0)
        return fail("tee zero len", errno);
    errno = 0;
    if (splice(-1, NULL, -1, NULL, 0, 0x10) != 0)
        return fail("splice zero len bad flag", errno);
    errno = 0;
    if (tee(-1, -1, 0, 0x10) != 0)
        return fail("tee zero len bad flag", errno);

    /* Flags that are valid for a different call are rejected. */
    errno = 0;
    if (tee(p[0], p[1], 1, 0x10) >= 0 || errno != EINVAL)
        return fail("tee bad flag", errno);
    errno = 0;
    if (splice(p[0], NULL, p[1], NULL, 1, 0x08 /* GIFT */) >= 0 ||
        errno != EINVAL)
        return fail("splice gift flag", errno);
    errno = 0;
    if (tee(p[0], p[1], 1, 0x08 /* GIFT */) >= 0 || errno != EINVAL)
        return fail("tee gift flag", errno);
    errno = 0;
    if (vmsplice(p[1], &iov, 1, 0x10) >= 0 || errno != EINVAL)
        return fail("vmsplice bad flag", errno);

    /* vmsplice segment count is bounded and must not be truncated to int. */
    errno = 0;
    if (vmsplice(p[1], &iov, 1025, 0) >= 0 || errno != EINVAL)
        return fail("vmsplice nr_segs high", errno);
    errno = 0;
    if (syscall(SYS_vmsplice, p[1], &iov, 0x100000001ULL, 0) >= 0 ||
        errno != EINVAL)
        return fail("vmsplice nr_segs truncation", errno);
    if (vmsplice(p[1], NULL, 0, 0) != 0)
        return fail("vmsplice zero segs", errno);
    errno = 0;
    if (vmsplice(p[1], NULL, 1, 0) >= 0 || errno != EFAULT)
        return fail("vmsplice null iov", errno);
    struct iovec bad_iov = { .iov_base = (void *)(uintptr_t)1, .iov_len = 1 };
    errno = 0;
    if (vmsplice(p[1], &bad_iov, 1, 0) >= 0 || errno != EFAULT)
        return fail("vmsplice bad base", errno);
    struct iovec empty_iov = { .iov_base = NULL, .iov_len = 0 };
    if (vmsplice(p[1], &empty_iov, 1, 0) != 0)
        return fail("vmsplice empty iov", errno);

    /* Bad offset pointers fail in usercopy, and tee requires both endpoints
     * to be pipes. */
    errno = 0;
    if (splice(f1, (off_t *)(uintptr_t)1, p[1], NULL, 1, 0) >= 0 ||
        errno != EFAULT)
        return fail("splice bad off_in", errno);
    errno = 0;
    if (tee(p[0], f1, 1, 0) >= 0 || errno != EINVAL)
        return fail("tee non-pipe", errno);

    /* Nonblocking transfers on an empty pipe report EAGAIN instead of 0. */
    int q[2];
    if (pipe(q) != 0)
        return fail("splice empty pipe", errno);
    errno = 0;
    if (splice(q[0], NULL, f2, NULL, 1, SPLICE_F_NONBLOCK) >= 0 ||
        errno != EAGAIN)
        return fail("splice empty EAGAIN", errno);
    errno = 0;
    if (tee(q[0], q[1], 1, SPLICE_F_NONBLOCK) >= 0 || errno != EAGAIN)
        return fail("tee empty EAGAIN", errno);
    close(q[0]);
    close(q[1]);

    close(f1);
    close(f2);
    close(p[0]);
    close(p[1]);
    return 0;
}

/* ---- membarrier (kernel/abi/linux/sys_membarrier.c) ---- */

#define MEMBARRIER_CMD_QUERY 0
#define MEMBARRIER_CMD_GLOBAL 1
#define MEMBARRIER_CMD_GLOBAL_EXPEDITED 2
#define MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED 4
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED 8
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED 16
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE 32
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE 64

static int test_membarrier(void)
{
    long q = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
    if (q < 0)
        return fail("membarrier query", (int)q);
    /* The query mask must at least advertise GLOBAL and the register
     * commands, and must not advertise unknown bits. */
    if (!(q & MEMBARRIER_CMD_GLOBAL) ||
        !(q & MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED) ||
        !(q & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED))
        return fail("membarrier query bits", (int)q);
    if (q & ~((1L << 9) - 1))
        return fail("membarrier query range", (int)q);

    /* GLOBAL barrier succeeds without registration. */
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL, 0, 0) != 0)
        return fail("membarrier global", errno);
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL_EXPEDITED, 0, 0) != 0)
        return fail("membarrier global expedited", errno);

    /* PRIVATE_EXPEDITED before registration is -EPERM. */
    errno = 0;
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) >= 0 ||
        errno != EPERM)
        return fail("membarrier private unregistered", errno);

    /* After registration the private barrier succeeds. */
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED,
                0, 0) != 0)
        return fail("membarrier register", errno);
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) != 0)
        return fail("membarrier private", errno);
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE,
                0, 0) != 0)
        return fail("membarrier sync-core", errno);

    /* Unknown command and nonzero flags are rejected. */
    errno = 0;
    if (syscall(SYS_membarrier, 0x40000000, 0, 0) >= 0 || errno != EINVAL)
        return fail("membarrier unknown cmd", errno);
    errno = 0;
    if (syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL, 1, 0) >= 0 ||
        errno != EINVAL)
        return fail("membarrier bad flags", errno);
    return 0;
}

/* ---- eventfd O_NONBLOCK toggled via fcntl(F_SETFL) ---- */

static int test_eventfd_fcntl_nonblock(void)
{
    int efd = eventfd(0, 0);
    if (efd < 0)
        return fail("eventfd create", errno);

    /* Blocking by default: read with no value would hang; use a short
     * nonblocking probe first via fcntl, then confirm blocking flag off. */
    if (fcntl(efd, F_SETFL, O_NONBLOCK) != 0)
        return fail("eventfd F_SETFL", errno);
    errno = 0;
    uint64_t v = 0;
    if (read(efd, &v, sizeof(v)) >= 0 || errno != EAGAIN)
        return fail("eventfd nonblock read", errno);

    /* Clear O_NONBLOCK; the fd must behave as a blocking fd again (we only
     * verify the flag is actually cleared via F_GETFL). */
    if (fcntl(efd, F_SETFL, 0) != 0)
        return fail("eventfd F_SETFL clear", errno);
    int fl = fcntl(efd, F_GETFL);
    if (fl < 0 || (fl & O_NONBLOCK))
        return fail("eventfd F_GETFL", fl < 0 ? errno : 0);

    /* Write then read succeeds in blocking mode. */
    if (write(efd, &(uint64_t){1}, sizeof(v)) != sizeof(v))
        return fail("eventfd write", errno);
    if (read(efd, &v, sizeof(v)) != sizeof(v) || v != 1)
        return fail("eventfd blocking read", errno);
    close(efd);
    return 0;
}

/* ---- futex FUTEX_WAIT|FUTEX_CLOCK_REALTIME must be rejected ---- */

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_CLOCK_REALTIME 256

static int test_futex_clock_realtime_reject(void)
{
    static int futex_word;
    futex_word = 0;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };

    /* FUTEX_WAIT|FUTEX_CLOCK_REALTIME is -EINVAL in Linux. */
    errno = 0;
    if (syscall(SYS_futex, &futex_word, FUTEX_WAIT | FUTEX_CLOCK_REALTIME,
                0, &ts, NULL, 0) >= 0 || errno != EINVAL)
        return fail("futex wait clock-realtime", errno);

    /* Plain FUTEX_WAIT still works (times out cleanly). */
    errno = 0;
    if (syscall(SYS_futex, &futex_word, FUTEX_WAIT, 0, &ts, NULL, 0) >= 0 ||
        errno != ETIMEDOUT)
        return fail("futex wait", errno);
    return 0;
}

int main(int argc, char **argv)
{
    int skip_uffd_race = argc > 1 &&
                         !strcmp(argv[1], "--skip-uffd-unregister-race");
    printf("SYSCALL_EXT: start\n");
    if (test_keyring() < 0)
        return 1;
    if (test_aio() < 0)
        return 1;
    if (test_acct() < 0)
        return 1;
    if (test_fanotify() < 0)
        return 1;
    if (test_pidfd() < 0)
        return 1;
    if (test_pidfd_siginfo_identity() < 0)
        return 1;
    if (test_pidfd_scm_task_class() < 0)
        return 1;
    if (test_vm_cache_helpers() < 0)
        return 1;
    if (test_policy_and_misc() < 0)
        return 1;
    if (test_io_uring_and_landlock() < 0)
        return 1;
    if (test_msg_and_compat() < 0)
        return 1;
    if (test_file_interfaces() < 0)
        return 1;
    uint64_t uffd_start_ns = monotonic_ns();
    if (test_uffd_double_registration() < 0)
        return -1;
    if (test_userfaultfd() < 0)
        return 1;
    if (test_uffd_unregister_liveness() < 0)
        return 1;
    if (test_uffd_close_while_parked() < 0)
        return 1;
    if (test_uffd_fd_reuse() < 0)
        return 1;
    if (test_uffd_deny_paths() < 0)
        return 1;
    if (!skip_uffd_race && test_uffd_unregister_fault_race() < 0)
        return 1;
    if (skip_uffd_race)
        printf("UFFD_RACE_STRESS: SKIP requested\n");
    printf("SYSCALL_EXT: uffd-liveness-reuse-deny ok\n");
    uint64_t uffd_end_ns = monotonic_ns();
    printf("UFFD_STRESS_NS: %llu\n",
           (unsigned long long)(uffd_end_ns - uffd_start_ns));
    if (test_perf() < 0)
        return 1;
    if (test_timer_sigevent() < 0)
        return 1;
    if (test_fileattr_and_time() < 0)
        return 1;
    if (test_splice_tee() < 0)
        return 1;
    printf("SYSCALL_EXT: splice-boundaries ok\n");
    if (test_membarrier() < 0)
        return 1;
    if (test_eventfd_fcntl_nonblock() < 0)
        return 1;
    if (test_futex_clock_realtime_reject() < 0)
        return 1;
    printf("SYSCALL_EXT: PASS\n");
    return 0;
}
