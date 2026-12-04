#include "syscall_impl.h"
#include "proc/proc_internal.h"
#include "proc/userns.h"

#include "sleep_abi.h"

#define LINUX_USER_HZ 100ULL

static uint64_t linux_ticks_to_clock_t(uint64_t ticks)
{
    uint64_t hz = TICKS_PER_SEC;
    return (ticks / hz) * LINUX_USER_HZ + (ticks % hz) * LINUX_USER_HZ / hz;
}

enum {
    CLOCK_REALTIME_ID = 0,
    CLOCK_MONOTONIC_ID = 1,
    CLOCK_PROCESS_CPUTIME_ID = 2,
    CLOCK_THREAD_CPUTIME_ID = 3,
    CLOCK_MONOTONIC_RAW_ID = 4,
    CLOCK_REALTIME_COARSE_ID = 5,
    CLOCK_MONOTONIC_COARSE_ID = 6,
    CLOCK_BOOTTIME_ID = 7,
    CLOCK_REALTIME_ALARM_ID = 8,
    CLOCK_BOOTTIME_ALARM_ID = 9,
    CLOCK_TAI_ID = 11,
};

static int clock_is_realtime(int clk) {
    switch (clk) {
    case CLOCK_REALTIME_ID:
    case CLOCK_REALTIME_COARSE_ID:
    case CLOCK_REALTIME_ALARM_ID:
    case CLOCK_TAI_ID:
        return 1;
    default:
        return 0;
    }
}

static int clock_is_monotonic(int clk) {
    switch (clk) {
    case CLOCK_MONOTONIC_ID:
    case CLOCK_MONOTONIC_RAW_ID:
    case CLOCK_MONOTONIC_COARSE_ID:
    case CLOCK_BOOTTIME_ID:
    case CLOCK_BOOTTIME_ALARM_ID:
        return 1;
    default:
        return 0;
    }
}

int64_t sys_clock_settime(int clk, void *tp) {
    int64_t ts[2];
    if (clk != CLOCK_REALTIME_ID) return -EINVAL;
    if (!userns_capable(proc_current(), userns_init_ns(), CAP_SYS_TIME))
        return -EPERM;
    if (!tp) return -EFAULT;
    if (copy_from_user(ts, tp, sizeof(ts)) < 0) return -EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) return -EINVAL;
    return timekeeping_set_realtime((uint64_t)ts[0], (uint64_t)ts[1]);
}

/* Linux encodes process/thread clocks as (~pid << 3) | scope | kind.
 * The two POSIX constants refer to the calling task's scheduler clock. */
static int cpu_clock_read(int clk, int resolution, uint64_t ts[2])
{
    enum { CPU_PROF, CPU_VIRT, CPU_SCHED };
    int kind = clk < 0 ? ((unsigned)clk & 3) : CPU_SCHED;
    int thread = clk < 0 ? ((unsigned)clk & 4) : clk == CLOCK_THREAD_CPUTIME_ID;
    int pid = clk < 0 ? (~(unsigned)clk >> 3) : 0;
    task_t *current = proc_current();
    if (kind > CPU_SCHED || !current)
        return -EINVAL;
    task_t *target = pid ? proc_find_get_user(pid) : current;
    if (!target)
        return -EINVAL;
    int rc = 0;
    uint64_t hz = kind == CPU_SCHED ? TICKS_PER_SEC : PROC_ACCOUNT_HZ;
    if ((thread && proc_task_tgid(target) != proc_task_tgid(current)) ||
        (!thread && pid && target->pid != proc_task_tgid(target) &&
         (target != current || resolution))) {
        rc = -EINVAL;
    } else if (resolution) {
        ts[0] = 1 / hz;
        ts[1] = hz == 1 ? 0 : (1000000000ULL + hz - 1) / hz;
    } else {
        uint64_t ticks;
        if (thread && kind == CPU_SCHED)
            ticks = proc_thread_runtime(target);
        else {
            proc_usage_t usage;
            if (thread)
                proc_thread_usage(target, &usage);
            else
                proc_group_usage(target, &usage, NULL);
            ticks = kind == CPU_SCHED ? usage.runtime : usage.user;
            if (kind == CPU_PROF)
                ticks += usage.system;
        }
        ts[0] = ticks / hz;
        ts[1] = ticks % hz * 1000000000ULL / hz;
    }
    if (pid)
        proc_put(target);
    return rc;
}

static int read_clock(int clk, int resolution, uint64_t ts[2])
{
    if (clk == CLOCK_PROCESS_CPUTIME_ID || clk == CLOCK_THREAD_CPUTIME_ID || clk < 0)
        return cpu_clock_read(clk, resolution, ts);
    if (!clock_is_realtime(clk) && !clock_is_monotonic(clk))
        return -EINVAL;
    if (resolution) {
        ts[0] = 0;
        ts[1] = (1000000000ULL + TICKS_PER_SEC - 1) / TICKS_PER_SEC;
    } else if (clock_is_realtime(clk))
        timekeeping_get_realtime(ts);
    else
        timekeeping_get_monotonic(ts);
    return 0;
}

static int64_t clock_read_user(int clk, void *tp, int time32, int resolution)
{
    if (!tp && !resolution) return -EFAULT;
    uint64_t ts[2];
    int rc = read_clock(clk, resolution, ts);
    if (rc || !tp) return rc;
    return linux_sleep_write_timespec(tp, time32, ts);
}

int64_t sys_clock_gettime(int clk, void *tp) {
    return clock_read_user(clk, tp, 0, 0);
}

int64_t sys_clock_gettime32(int clk, void *tp) {
    return clock_read_user(clk, tp, 1, 0);
}

int64_t sys_clock_getres_abi(int clk, void *tp, int time32) {
    return clock_read_user(clk, tp, time32, 1);
}

int64_t sys_gettimeofday(void *tv, void *tz) {
    if (tv) {
        uint64_t t[2];
        uint64_t ts[2];
        timekeeping_get_realtime(ts);
        t[0] = ts[0];
        t[1] = ts[1] / 1000ULL;
        if (copy_to_user(tv, t, sizeof(t)) < 0) return -EFAULT;
    }
    if (tz) {
        int timezone[2] = {0, 0};
        if (copy_to_user(tz, timezone, sizeof(timezone)) < 0)
            return -EFAULT;
    }
    return 0;
}

int64_t sys_settimeofday(void *tv, void *tz) {
    int64_t t[2];
    (void)tz;
    if (!userns_capable(proc_current(), userns_init_ns(), CAP_SYS_TIME))
        return -EPERM;
    if (!tv) return -EINVAL;
    if (copy_from_user(t, tv, sizeof(t)) < 0) return -EFAULT;
    if (t[0] < 0 || t[1] < 0 || t[1] >= 1000000LL) return -EINVAL;
    return timekeeping_set_realtime(t[0], t[1] * 1000ULL);
}

int64_t sys_times(void *buf) {
    task_t *t = proc_current();
    if (t && buf) {
        proc_usage_t self, children;
        proc_group_usage(t, &self, &children);
        _Static_assert(PROC_ACCOUNT_HZ == LINUX_USER_HZ, "tms is in USER_HZ units");
        long tm[4] = {(long)self.user, (long)self.system,
                      (long)children.user, (long)children.system};
        if (copy_to_user(buf, tm, sizeof(tm)) < 0) return -EFAULT;
    }
    return (int64_t)linux_ticks_to_clock_t(timer_get_ticks());
}

int64_t sys_time(long *tloc) {
    uint64_t ts[2];
    uint64_t t;
    timekeeping_get_realtime(ts);
    t = ts[0];
    if (tloc) {
        long tl = (long)t;
        if (copy_to_user(tloc, &tl, sizeof(long)) < 0) return -EFAULT;
    }
    return (int64_t)t;
}
