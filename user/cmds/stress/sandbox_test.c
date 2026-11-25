/* Linux sandbox ABI: sticky no_new_privs and pointed-to classic BPF filters. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

/* Linux UAPI wire layouts, independent of host kernel headers. */
struct sock_filter {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
};
struct sock_fprog {
    uint16_t len;
    struct sock_filter *filter;
};
#define SECCOMP_MODE_FILTER 2
#define SECCOMP_RET_ERRNO 0x00050000U
#define SECCOMP_RET_ALLOW 0x7fff0000U

static volatile sig_atomic_t trap_received;

static void trap_handler(int sig, siginfo_t *info, void *context) {
#ifdef __aarch64__
    ucontext_t *uc = context;
    if (uc->uc_mcontext.pc != (uintptr_t)info->si_call_addr ||
        uc->uc_mcontext.regs[8] != SYS_getppid) {
        trap_received = -1;
        return;
    }
    uc->uc_mcontext.regs[0] = -ETXTBSY;
#else
    (void)context;
#endif
    trap_received = sig == SIGSYS && info->si_signo == SIGSYS &&
                            info->si_code == 1 && info->si_errno == 42 &&
                            info->si_syscall == SYS_getppid &&
                            info->si_call_addr != NULL && info->si_arch != 0
                        ? 1 : -1;
}

static int filter_trap_probe(void) {
    struct sigaction act = {.sa_sigaction = trap_handler,
                            .sa_flags = SA_SIGINFO};
    sigemptyset(&act.sa_mask);
    struct sock_filter insns[] = {
        {0x20, 0, 0, 0},
        {0x15, 0, 1, SYS_getppid},
        {0x06, 0, 0, 0x00030000U | 42},
        {0x06, 0, 0, SECCOMP_RET_ALLOW},
    };
    struct sock_fprog prog = {.len = 4, .filter = insns};
    if (sigaction(SIGSYS, &act, NULL) ||
        prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0L, 0L))
        return 1;
#ifdef __aarch64__
    errno = 0;
    if (syscall(SYS_getppid) != -1 || errno != ETXTBSY)
        return 3;
#else
    syscall(SYS_getppid);
#endif
    return trap_received == 1 ? 0 : 2;
}

static int wait_ok(pid_t pid) {
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0;
}

static int dumpable_access_probe(void) {
    if (setgid(65534) || setuid(65534) ||
        prctl(PR_GET_DUMPABLE) != 0 || prctl(PR_SET_DUMPABLE, 1L))
        return 1;
    /* Rejected filesystem-ID changes must change neither credentials nor
     * dumpability. setfsuid/setfsgid return the previous ID even on failure. */
    syscall(SYS_setfsuid, 12345);
    syscall(SYS_setfsgid, 12345);
    if (syscall(SYS_setfsuid, -1) != 65534 ||
        syscall(SYS_setfsgid, -1) != 65534 || prctl(PR_GET_DUMPABLE) != 1)
        return 2;
    for (int enabled = 0; enabled < 2; enabled++) {
        int ready[2];
        if (pipe(ready)) return 3;
        pid_t child = fork();
        if (!child) {
            close(ready[0]);
            if (prctl(PR_SET_DUMPABLE, (long)enabled) ||
                write(ready[1], "x", 1) != 1) _exit(4);
            for (;;) pause();
        }
        close(ready[1]);
        char c;
        if (child < 0 || read(ready[0], &c, 1) != 1) return 5;
        close(ready[0]);
        /* Numeric procfs fast paths must enforce the same dumpability
         * policy as following the actual procfs vnode. */
        char path[64], executable[512];
        snprintf(path, sizeof(path), "/proc/%d/exe", child);
        errno = 0;
        ssize_t length = readlink(path, executable, sizeof(executable));
        if (enabled ? length <= 0 : length != -1 || errno != EACCES)
            return 8;
        errno = 0;
        int image = open(path, O_RDONLY);
        if (enabled ? image < 0 : image != -1 || errno != EACCES)
            return 9;
        if (image >= 0) close(image);
        errno = 0;
        long r = ptrace(PTRACE_ATTACH, child, NULL, NULL);
        int ok = enabled ? r == 0 : r == -1 && errno == EPERM;
        if (enabled && r == 0) {
            int status;
            ok = waitpid(child, &status, 0) == child && WIFSTOPPED(status) &&
                 ptrace(PTRACE_DETACH, child, NULL, NULL) == 0;
        }
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        if (!ok) return 6 + enabled;
    }
    return 0;
}

static int dumpable_probe(void) {
    char target[32];
    errno = 0;
    if (readlink("/proc/2147483647/exe", target, sizeof(target)) != -1 ||
        errno != ENOENT)
        return 7;
    if (prctl(PR_GET_DUMPABLE) != 1 || prctl(PR_SET_DUMPABLE, 0L) ||
        prctl(PR_GET_DUMPABLE) != 0) return 1;
    errno = 0;
    if (prctl(PR_SET_DUMPABLE, 2L) != -1 || errno != EINVAL ||
        prctl(PR_GET_DUMPABLE) != 0) return 2;
    pid_t child = fork();
    if (!child) {
        if (prctl(PR_GET_DUMPABLE) != 0) _exit(3);
        execl("/proc/self/exe", "sandbox_test", "--dumpable-exec", NULL);
        _exit(4);
    }
    if (!wait_ok(child) || prctl(PR_GET_DUMPABLE) != 0 ||
        prctl(PR_SET_DUMPABLE, 1L)) return 5;
    child = fork();
    if (!child) _exit(dumpable_access_probe());
    return wait_ok(child) ? 0 : 6;
}

static int filter_probe(void) {
    struct sock_filter insns[] = {
        {0x20, 0, 0, 0},
        {0x15, 0, 1, SYS_getppid},
        {0x06, 0, 0, SECCOMP_RET_ERRNO | EPERM},
        {0x06, 0, 0, SECCOMP_RET_ALLOW},
    };
    struct sock_fprog prog = {.len = 4, .filter = insns};
    if (prctl(PR_GET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L) != 0)
        return 1;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0L, 0L))
        return 2;
    errno = 0;
    if (syscall(SYS_getppid) != -1 || errno != EPERM ||
        syscall(SYS_getpid) <= 0)
        return 3;
    pid_t child = fork();
    if (!child) {
        errno = 0;
        int denied = syscall(SYS_getppid) == -1 && errno == EPERM;
        _exit(denied && prctl(PR_GET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L) == 1 ? 0
                                                                        : 4);
    }
    return wait_ok(child) ? 0 : 5;
}

static int filter_stack_probe(void) {
    /* LDX/STX scratch memory must preserve A; a newer TRACE must not
     * weaken an older ERRNO, and equally ranked newest ERRNO data wins. */
    struct sock_filter insns[] = {
        {0x20, 0, 0, 0},
        {0x01, 0, 0, SYS_getppid},
        {0x03, 0, 0, 0},
        {0x61, 0, 0, 0},
        {0x1d, 0, 1, 0},
        {0x06, 0, 0, SECCOMP_RET_ERRNO | EPERM},
        {0x06, 0, 0, SECCOMP_RET_ALLOW},
    };
    struct sock_fprog prog = {.len = 7, .filter = insns};
    if (prctl(PR_GET_SECCOMP, 0L, 0L, 0L, 0L) != 0 ||
        prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) ||
        syscall(SYS_seccomp, 1, 0, &prog))
        return 1;
    if (prctl(PR_GET_SECCOMP, 0L, 0L, 0L, 0L) != 2)
        return 2;
    insns[5].k = 0x7ff00000U;
    if (syscall(SYS_seccomp, 1, 0, &prog))
        return 3;
    errno = 0;
    if (syscall(SYS_getppid) != -1 || errno != EPERM)
        return 4;
    insns[5].k = SECCOMP_RET_ERRNO | EACCES;
    if (syscall(SYS_seccomp, 1, 0, &prog))
        return 5;
    errno = 0;
    if (syscall(SYS_getppid) != -1 || errno != EACCES)
        return 6;
    return syscall(SYS_getpid) > 0 ? 0 : 7;
}

static int exec_probe(int enabled) {
    if (setgid(65534) || setuid(65534))
        return 1;
    if (enabled && prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L))
        return 2;
    execl("/tmp/sandbox-setid", "sandbox_test", enabled ? "--nnp" : "--setid",
          NULL);
    return 3;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--dumpable-exec") == 0)
        return prctl(PR_GET_DUMPABLE) == 1 ? 0 : 1;
    if (argc == 2) {
        int enabled = strcmp(argv[1], "--nnp") == 0;
        return geteuid() == (enabled ? 65534 : 0) &&
                       prctl(PR_GET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L) == enabled
                   ? 0
                   : 1;
    }
    int dump_result = dumpable_probe();
    if (dump_result) {
        printf("SANDBOX: FAIL dumpable=%d errno=%d\n", dump_result, errno);
        return 1;
    }
    errno = 0;
    if (prctl(PR_SET_NO_NEW_PRIVS, 0L, 0L, 0L, 0L) != -1 || errno != EINVAL)
        goto fail;
    errno = 0;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 1L, 0L, 0L) != -1 || errno != EINVAL)
        goto fail;
    pid_t child = fork();
    if (!child)
        _exit(filter_probe());
    if (!wait_ok(child)) {
        puts("SANDBOX: FAIL seccomp-filter");
        goto fail;
    }
    child = fork();
    if (!child)
        _exit(filter_trap_probe());
    if (!wait_ok(child)) {
        puts("SANDBOX: FAIL seccomp-trap");
        goto fail;
    }
    child = fork();
    if (!child)
        _exit(filter_stack_probe());
    if (!wait_ok(child)) {
        puts("SANDBOX: FAIL seccomp-stack");
        goto fail;
    }
    uint32_t action = SECCOMP_RET_ALLOW;
    if (syscall(SYS_seccomp, 2, 0, &action) || action != SECCOMP_RET_ALLOW)
        goto fail;
    action = 0x12340000U;
    errno = 0;
    if (syscall(SYS_seccomp, 2, 0, &action) != -1 || errno != EOPNOTSUPP ||
        action != 0x12340000U)
        goto fail;
    int in = open("/proc/self/exe", O_RDONLY);
    int out = open("/tmp/sandbox-setid", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (in < 0 || out < 0)
        goto fail;
    char buf[4096];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, n) != n)
            goto fail;
    }
    close(in);
    close(out);
    if (n < 0 || chmod("/tmp/sandbox-setid", 04755))
        goto fail;
    for (int enabled = 0; enabled < 2; enabled++) {
        child = fork();
        if (!child)
            _exit(exec_probe(enabled));
        if (!wait_ok(child))
            goto fail;
    }
    unlink("/tmp/sandbox-setid");
    puts("SANDBOX: PASS no-new-privs fork+exec+setid "
         "seccomp-pointer+errno+inherit+stack+scratch+mode+sigsys+dumpable+ptrace");
    return 0;
fail:
    unlink("/tmp/sandbox-setid");
    printf("SANDBOX: FAIL errno=%d\n", errno);
    return 1;
}
