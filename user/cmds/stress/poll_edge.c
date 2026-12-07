/*
 * poll_edge — LTP-style edge-semantics tests for the Linux ABI poll area:
 * poll/ppoll/select/pselect6 timeout and validation boundaries, POLLNVAL /
 * POLLHUP reporting rules, and epoll LT/ET/ONESHOT/dup/nesting semantics.
 *
 * Each test returns 0 on success; any deviation prints POLL_EDGE: FAIL.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>

#if defined(SYS_pselect6_time64)
#define A20_SYS_pselect6 SYS_pselect6_time64
#else
#define A20_SYS_pselect6 SYS_pselect6
#endif
#if defined(SYS_ppoll_time64)
#define A20_SYS_ppoll SYS_ppoll_time64
#else
#define A20_SYS_ppoll SYS_ppoll
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_epoll_pwait2
#define SYS_epoll_pwait2 441
#endif

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int fail(const char *what, long got)
{
    printf("POLL_EDGE: FAIL %s (got=%ld errno=%d)\n", what, got, errno);
    return -1;
}

/* poll timeout boundaries: 0 = poll-only, short = bounded wait,
 * -1 = wait until an event. */
static int test_poll_timeouts(void)
{
    int p[2];
    if (pipe(p) < 0)
        return fail("pipe", -1);
    struct pollfd pfd = { .fd = p[0], .events = POLLIN };

    uint64_t t0 = now_ms();
    if (poll(&pfd, 1, 0) != 0)
        return fail("poll timeout=0 result", -1);
    if (now_ms() - t0 > 200)
        return fail("poll timeout=0 not immediate", (long)(now_ms() - t0));

    t0 = now_ms();
    if (poll(&pfd, 1, 60) != 0)
        return fail("poll timeout=60 result", -1);
    uint64_t el = now_ms() - t0;
    if (el < 40 || el > 3000)
        return fail("poll timeout=60 elapsed", (long)el);

    /* poll(-1) must block until the event, not return early/late. */
    pid_t child = fork();
    if (child < 0)
        return fail("fork", -1);
    if (child == 0) {
        usleep(60000);
        _exit(write(p[1], "x", 1) == 1 ? 0 : 1);
    }
    t0 = now_ms();
    int r = poll(&pfd, 1, -1);
    el = now_ms() - t0;
    int status = 0;
    waitpid(child, &status, 0);
    close(p[0]);
    close(p[1]);
    if (r != 1 || !(pfd.revents & POLLIN))
        return fail("poll(-1) event", r);
    if (el < 40 || el > 3000)
        return fail("poll(-1) elapsed", (long)el);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fail("poll(-1) child", status);
    return 0;
}

/* POLLNVAL on invalid fds, fd<1 ignored entries, and HUP/ERR reported even
 * when not requested in .events. */
static int test_poll_revents(void)
{
    int p[2];
    if (pipe(p) < 0)
        return fail("pipe", -1);

    /* Closed fd -> POLLNVAL. */
    int tmp = open("/tmp/poll_edge_nval.tmp", O_CREAT | O_RDWR, 0600);
    if (tmp < 0)
        return fail("open nval", -1);
    close(tmp);
    unlink("/tmp/poll_edge_nval.tmp");
    struct pollfd pfd = { .fd = tmp, .events = POLLIN };
    if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLNVAL))
        return fail("poll POLLNVAL missing", pfd.revents);

    /* fd == -1 entry is ignored. */
    pfd.fd = -1;
    pfd.revents = 0xff;
    if (poll(&pfd, 1, 0) != 0 || pfd.revents != 0)
        return fail("poll fd=-1 not ignored", pfd.revents);

    /* Peer close -> POLLHUP even though only POLLIN was requested. */
    close(p[1]);
    pfd.fd = p[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLHUP))
        return fail("poll POLLHUP missing", pfd.revents);

    /* HUP/ERR are reported even with events == 0. */
    pfd.events = 0;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLHUP))
        return fail("poll HUP with events=0", pfd.revents);
    close(p[0]);
    return 0;
}

static int test_poll_cross_page_results(void)
{
    enum { count = 12 };
    long page = sysconf(_SC_PAGESIZE);
    if (page <= (long)(count * sizeof(struct pollfd)))
        return fail("poll page size", page);
    char *memory = mmap(NULL, 2 * (size_t)page, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return fail("poll buffer mmap", -1);

    /* Position the third revents field halfway across the page boundary. */
    char *user = memory + page - 2 * sizeof(struct pollfd) -
                 offsetof(struct pollfd, revents) - 1;
    struct pollfd records[count];
    for (int i = 0; i < count; i++)
        records[i] = (struct pollfd){.fd = -1, .events = POLLIN + i,
                                     .revents = 0x6b6b};
    memcpy(user, records, sizeof(records));

    int result = 0;
    int ready = poll((struct pollfd *)user, count, 0);
    if (ready != 0) {
        result = fail("poll cross-page result", ready);
        goto out;
    }
    for (int i = 0; i < count; i++) {
        struct pollfd actual;
        memcpy(&actual, user + i * sizeof(actual), sizeof(actual));
        if (actual.fd != records[i].fd || actual.events != records[i].events ||
            actual.revents != 0) {
            result = fail("poll cross-page field update", i);
            goto out;
        }
    }
    if (mprotect(memory + page, (size_t)page, PROT_READ) < 0) {
        result = fail("poll output mprotect", -1);
        goto out;
    }
    errno = 0;
    ready = poll((struct pollfd *)user, count, 0);
    if (ready != -1 || errno != EFAULT)
        result = fail("poll read-only result page", ready);
out:
    munmap(memory, 2 * (size_t)page);
    return result;
}

/* select readiness result must leave only ready fds set; bad timeouts are
 * EINVAL. */
static int test_select_semantics(void)
{
    int p[2], q[2];
    if (pipe(p) < 0 || pipe(q) < 0)
        return fail("pipe", -1);
    if (write(p[1], "x", 1) != 1)
        return fail("pipe write", -1);

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    FD_SET(q[0], &rfds);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
    int nfds = (p[0] > q[0] ? p[0] : q[0]) + 1;
    if (select(nfds, &rfds, NULL, NULL, &tv) != 1)
        return fail("select ready count", -1);
    if (!FD_ISSET(p[0], &rfds))
        return fail("select ready fd cleared", -1);
    if (FD_ISSET(q[0], &rfds))
        return fail("select unready fd left set", -1);

    /* musl select() rejects negative times itself; the kernel side is
     * exercised through raw pselect6 below. */
    struct timeval bad = { .tv_sec = -1, .tv_usec = 0 };
    if (select(0, NULL, NULL, NULL, &bad) != -1 || errno != EINVAL)
        return fail("select negative tv_sec", errno);

    struct timespec nts = { .tv_sec = -1, .tv_nsec = 0 };
    long r = syscall(A20_SYS_pselect6, 0, NULL, NULL, NULL, &nts, NULL);
    if (r != -1 || errno != EINVAL)
        return fail("pselect6 negative tv_sec", r);
    nts.tv_sec = 0;
    nts.tv_nsec = 1000000000L;
    r = syscall(A20_SYS_pselect6, 0, NULL, NULL, NULL, &nts, NULL);
    if (r != -1 || errno != EINVAL)
        return fail("pselect6 tv_nsec=1e9", r);

    /* pselect6 sigmask blob with a wrong size is EINVAL. */
    sigset_t mask;
    sigemptyset(&mask);
    struct { void *ss; size_t ss_len; } blob = { &mask, 4 };
    struct timespec zts = { .tv_sec = 0, .tv_nsec = 0 };
    r = syscall(A20_SYS_pselect6, 0, NULL, NULL, NULL, &zts, &blob);
    if (r != -1 || errno != EINVAL)
        return fail("pselect6 sigsetsize", r);

    r = syscall(A20_SYS_ppoll, NULL, 0, &nts, &mask, 8);
    if (r != -1 || errno != EINVAL)
        return fail("ppoll negative tv_sec", r);
    r = syscall(A20_SYS_ppoll, NULL, 0, &zts, &mask, 4);
    if (r != -1 || errno != EINVAL)
        return fail("ppoll sigsetsize", r);

    close(p[0]); close(p[1]); close(q[0]); close(q[1]);
    return 0;
}

/* Exercise the wire ABI directly. libc may implement select with pselect6. */
static int test_raw_wait_abi(void)
{
#if defined(SYS__newselect) || defined(SYS_select)
#ifdef SYS__newselect
    const long select_nr = SYS__newselect;
#else
    const long select_nr = SYS_select;
#endif
    long tv[2] = {0, 50000};
    uint64_t start = now_ms();
    long r = syscall(select_nr, 0, NULL, NULL, NULL, tv, (void *)1);
    if (r != 0 || now_ms() - start < 45 || tv[0] != 0 || tv[1] != 0)
        return fail("raw select timeval or ignored sixth register", r);
    if (syscall(select_nr, 1, (void *)1, NULL, NULL, tv) != -1 || errno != EFAULT)
        return fail("raw select invalid fd_set", errno);
#endif
#if defined(SYS_ppoll) && defined(SYS_ppoll_time64) && __SIZEOF_LONG__ == 4
    long ts32[2] = {0, 50000000};
    uint64_t before = now_ms();
    if (syscall(SYS_ppoll, NULL, 0, ts32, NULL, 0) || now_ms() - before < 45)
        return fail("raw ppoll time32", errno);
    before = now_ms();
    ts32[1] = 50000000;
    if (syscall(SYS_pselect6, 0, NULL, NULL, NULL, ts32, NULL) || now_ms() - before < 45)
        return fail("raw pselect6 time32", errno);
#endif
#ifdef SYS_epoll_create
    int ep = syscall(SYS_epoll_create, 1);
    if (ep < 0 || syscall(SYS_epoll_create, 0) != -1 || errno != EINVAL)
        return fail("legacy epoll_create size", errno);
    close(ep);
#endif
#ifdef SYS_eventfd
    int ev = syscall(SYS_eventfd, 0, -1);
    if (ev < 0)
        return fail("legacy eventfd unused flags", errno);
    close(ev);
#endif
#ifdef SYS_signalfd
    uint64_t sigmask = 0;
    int sigfd = syscall(SYS_signalfd, -1, &sigmask, sizeof(sigmask), -1);
    if (sigfd < 0)
        return fail("legacy signalfd unused flags", errno);
    close(sigfd);
#endif
#if defined(SYS_timerfd_settime32) && defined(SYS_timerfd_gettime64)
    int timer = timerfd_create(CLOCK_MONOTONIC, 0);
    int32_t old32[4], arm32[4] = {1, 2345, 5, 6789};
    int64_t current64[4];
    if (timer < 0 || syscall(SYS_timerfd_settime32, timer, 0, arm32, old32) ||
        syscall(SYS_timerfd_gettime64, timer, current64) ||
        old32[2] != 0 || current64[0] != 1 || current64[2] < 4 || current64[2] > 5)
        return fail("timerfd time32 to time64", errno);
    close(timer);
#endif
    return 0;
}

static int test_pidfd_exit_wakeup(void)
{
    int gate[2];
    if (pipe(gate) < 0)
        return fail("pidfd pipe", errno);
    pid_t child = fork();
    if (child == 0) {
        char ch;
        close(gate[1]);
        if (read(gate[0], &ch, 1) == 1)
            usleep(50000);
        _exit(0);
    }
    close(gate[0]);
    if (child < 0)
        return fail("pidfd fork", errno);
    int fd = syscall(SYS_pidfd_open, child, 0);
    int ep = epoll_create1(0);
    struct epoll_event interest = {.events = EPOLLIN}, result = {0};
    int ok = fd >= 0 && ep >= 0 &&
             epoll_ctl(ep, EPOLL_CTL_ADD, fd, &interest) == 0 &&
             epoll_wait(ep, &result, 1, 0) == 0;
    if (write(gate[1], "x", 1) != 1)
        ok = 0;
    close(gate[1]);
    if (ok)
        ok = epoll_wait(ep, &result, 1, 2000) == 1 && (result.events & EPOLLIN);
    waitpid(child, NULL, 0);
    struct pollfd pfd = {.fd = fd, .events = 0};
    if (ok)
        ok = poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP);
    close(fd);
    close(ep);
    return ok ? 0 : fail("pidfd exit notification", result.events);
}

static int test_pidfd_open_zombie(void)
{
    pid_t child = fork();
    if (child < 0)
        return fail("zombie fork", errno);
    if (child == 0)
        _exit(0);
    siginfo_t si;
    int ok = waitid(P_PID, child, &si, WEXITED | WNOWAIT) == 0;
    int fd = syscall(SYS_pidfd_open, child, 0);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    ok = ok && fd >= 0 && poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN);
    close(fd);
    waitpid(child, NULL, 0);
    return ok ? 0 : fail("first pidfd on zombie", pfd.revents);
}

/* ppoll timespec timeout boundaries. */
static int test_ppoll_timeouts(void)
{
    int p[2];
    if (pipe(p) < 0)
        return fail("pipe", -1);
    struct pollfd pfd = { .fd = p[0], .events = POLLIN };
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000 };

    uint64_t t0 = now_ms();
    if (ppoll(&pfd, 1, &ts, NULL) != 0)
        return fail("ppoll 50ms result", -1);
    uint64_t el = now_ms() - t0;
    if (el < 30 || el > 3000)
        return fail("ppoll 50ms elapsed", (long)el);

    ts.tv_nsec = 0;
    t0 = now_ms();
    if (ppoll(&pfd, 1, &ts, NULL) != 0)
        return fail("ppoll 0 result", -1);
    if (now_ms() - t0 > 200)
        return fail("ppoll 0 not immediate", (long)(now_ms() - t0));

    /* nfds == 0 with a timeout is a plain sleep. */
    ts.tv_nsec = 40000000;
    t0 = now_ms();
    if (ppoll(NULL, 0, &ts, NULL) != 0)
        return fail("ppoll nfds=0 result", -1);
    if (now_ms() - t0 < 20)
        return fail("ppoll nfds=0 did not wait", (long)(now_ms() - t0));

    close(p[0]);
    close(p[1]);
    return 0;
}

static int test_epoll_validation(void)
{
    if (epoll_create(0) != -1 || errno != EINVAL)
        return fail("epoll_create(0)", errno);
    if (epoll_create(-5) != -1 || errno != EINVAL)
        return fail("epoll_create(-5)", errno);
    if (epoll_create1(~EPOLL_CLOEXEC) != -1 || errno != EINVAL)
        return fail("epoll_create1 bad flags", errno);

    int ep = epoll_create1(0);
    int p[2];
    if (ep < 0 || pipe(p) < 0)
        return fail("epoll setup", -1);
    struct epoll_event ev = { .events = EPOLLIN };
    struct epoll_event out;

    /* wait with maxevents <= 0 is EINVAL. */
    if (epoll_wait(ep, &out, 0, 0) != -1 || errno != EINVAL)
        return fail("epoll_wait maxevents=0", errno);

    /* ctl on a non-epoll fd is EINVAL; on a bad target fd is EBADF. */
    if (epoll_ctl(p[0], EPOLL_CTL_ADD, p[1], &ev) != -1 || errno != EINVAL)
        return fail("epoll_ctl non-epoll epfd", errno);
    if (epoll_ctl(ep, EPOLL_CTL_ADD, 9999, &ev) != -1 || errno != EBADF)
        return fail("epoll_ctl bad target", errno);

    /* An epoll fd cannot watch itself. */
    if (epoll_ctl(ep, EPOLL_CTL_ADD, ep, &ev) != -1 || errno != EINVAL)
        return fail("epoll_ctl self", errno);

    /* Directories and regular files are not pollable: EPERM. */
    int dfd = open("/tmp", O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        if (epoll_ctl(ep, EPOLL_CTL_ADD, dfd, &ev) != -1 || errno != EPERM)
            return fail("epoll_ctl directory", errno);
        close(dfd);
    }
    int ffd = open("/tmp/poll_edge_reg.tmp", O_CREAT | O_RDWR, 0600);
    if (ffd < 0)
        return fail("open regular", -1);
    if (epoll_ctl(ep, EPOLL_CTL_ADD, ffd, &ev) != -1 || errno != EPERM)
        return fail("epoll_ctl regular file", errno);
    close(ffd);
    unlink("/tmp/poll_edge_reg.tmp");

    /* Duplicate ADD is EEXIST; MOD/DEL of a missing fd is ENOENT. */
    static struct epoll_event large_out[10000];
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("epoll_ctl ADD", errno);
    if (write(p[1], "x", 1) != 1 ||
        epoll_wait(ep, large_out, sizeof(large_out) / sizeof(large_out[0]), 0) != 1 ||
        !(large_out[0].events & EPOLLIN))
        return fail("epoll_wait large output array", errno);
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != -1 || errno != EEXIST)
        return fail("epoll_ctl re-ADD", errno);
    if (epoll_ctl(ep, EPOLL_CTL_MOD, p[1], &ev) != -1 || errno != ENOENT)
        return fail("epoll_ctl MOD missing", errno);
    if (epoll_ctl(ep, EPOLL_CTL_DEL, p[1], NULL) != -1 || errno != ENOENT)
        return fail("epoll_ctl DEL missing", errno);
    if (epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) != 0)
        return fail("epoll_ctl DEL", errno);
    if (epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) != -1 || errno != ENOENT)
        return fail("epoll_ctl re-DEL", errno);

    close(ep);
    close(p[0]);
    close(p[1]);
    return 0;
}

/* Circular epoll nesting is refused with ELOOP; plain nesting works. */
static int test_epoll_nesting(void)
{
    int ep1 = epoll_create1(0);
    int ep2 = epoll_create1(0);
    if (ep1 < 0 || ep2 < 0)
        return fail("epoll_create1", -1);
    struct epoll_event ev = { .events = EPOLLIN };

    if (epoll_ctl(ep1, EPOLL_CTL_ADD, ep2, &ev) != 0)
        return fail("nested epoll ADD", errno);
    if (epoll_ctl(ep2, EPOLL_CTL_ADD, ep1, &ev) != -1 || errno != ELOOP)
        return fail("epoll cycle not ELOOP", errno);

    /* A readable leaf inside ep2 makes ep1 readable. */
    int p[2];
    if (pipe(p) < 0)
        return fail("pipe", -1);
    if (epoll_ctl(ep2, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("epoll leaf ADD", errno);
    if (write(p[1], "x", 1) != 1)
        return fail("pipe write", -1);
    struct epoll_event out;
    if (epoll_wait(ep1, &out, 1, 500) != 1)
        return fail("nested epoll wait", -1);

    close(p[0]); close(p[1]);
    close(ep1); close(ep2);
    return 0;
}

/* A dup'ed epoll fd shares the interest list with the original. */
static int test_epoll_dup(void)
{
    int ep = epoll_create1(0);
    int p[2];
    if (ep < 0 || pipe(p) < 0)
        return fail("setup", -1);
    int dupfd = dup(ep);
    if (dupfd < 0)
        return fail("dup", -1);

    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = 7 };
    /* Register through the dup; the event must arrive on the original. */
    if (epoll_ctl(dupfd, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("epoll_ctl via dup", errno);
    if (write(p[1], "x", 1) != 1)
        return fail("pipe write", -1);
    struct epoll_event out;
    if (epoll_wait(ep, &out, 1, 500) != 1 || out.data.u32 != 7)
        return fail("epoll_wait shared instance", -1);

    /* Closing the dup keeps the instance alive; closing the original fd
     * number last still allows the dup-side registration to work. */
    close(dupfd);
    char c;
    if (read(p[0], &c, 1) != 1)
        return fail("drain pipe", -1);
    if (epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) != 0)
        return fail("epoll DEL after dup close", errno);

    close(ep);
    close(p[0]);
    close(p[1]);
    return 0;
}

/* ET: one event per readiness edge; LT: event repeats while still ready. */
static int test_epoll_et_lt(void)
{
    int p[2];
    if (pipe(p) < 0)
        return fail("pipe", -1);

    /* --- edge-triggered --- */
    int ep = epoll_create1(0);
    if (ep < 0)
        return fail("epoll_create1", -1);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET };
    struct epoll_event out;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("ET ADD", errno);
    if (write(p[1], "ab", 2) != 2)
        return fail("ET write", -1);
    if (epoll_wait(ep, &out, 1, 500) != 1 || !(out.events & EPOLLIN))
        return fail("ET initial event", -1);
    /* No new data: no redelivery. */
    if (epoll_wait(ep, &out, 1, 0) != 0)
        return fail("ET redelivered without edge", -1);
    /* Partial drain, still no new edge. */
    char c;
    if (read(p[0], &c, 1) != 1)
        return fail("ET read", -1);
    if (epoll_wait(ep, &out, 1, 0) != 0)
        return fail("ET redelivered after partial read", -1);
    /* New data is a new edge. */
    if (write(p[1], "c", 1) != 1)
        return fail("ET rewrite", -1);
    if (epoll_wait(ep, &out, 1, 500) != 1)
        return fail("ET edge after new write", -1);
    close(ep);

    /* --- level-triggered --- */
    int p2[2];
    if (pipe(p2) < 0)
        return fail("pipe2", -1);
    ep = epoll_create1(0);
    if (ep < 0)
        return fail("epoll_create1 lt", -1);
    ev.events = EPOLLIN;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p2[0], &ev) != 0)
        return fail("LT ADD", errno);
    if (write(p2[1], "ab", 2) != 2)
        return fail("LT write", -1);
    if (epoll_wait(ep, &out, 1, 500) != 1)
        return fail("LT initial event", -1);
    if (read(p2[0], &c, 1) != 1)
        return fail("LT read", -1);
    /* One byte remains: LT must report again. */
    if (epoll_wait(ep, &out, 1, 500) != 1)
        return fail("LT repeat while ready", -1);
    if (read(p2[0], &c, 1) != 1)
        return fail("LT drain", -1);
    if (epoll_wait(ep, &out, 1, 0) != 0)
        return fail("LT event after drain", -1);

    close(ep);
    close(p[0]); close(p[1]);
    close(p2[0]); close(p2[1]);
    return 0;
}

/* EPOLLONESHOT disables the interest until re-armed with MOD. */
static int test_epoll_oneshot(void)
{
    int p[2];
    int ep = epoll_create1(0);
    if (ep < 0 || pipe(p) < 0)
        return fail("setup", -1);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLONESHOT };
    struct epoll_event out;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("ONESHOT ADD", errno);
    if (write(p[1], "ab", 2) != 2)
        return fail("ONESHOT write", -1);
    if (epoll_wait(ep, &out, 1, 500) != 1)
        return fail("ONESHOT first event", -1);
    /* Data remains, but the interest is disabled now. */
    if (epoll_wait(ep, &out, 1, 0) != 0)
        return fail("ONESHOT redelivered", -1);
    /* New data must not re-enable it either. */
    if (write(p[1], "c", 1) != 1)
        return fail("ONESHOT rewrite", -1);
    if (epoll_wait(ep, &out, 1, 0) != 0)
        return fail("ONESHOT re-enabled by write", -1);
    /* MOD re-arms; buffered data reports immediately. */
    if (epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) != 0)
        return fail("ONESHOT rearm", errno);
    if (epoll_wait(ep, &out, 1, 500) != 1)
        return fail("ONESHOT after rearm", -1);

    close(ep);
    close(p[0]);
    close(p[1]);
    return 0;
}

/* One ready registration is consumed once, even across waiters sharing
 * the instance. Also cover an interest set with a legacy nested watch. */
static int test_epoll_oneshot_shared_wait(void)
{
    for (int mixed = 0; mixed < 2; mixed++) {
        int ep = epoll_create1(0);
        int nested = mixed ? epoll_create1(0) : -1;
        int data[2], barrier[2];
        if (ep < 0 || (mixed && nested < 0) || pipe(data) < 0 || pipe(barrier) < 0)
            return fail("shared oneshot setup", errno);
        struct epoll_event ev = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 3};
        if (epoll_ctl(ep, EPOLL_CTL_ADD, data[0], &ev) < 0)
            return fail("shared oneshot add", errno);
        ev = (struct epoll_event){.events = EPOLLIN, .data.u64 = 4};
        if (mixed && epoll_ctl(ep, EPOLL_CTL_ADD, nested, &ev) < 0)
            return fail("shared oneshot nested watch", errno);

        pid_t waiters[2];
        for (int i = 0; i < 2; i++) {
            waiters[i] = fork();
            if (waiters[i] < 0)
                return fail("shared oneshot fork", errno);
            if (!waiters[i]) {
                close(barrier[0]);
                if (write(barrier[1], "r", 1) != 1)
                    _exit(2);
                struct epoll_event out;
                int result = epoll_wait(ep, &out, 1, 600);
                if (!result)
                    _exit(0);
                _exit(result == 1 && out.data.u64 == 3 && (out.events & EPOLLIN) ? 1 : 2);
            }
        }
        close(barrier[1]);
        for (int i = 0; i < 2; i++) {
            char ready;
            if (read(barrier[0], &ready, 1) != 1 || ready != 'r')
                return fail("shared oneshot barrier", errno);
        }
        close(barrier[0]);
        if (write(data[1], "x", 1) != 1)
            return fail("shared oneshot write", errno);

        int delivered = 0;
        for (int i = 0; i < 2; i++) {
            int status;
            if (waitpid(waiters[i], &status, 0) != waiters[i] ||
                !WIFEXITED(status) || WEXITSTATUS(status) > 1)
                return fail("shared oneshot wait", errno);
            delivered += WEXITSTATUS(status);
        }
        if (delivered != 1)
            return fail("shared oneshot event count", delivered);
        close(ep);
        if (mixed)
            close(nested);
        close(data[0]);
        close(data[1]);
    }
    return 0;
}

static int test_epoll_mixed_timer(void)
{
    int ep = epoll_create1(0);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    int event = eventfd(0, EFD_NONBLOCK);
    if (ep < 0 || timer < 0 || event < 0)
        return fail("mixed timer setup", errno);
    struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 1};
    if (epoll_ctl(ep, EPOLL_CTL_ADD, event, &ev) < 0)
        return fail("mixed eventfd add", errno);
    ev.data.u64 = 2;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, timer, &ev) < 0)
        return fail("mixed timerfd add", errno);

    struct itimerspec expiration = {.it_value = {.tv_nsec = 30 * 1000 * 1000}};
    if (timerfd_settime(timer, 0, &expiration, NULL) < 0)
        return fail("mixed timerfd arm", errno);
    int count = epoll_wait(ep, &ev, 1, 1000);
    if (count != 1 || ev.data.u64 != 2 || !(ev.events & EPOLLIN))
        return fail("mixed timerfd wait", count);

    uint64_t one = 1;
    if (write(event, &one, sizeof(one)) != sizeof(one))
        return fail("mixed eventfd write", errno);
    unsigned seen = 0;
    for (int i = 0; i < 2; i++) {
        count = epoll_wait(ep, &ev, 1, 0);
        if (count != 1 || ev.data.u64 < 1 || ev.data.u64 > 2 || !(ev.events & EPOLLIN))
            return fail("mixed level wait", count);
        seen |= 1u << ev.data.u64;
    }
    if (seen != ((1u << 1) | (1u << 2)))
        return fail("mixed level fairness", seen);

    close(event);
    close(timer);
    close(ep);
    return 0;
}

static void epoll_race_signal_handler(int signo)
{
    (void)signo;
}

/* Race signal cancellation against a newly ready source. Either readiness or
 * EINTR may win the first wait; after EINTR the still-pending edge must be
 * observable on the next wait. */
static int test_epoll_cancel_readiness_race(void)
{
    for (int iteration = 0; iteration < 8; iteration++) {
        int p[2], ready[2];
        if (pipe(p) < 0 || pipe(ready) < 0)
            return fail("cancel-race pipe", errno);
        int ep = epoll_create1(0);
        if (ep < 0)
            return fail("cancel-race epoll", errno);
        struct epoll_event ev = { .events = EPOLLIN | ((iteration & 1) ? EPOLLET : 0) };
        if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
            return fail("cancel-race ADD", errno);
        pid_t child = fork();
        if (child < 0)
            return fail("cancel-race fork", errno);
        if (child == 0) {
            close(ready[0]);
            sigset_t blocked, unblocked;
            sigemptyset(&blocked);
            sigaddset(&blocked, SIGUSR1);
            if (sigprocmask(SIG_BLOCK, &blocked, NULL) != 0)
                _exit(2);
            struct sigaction action;
            memset(&action, 0, sizeof(action));
            action.sa_handler = epoll_race_signal_handler;
            sigemptyset(&action.sa_mask);
            if (sigaction(SIGUSR1, &action, NULL) != 0 ||
                write(ready[1], "R", 1) != 1)
                _exit(3);
            close(ready[1]);
            sigemptyset(&unblocked);
            struct epoll_event out;
            int result = epoll_pwait(ep, &out, 1, 2000, &unblocked);
            if (result < 0 && errno == EINTR)
                result = epoll_wait(ep, &out, 1, 2000);
            if (result != 1 || !(out.events & EPOLLIN))
                _exit(4);
            char byte;
            if (read(p[0], &byte, 1) != 1 || byte != 'x')
                _exit(5);
            _exit(0);
        }

        close(ready[1]);
        char marker;
        if (read(ready[0], &marker, 1) != 1 || marker != 'R')
            return fail("cancel-race ready handshake", -1);
        close(ready[0]);
        usleep(1000);
        if (kill(child, SIGUSR1) != 0 || write(p[1], "x", 1) != 1)
            return fail("cancel-race signal/readiness injection", errno);
        int status = 0;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0)
            return fail("cancel-race child outcome", status);
        close(ep);
        close(p[0]);
        close(p[1]);
    }
    return 0;
}

/* Closing the last descriptor for a disabled ONESHOT watch must not leave a
 * stale notification attached to the integer when that number is reused. */
static int test_epoll_final_close_reuse(void)
{
    int p[2];
    if (pipe(p) < 0)
        return fail("final-close pipe", errno);
    int ep = epoll_create1(0);
    if (ep < 0)
        return fail("final-close epoll", errno);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLONESHOT,
                              .data.u64 = 0xabcddcba };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("final-close ADD", errno);
    if (write(p[1], "x", 1) != 1)
        return fail("final-close initial ready", errno);
    struct epoll_event out;
    if (epoll_wait(ep, &out, 1, 500) != 1 || !(out.events & EPOLLIN))
        return fail("final-close disable ONESHOT", -1);

    int watched_fd = p[0];
    close(p[0]);
    void (*old_sigpipe)(int) = signal(SIGPIPE, SIG_IGN);
    if (old_sigpipe == SIG_ERR)
        return fail("final-close ignore SIGPIPE", errno);
    errno = 0;
    ssize_t after_final_read_close = write(p[1], "y", 1);
    int write_errno = errno;
    if (signal(SIGPIPE, old_sigpipe) == SIG_ERR)
        return fail("final-close restore SIGPIPE", errno);
    if (after_final_read_close != -1 || write_errno != EPIPE) {
        errno = write_errno;
        return fail("final-close did not release pipe reader", errno);
    }
    close(p[1]);
    int replacement = eventfd(0, EFD_NONBLOCK);
    if (replacement < 0)
        return fail("final-close replacement", errno);
    if (replacement != watched_fd) {
        if (dup2(replacement, watched_fd) != watched_fd)
            return fail("final-close force fd reuse", errno);
        close(replacement);
        replacement = watched_fd;
    }
    ev.events = EPOLLIN;
    ev.data.u64 = 0x12344321;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, replacement, &ev) != 0)
        return fail("final-close reuse ADD", errno);
    uint64_t one = 1;
    if (write(replacement, &one, sizeof(one)) != (ssize_t)sizeof(one))
        return fail("final-close replacement ready", errno);
    int result = epoll_wait(ep, &out, 1, 500);
    if (result != 1 || out.data.u64 != ev.data.u64 ||
        !(out.events & EPOLLIN))
        return fail("final-close reused identity delivery", result);

    close(ep);
    close(replacement);
    return 0;
}

/* EPOLLHUP is delivered even when only EPOLLIN was requested; the data
 * union round-trips. */
static int test_epoll_hup_and_data(void)
{
    int p[2];
    int ep = epoll_create1(0);
    if (ep < 0 || pipe(p) < 0)
        return fail("setup", -1);
    struct epoll_event ev = { .events = EPOLLIN,
                              .data.u64 = 0xdeadbeefcafe1234ULL };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("HUP ADD", errno);
    close(p[1]);
    struct epoll_event out;
    if (epoll_wait(ep, &out, 1, 500) != 1)
        return fail("HUP wait", -1);
    if (!(out.events & EPOLLHUP))
        return fail("EPOLLHUP missing", out.events);
    if (out.data.u64 != 0xdeadbeefcafe1234ULL)
        return fail("epoll data roundtrip", (long)out.data.u64);

    close(ep);
    close(p[0]);
    return 0;
}

/* epoll_pwait2 takes a timespec timeout; sub-ms timeouts round up. */
static int test_epoll_pwait2(void)
{
    int p[2];
    int ep = epoll_create1(0);
    if (ep < 0 || pipe(p) < 0)
        return fail("setup", -1);
    struct epoll_event ev = { .events = EPOLLIN };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) != 0)
        return fail("pwait2 ADD", errno);
    struct epoll_event out;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 40000000 };

    uint64_t t0 = now_ms();
    long r = syscall(SYS_epoll_pwait2, ep, &out, 1, &ts, NULL, 0);
    uint64_t el = now_ms() - t0;
    if (r != 0)
        return fail("pwait2 40ms result", r);
    if (el < 20 || el > 3000)
        return fail("pwait2 40ms elapsed", (long)el);

    /* 500us must not be treated as a zero timeout. */
    ts.tv_nsec = 500000;
    t0 = now_ms();
    r = syscall(SYS_epoll_pwait2, ep, &out, 1, &ts, NULL, 0);
    el = now_ms() - t0;
    if (r != 0)
        return fail("pwait2 500us result", r);
    if (el > 1000)
        return fail("pwait2 500us overshoot", (long)el);

    /* Zero timeout is a pure poll. */
    ts.tv_nsec = 0;
    t0 = now_ms();
    r = syscall(SYS_epoll_pwait2, ep, &out, 1, &ts, NULL, 0);
    if (r != 0 || now_ms() - t0 > 200)
        return fail("pwait2 zero timeout", r);

    /* Bad timespec is EINVAL. */
    ts.tv_nsec = 1000000000;
    r = syscall(SYS_epoll_pwait2, ep, &out, 1, &ts, NULL, 0);
    if (r != -1 || errno != EINVAL)
        return fail("pwait2 bad nsec", r);

    /* Ready fd reports immediately regardless of timeout. */
    if (write(p[1], "x", 1) != 1)
        return fail("pwait2 write", -1);
    ts.tv_sec = 5;
    ts.tv_nsec = 0;
    r = syscall(SYS_epoll_pwait2, ep, &out, 1, &ts, NULL, 0);
    if (r != 1 || !(out.events & EPOLLIN))
        return fail("pwait2 ready event", r);

    close(ep);
    close(p[0]);
    close(p[1]);
    return 0;
}

/* eventfd counter semantics: initial value, coalescing reads, semaphore
 * mode decrementing by 1, overflow and empty reads in nonblocking mode. */
static int test_eventfd_edges(void)
{
    uint64_t v;
    int fd = eventfd(0, EFD_NONBLOCK);
    if (fd < 0)
        return fail("eventfd create", -1);
    if (read(fd, &v, sizeof(v)) != -1 || errno != EAGAIN)
        return fail("eventfd empty read", errno);
    v = 3;
    if (write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v))
        return fail("eventfd write", -1);
    v = 0;
    if (read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v) || v != 3)
        return fail("eventfd coalesced read", (long)v);
    if (read(fd, &v, sizeof(v)) != -1 || errno != EAGAIN)
        return fail("eventfd drained read", errno);
    close(fd);

    /* Initial value is honored. */
    fd = eventfd(5, EFD_NONBLOCK);
    if (fd < 0)
        return fail("eventfd initval", -1);
    v = 0;
    if (read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v) || v != 5)
        return fail("eventfd initial value", (long)v);
    close(fd);

    /* Semaphore mode decrements by one per read. */
    fd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    if (fd < 0)
        return fail("eventfd semaphore", -1);
    v = 3;
    if (write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v))
        return fail("eventfd sem write", -1);
    for (int i = 0; i < 3; i++) {
        v = 0;
        if (read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v) || v != 1)
            return fail("eventfd sem read", (long)v);
    }
    if (read(fd, &v, sizeof(v)) != -1 || errno != EAGAIN)
        return fail("eventfd sem drained", errno);
    close(fd);

    /* Writes that would overflow the counter fail with EAGAIN. */
    fd = eventfd(0, EFD_NONBLOCK);
    if (fd < 0)
        return fail("eventfd overflow create", -1);
    v = UINT64_MAX - 1;
    if (write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v))
        return fail("eventfd near-max write", -1);
    v = 1;
    if (write(fd, &v, sizeof(v)) != -1 || errno != EAGAIN)
        return fail("eventfd overflow write", errno);
    close(fd);
    return 0;
}

/* Exercise a cached empty set, a bounded level-triggered result, a
 * transition to the oneshot path, and closed registrations. */
static int test_epoll_level_notifications(void)
{
    enum { COUNT = 8 };
    int ep = epoll_create1(0);
    if (ep < 0)
        return fail("notification epoll create", errno);
    int targets[COUNT];
    struct epoll_event result;
    for (int i = 0; i < COUNT; i++) {
        targets[i] = eventfd(0, EFD_NONBLOCK);
        struct epoll_event interest = {.events = EPOLLIN, .data.u64 = i};
        if (targets[i] < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, targets[i], &interest) < 0)
            return fail("notification epoll add", i);
    }
    if (epoll_wait(ep, &result, 1, 0) != 0)
        return fail("notification empty set", errno);

    for (int i = 0; i < COUNT; i++)
        if (eventfd_write(targets[i], 1) != 0)
            return fail("notification eventfd write", i);
    unsigned seen = 0;
    for (int i = 0; i < COUNT; i++) {
        if (epoll_wait(ep, &result, 1, 0) != 1 ||
            result.events != EPOLLIN || result.data.u64 >= COUNT)
            return fail("notification level delivery", i);
        seen |= 1U << result.data.u64;
    }
    if (seen != (1U << COUNT) - 1)
        return fail("notification level rotation", seen);

    for (int i = 1; i < COUNT; i++)
        close(targets[i]);
    struct epoll_event oneshot = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = COUNT};
    if (epoll_ctl(ep, EPOLL_CTL_MOD, targets[0], &oneshot) < 0 ||
        epoll_wait(ep, &result, 1, 0) != 1 ||
        result.data.u64 != COUNT ||
        epoll_wait(ep, &result, 1, 0) != 0)
        return fail("notification oneshot rearm", errno);
    close(targets[0]);
    close(ep);
    return 0;
}

/* Paired guest microbenchmark for close-path watch lookup/pruning. All
 * creation and epoll_ctl setup is outside the timed region. Each watched
 * close drops the final descriptor slot for that registered eventfd. */
static int bench_epoll_final_close(void)
{
    enum { TARGETS = 256, SAMPLES = 5 };
    static const int watch_counts[] = { 0, 1, 64, 256 };
    int targets[TARGETS];
    struct timespec resolution;
    if (clock_getres(CLOCK_MONOTONIC, &resolution) != 0)
        return fail("close-bench clock_getres", errno);
    printf("EVENTPOLL_CLOSE_BENCH: clock_resolution_ns=%llu\n",
           (unsigned long long)resolution.tv_sec * 1000000000ULL +
               (unsigned long long)resolution.tv_nsec);
    for (size_t wi = 0; wi < sizeof(watch_counts) / sizeof(watch_counts[0]); wi++) {
        int watched = watch_counts[wi];
        uint64_t sample_ns[SAMPLES];
        for (int sample = 0; sample < SAMPLES; sample++) {
            int ep = epoll_create1(0);
            if (ep < 0)
                return fail("close-bench epoll", errno);
            for (int i = 0; i < TARGETS; i++) {
                int fd = eventfd(0, EFD_NONBLOCK);
                if (fd < 0)
                    return fail("close-bench target eventfd", errno);
                if (i < watched) {
                    struct epoll_event ev = { .events = EPOLLIN,
                                              .data.u64 = 0x10000u + (uint64_t)i };
                    if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) != 0)
                        return fail("close-bench target ADD", errno);
                }
                targets[i] = fd;
            }
            uint64_t start = now_ns();
            for (int i = 0; i < TARGETS; i++) {
                if (close(targets[i]) != 0)
                    return fail("close-bench target close", errno);
            }
            sample_ns[sample] = now_ns() - start;
            close(ep);
        }
        uint64_t total = 0;
        for (int i = 0; i < SAMPLES; i++)
            total += sample_ns[i];
        printf("EVENTPOLL_CLOSE_BENCH: watches=%d closes=%d samples=%d mean_ns_per_close=%llu samples_ns=",
               watched, TARGETS, SAMPLES,
               (unsigned long long)(total / SAMPLES / TARGETS));
        for (int i = 0; i < SAMPLES; i++)
            printf("%s%llu", i ? "," : "",
                   (unsigned long long)sample_ns[i]);
        printf("\n");
    }
    printf("EVENTPOLL_CLOSE_BENCH: PASS\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--bench-close") == 0)
        return bench_epoll_final_close() == 0 ? 0 : 1;
    if (argc != 1) {
        printf("usage: poll_edge [--bench-close]\n");
        return 2;
    }
    struct {
        const char *name;
        int (*fn)(void);
    } tests[] = {
        { "raw_wait_abi", test_raw_wait_abi },
        { "pidfd_exit_wakeup", test_pidfd_exit_wakeup },
        { "pidfd_open_zombie", test_pidfd_open_zombie },
        { "poll_timeouts", test_poll_timeouts },
        { "poll_revents", test_poll_revents },
        { "poll_cross_page_results", test_poll_cross_page_results },
        { "select_semantics", test_select_semantics },
        { "ppoll_timeouts", test_ppoll_timeouts },
        { "epoll_validation", test_epoll_validation },
        { "epoll_nesting", test_epoll_nesting },
        { "epoll_dup", test_epoll_dup },
        { "epoll_et_lt", test_epoll_et_lt },
        { "epoll_oneshot", test_epoll_oneshot },
        { "epoll_oneshot_shared_wait", test_epoll_oneshot_shared_wait },
        { "epoll_mixed_timer", test_epoll_mixed_timer },
        { "epoll_cancel_readiness_race", test_epoll_cancel_readiness_race },
        { "epoll_final_close_reuse", test_epoll_final_close_reuse },
        { "epoll_hup_and_data", test_epoll_hup_and_data },
        { "epoll_pwait2", test_epoll_pwait2 },
        { "eventfd_edges", test_eventfd_edges },
        { "epoll_level_notifications", test_epoll_level_notifications },
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (tests[i].fn() < 0) {
            printf("POLL_EDGE: FAIL in %s\n", tests[i].name);
            return 1;
        }
        printf("POLL_EDGE: %s ok\n", tests[i].name);
    }
    printf("POLL_EDGE: PASS\n");
    return 0;
}
