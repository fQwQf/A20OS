#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "cpu-accounting: line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

static int64_t clock_ns(clockid_t clock)
{
    struct timespec ts;
    CHECK(clock_gettime(clock, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int64_t usage_us(const struct rusage *u)
{
    return ((int64_t)u->ru_utime.tv_sec + u->ru_stime.tv_sec) * 1000000 +
           u->ru_utime.tv_usec + u->ru_stime.tv_usec;
}

/* Bound a failed CPU clock by wall time. The loop does actual user work
 * between samples, so the scheduler can observe user-mode execution. */
static void work(void)
{
    int64_t end = clock_ns(CLOCK_MONOTONIC) + 4000000000LL;
    int64_t cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    while (clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu < 150000000) {
        for (volatile unsigned i = 0; i < 80000; ++i) {}
        CHECK(clock_ns(CLOCK_MONOTONIC) < end);
    }
}

static int ready[2], release[2];

static long status_field(const char *path, const char *key)
{
    FILE *file = fopen(path, "r");
    CHECK(file);
    char line[256];
    size_t length = strlen(key);
    while (fgets(line, sizeof(line), file)) {
        if (!strncmp(line, key, length) && line[length] == ':') {
            long value = strtol(line + length + 1, NULL, 10);
            CHECK(fclose(file) == 0);
            return value;
        }
    }
    CHECK(fclose(file) == 0);
    return -1;
}

static long stat_cpu(const char *path)
{
    FILE *file = fopen(path, "r");
    char line[1024];
    CHECK(file && fgets(line, sizeof(line), file) && fclose(file) == 0);
    char *fields = strrchr(line, ')');
    CHECK(fields);
    char *state = NULL, *field = strtok_r(fields + 1, " ", &state);
    for (int number = 3; number < 14 && field; ++number)
        field = strtok_r(NULL, " ", &state);
    CHECK(field);
    long user = strtol(field, NULL, 10);
    field = strtok_r(NULL, " ", &state);
    CHECK(field);
    return user + strtol(field, NULL, 10);
}

static void *worker(void *unused)
{
    (void)unused;
    char byte;
    CHECK(status_field("/proc/self/status", "Pid") == getpid());
    CHECK(status_field("/proc/thread-self/status", "Pid") == syscall(SYS_gettid));
    CHECK(status_field("/proc/thread-self/status", "Tgid") == getpid());
    work();
    CHECK(write(ready[1], "!", 1) == 1);
    CHECK(read(release[0], &byte, 1) == 1);
    return NULL;
}

static void touch_and_release(size_t bytes)
{
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0);
    volatile char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    for (size_t i = 0; i < bytes; i += (size_t)page)
        p[i] = 1;
    CHECK(munmap((void *)p, bytes) == 0);
}

/* Version zero of the Linux perf_event_attr wire format. */
static int task_clock_fd(pid_t pid)
{
    struct {
        uint32_t type, size;
        uint64_t config, sample_period, sample_type, read_format, flags;
        uint32_t wakeup_events, bp_type;
        uint64_t config1;
    } attr = { .type = 1, .size = 64, .config = 1, .read_format = 3, .flags = 1 };
    _Static_assert(sizeof(attr) == 64, "perf_event_attr version zero");
    return syscall(SYS_perf_event_open, &attr, pid, -1, -1, 0);
}

static void test_perf(void)
{
    uint64_t first[3], second[3];
    int fd = task_clock_fd(0);
    CHECK(fd >= 0);
    CHECK(ioctl(fd, _IO('$', 0), 0) == 0);
    work();
    CHECK(ioctl(fd, _IO('$', 1), 0) == 0);
    CHECK(read(fd, first, sizeof(first)) == sizeof(first));
    CHECK(first[0] >= 150000000 && first[1] > 0 && first[2] > 0);
    CHECK(read(fd, second, sizeof(second)) == sizeof(second));
    CHECK(memcmp(first, second, sizeof(first)) == 0);
    CHECK(ioctl(fd, _IO('$', 3), 0) == 0);
    CHECK(read(fd, second, sizeof(second)) == sizeof(second));
    CHECK(!second[0] && second[1] == first[1] && second[2] == first[2]);
    CHECK(close(fd) == 0);

    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char byte;
        CHECK(read(gate[0], &byte, 1) == 1);
        work();
        _exit(0);
    }
    fd = task_clock_fd(child);
    CHECK(fd >= 0);
    CHECK(ioctl(fd, _IO('$', 0), 0) == 0);
    CHECK(write(gate[1], "!", 1) == 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(read(fd, first, sizeof(first)) == sizeof(first));
    CHECK(first[0] >= 150000000);
    CHECK(read(fd, second, sizeof(second)) == sizeof(second));
    CHECK(memcmp(first, second, sizeof(first)) == 0);
    CHECK(close(fd) == 0 && close(gate[0]) == 0 && close(gate[1]) == 0);
    puts("cpu-accounting: perf enable, disable, reset and target exit passed");
}

static void *arm_group_timers(void *unused)
{
    (void)unused;
    struct itimerval periodic = { .it_interval = {0, 30000}, .it_value = {0, 60000} };
    CHECK(setitimer(ITIMER_VIRTUAL, &periodic, NULL) == 0);
    periodic.it_interval.tv_usec = 0;
    CHECK(setitimer(ITIMER_PROF, &periodic, NULL) == 0);
    return NULL;
}

static void test_group_timers(void)
{
    sigset_t set, original;
    sigemptyset(&set);
    sigaddset(&set, SIGPROF);
    sigaddset(&set, SIGVTALRM);
    CHECK(pthread_sigmask(SIG_BLOCK, &set, &original) == 0);
    pthread_t armer;
    CHECK(pthread_create(&armer, NULL, arm_group_timers, NULL) == 0);
    CHECK(pthread_join(armer, NULL) == 0);
    struct itimerval current;
    CHECK(getitimer(ITIMER_VIRTUAL, &current) == 0);
    CHECK(current.it_interval.tv_usec == 30000 && current.it_value.tv_usec > 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(getitimer(ITIMER_VIRTUAL, &current) == 0);
        CHECK(!current.it_value.tv_sec && !current.it_value.tv_usec);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    struct timespec pause = {0, 120000000}, zero = {0, 0};
    CHECK(nanosleep(&pause, NULL) == 0);
    CHECK(sigtimedwait(&set, NULL, &zero) == -1 && errno == EAGAIN);
    work();
    struct itimerval disarm = {0}, old;
    CHECK(setitimer(ITIMER_VIRTUAL, &disarm, &old) == 0);
    CHECK(old.it_interval.tv_usec == 30000 && old.it_value.tv_usec > 0);
    int first = sigtimedwait(&set, NULL, &zero);
    int second = sigtimedwait(&set, NULL, &zero);
    CHECK((first == SIGPROF && second == SIGVTALRM) ||
          (first == SIGVTALRM && second == SIGPROF));
    CHECK(getitimer(ITIMER_PROF, &current) == 0);
    CHECK(!current.it_value.tv_sec && !current.it_value.tv_usec);
    CHECK(pthread_sigmask(SIG_SETMASK, &original, NULL) == 0);
    puts("cpu-accounting: process CPU timers survive thread exit, reload and disarm");
}

#if defined(__aarch64__)
extern void *__vdsosym(const char *, const char *) __attribute__((weak));
static int64_t timespec_ns(struct timespec ts)
{
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void test_vdso(void)
{
    CHECK(__vdsosym != NULL);
    int (*fast)(clockid_t, struct timespec *) =
        __vdsosym("LINUX_2.6.39", "__kernel_clock_gettime");
    int (*gettv)(struct timeval *, void *) =
        __vdsosym("LINUX_2.6.39", "__kernel_gettimeofday");
    CHECK(fast && gettv);
    struct timespec start, sample, end;
    for (int i = 0; i < 1000; ++i) {
        clockid_t clock = i % 2 ? CLOCK_MONOTONIC : CLOCK_REALTIME;
        CHECK(syscall(SYS_clock_gettime, clock, &start) == 0);
        CHECK(fast(clock, &sample) == 0);
        CHECK(syscall(SYS_clock_gettime, clock, &end) == 0);
        CHECK(timespec_ns(start) <= timespec_ns(sample) && timespec_ns(sample) <= timespec_ns(end));
    }
    struct timeval tv;
    CHECK(syscall(SYS_clock_gettime, CLOCK_REALTIME, &start) == 0);
    CHECK(gettv(&tv, NULL) == 0);
    CHECK(syscall(SYS_clock_gettime, CLOCK_REALTIME, &end) == 0);
    int64_t us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    CHECK(timespec_ns(start) / 1000 <= us && us <= timespec_ns(end) / 1000);
    puts("cpu-accounting: AArch64 vDSO clock passed");
}
#endif

int main(int argc, char **argv)
{
    int guest = argc == 2 && !strcmp(argv[1], "--guest");
    CHECK(argc == 1 || guest);
    struct timespec pause = {0, 300000000}, res;
    int64_t before = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    CHECK(nanosleep(&pause, NULL) == 0);
    CHECK(clock_ns(CLOCK_THREAD_CPUTIME_ID) - before < 100000000);
    CHECK(clock_getres(CLOCK_THREAD_CPUTIME_ID, &res) == 0);
    CHECK(res.tv_sec == 0 && res.tv_nsec > 0);
    clockid_t process;
    CHECK(clock_getcpuclockid(getpid(), &process) == 0);
    CHECK(clock_getcpuclockid(200000000, &process) == ESRCH);
    CHECK(clock_getcpuclockid(0, &process) == 0);
    before = clock_ns(process);

    CHECK(pipe(ready) == 0 && pipe(release) == 0);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, worker, NULL) == 0);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    clockid_t thread;
    CHECK(pthread_getcpuclockid(t, &thread) == 0);
    CHECK(clock_ns(thread) >= 150000000);
    char leader_stat[96];
    snprintf(leader_stat, sizeof(leader_stat), "/proc/self/task/%d/stat", (int)getpid());
    CHECK(status_field("/proc/self/status", "Threads") == 2);
    CHECK(stat_cpu("/proc/self/stat") >= stat_cpu(leader_stat) + 5);
    int64_t live = clock_ns(process);
    CHECK(live >= before + 150000000);
    CHECK(write(release[1], "!", 1) == 1 && pthread_join(t, NULL) == 0);
    CHECK(nanosleep(&pause, NULL) == 0);
    CHECK(clock_ns(CLOCK_PROCESS_CPUTIME_ID) >= live);
    struct rusage self, single;
    CHECK(getrusage(RUSAGE_SELF, &self) == 0);
    CHECK(getrusage(RUSAGE_THREAD, &single) == 0);
    CHECK(usage_us(&self) >= usage_us(&single) + 50000);
    struct tms times_before, times_after;
    CHECK(times(&times_before) != (clock_t)-1);
    CHECK(times_before.tms_utime + times_before.tms_stime >= 5);
    puts("cpu-accounting: sleep, live worker and retired worker passed");

    touch_and_release(4 * 1024 * 1024);
    CHECK(getrusage(RUSAGE_SELF, &self) == 0 && self.ru_maxrss >= 4096);
    CHECK(status_field("/proc/self/status", "VmHWM") >= 4096);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        if (!grandchild) {
            touch_and_release(8 * 1024 * 1024);
            work();
            _exit(0);
        }
        int status;
        CHECK(waitpid(grandchild, &status, 0) == grandchild && status == 0);
        _exit(0);
    }

    struct rusage initial, peek, reaped, accumulated;
    CHECK(getrusage(RUSAGE_CHILDREN, &initial) == 0);
    siginfo_t info;
    CHECK(syscall(SYS_waitid, P_PID, child, &info, WEXITED | WNOWAIT, &peek) == 0);
    CHECK(info.si_pid == child && info.si_status == 0 && usage_us(&peek) >= 50000);
    CHECK(getrusage(RUSAGE_CHILDREN, &accumulated) == 0);
    CHECK(usage_us(&initial) == usage_us(&accumulated));
    int status;
    CHECK(wait4(child, &status, 0, &reaped) == child && status == 0);
    CHECK(usage_us(&peek) == usage_us(&reaped));
    CHECK(peek.ru_maxrss >= 8192 && reaped.ru_maxrss == peek.ru_maxrss);
    CHECK(getrusage(RUSAGE_CHILDREN, &accumulated) == 0);
    CHECK(accumulated.ru_maxrss >= reaped.ru_maxrss);
    /* Each timeval rounds separately when the kernel exports microseconds. */
    CHECK(llabs(usage_us(&accumulated) - usage_us(&initial) - usage_us(&reaped)) <= 2);
    CHECK(times(&times_after) != (clock_t)-1);
    CHECK(times_after.tms_cutime + times_after.tms_cstime >
          times_before.tms_cutime + times_before.tms_cstime);
    puts("cpu-accounting: waitid, wait4, descendant peak RSS and times passed");
    test_group_timers();
    if (guest) {
        test_perf();
#if defined(__aarch64__)
        test_vdso();
#endif
    }
    return 0;
}
