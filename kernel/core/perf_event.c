#include "core/perf_event.h"

#include "core/errno.h"
#include "core/fcntl.h"
#include "core/lock.h"
#include "core/perf.h"
#include "core/poll.h"
#include "core/refcount.h"
#include "core/string.h"
#include "core/timer.h"
#include "fs/anonfd.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

/*
 * A20OS software perf-event objects — ABI-agnostic core module.
 *
 * The Linux perf_event_open(2) surface decodes its wire attributes onto
 * perf_event_create_fd()/the returned event fd below.
 *
 * PERF_TYPE_SOFTWARE events are sourced from per-task counters maintained by
 * the fault handler and scheduler plus monotonic time.  Hardware/PMC events
 * (PERF_TYPE_HARDWARE, HW_CACHE, RAW, BREAKPOINT, ...) are refused with
 * -EINVAL because the kernel has no PMU driver; that is the honest boundary
 * rather than faking counts.  The mmap() ring buffer is not provided
 * (read(2) is the counter interface); group leader semantics are not
 * supported (group_fd must be -1).
 *
 * read_format supports PERF_FORMAT_TOTAL_TIME_ENABLED/RUNNING/ID/LOST.
 * time values are reported in nanoseconds.  TASK_CLOCK and the page-fault
 * events freeze at their last observed value once the target task exits.
 */

typedef struct a20_perf_event {
    spinlock_t lock;
    refcount_t refcount;
    uint64_t config;
    uint64_t read_format;
    uint64_t id;
    task_t *target;       /* pinned for the lifetime of the event */
    int cpu;
    int disabled;
    uint64_t sample_period;
    uint64_t base_count;
    uint64_t base_enabled;
    uint64_t enabled_start;
    uint64_t count_start;
} a20_perf_event_t;

static uint64_t g_perf_next_id = 1;

static int perf_clock_event(const a20_perf_event_t *ev)
{
    return ev->config == PERF_COUNT_SW_TASK_CLOCK || ev->config == PERF_COUNT_SW_CPU_CLOCK;
}

static uint64_t perf_source_value(a20_perf_event_t *ev)
{
    task_t *t = ev->target;
    switch (ev->config) {
    case PERF_COUNT_SW_CPU_CLOCK:
    case PERF_COUNT_SW_TASK_CLOCK:
        if (t)
            return proc_thread_runtime(t);
        return timer_get_ticks();
    case PERF_COUNT_SW_PAGE_FAULTS:
        return __atomic_load_n(t ? &t->perf_page_faults : &g_perf_sw_page_faults,
                               __ATOMIC_RELAXED);
    case PERF_COUNT_SW_PAGE_FAULTS_MAJ:
        return __atomic_load_n(t ? &t->perf_page_faults_maj : &g_perf_sw_page_faults_maj,
                               __ATOMIC_RELAXED);
    case PERF_COUNT_SW_PAGE_FAULTS_MIN: {
        uint64_t major = __atomic_load_n(t ? &t->perf_page_faults_maj : &g_perf_sw_page_faults_maj,
                                         __ATOMIC_RELAXED);
        uint64_t total = __atomic_load_n(t ? &t->perf_page_faults : &g_perf_sw_page_faults,
                                         __ATOMIC_RELAXED);
        return total >= major ? total - major : 0;
    }
    case PERF_COUNT_SW_CONTEXT_SWITCHES:
        return __atomic_load_n(t ? &t->perf_switches : &g_perf_sw_context_switches,
                               __ATOMIC_RELAXED);
    default:
        return 0;
    }
}

static uint64_t perf_ticks_to_ns(uint64_t ticks)
{
    uint64_t hz = TICKS_PER_SEC;
    return ticks / hz * 1000000000ULL + ticks % hz * 1000000000ULL / hz;
}

static uint64_t perf_context_time(a20_perf_event_t *ev, uint64_t source)
{
    if (perf_clock_event(ev))
        return source;
    return ev->target ? proc_thread_runtime(ev->target) : timer_get_ticks();
}

/* Accumulators stay in source units across enable/disable. Conversion is
 * done only when exporting a read, including the two timing fields. */
static void perf_event_update(a20_perf_event_t *ev)
{
    if (ev->disabled)
        return;
    uint64_t src = perf_source_value(ev);
    uint64_t now = perf_context_time(ev, src);
    uint64_t dt = now >= ev->enabled_start ? now - ev->enabled_start : 0;
    uint64_t delta = src >= ev->count_start ? src - ev->count_start : 0;
    ev->base_count += delta;
    ev->base_enabled += dt;
    ev->enabled_start = now;
    ev->count_start = src;
}

static void perf_event_enable(a20_perf_event_t *ev)
{
    if (ev->disabled) {
        ev->count_start = perf_source_value(ev);
        ev->enabled_start = perf_context_time(ev, ev->count_start);
        ev->disabled = 0;
    }
}

static int perf_event_read(vfile_t *vf, char *buf, size_t count)
{
    a20_perf_event_t *ev = vf ? vf->priv : NULL;
    if (!ev)
        return -EBADF;

    uint64_t vals[5];
    unsigned n = 0;
    uint64_t c, en;
    uint64_t flags = spin_lock_irqsave(&ev->lock);
    perf_event_update(ev);
    c = ev->base_count;
    en = ev->base_enabled;
    spin_unlock_irqrestore(&ev->lock, flags);
    vals[n++] = perf_clock_event(ev) ? perf_ticks_to_ns(c) : c;
    if (ev->read_format & PERF_FORMAT_TOTAL_TIME_ENABLED)
        vals[n++] = perf_ticks_to_ns(en);
    if (ev->read_format & PERF_FORMAT_TOTAL_TIME_RUNNING)
        vals[n++] = perf_ticks_to_ns(en); /* Software events are never multiplexed. */
    if (ev->read_format & PERF_FORMAT_ID)
        vals[n++] = ev->id;
    if (ev->read_format & PERF_FORMAT_LOST)
        vals[n++] = 0;
    if (count < n * sizeof(uint64_t))
        return -EINVAL;
    /* The read op receives a kernel-mapped buffer (read_into_user). */
    memcpy(buf, vals, n * sizeof(uint64_t));
    return (int)(n * sizeof(uint64_t));
}

static int perf_event_poll(vfile_t *vf, short events)
{
    (void)vf;
    short revents = 0;
    /* read(2) never blocks for a perf event (the counter is always
     * readable), so POLLIN is always ready. */
    if (events & POLLIN)
        revents |= POLLIN;
    if (events & POLLOUT)
        revents |= POLLOUT;
    return revents;
}

static int perf_event_close(vfile_t *vf)
{
    a20_perf_event_t *ev = vf ? vf->priv : NULL;
    if (ev) {
        vf->priv = NULL;
        if (refcount_dec_and_test(&ev->refcount)) {
            proc_put(ev->target);
            kfree(ev);
        }
    }
    return 0;
}

static int perf_event_ioctl(vfile_t *vf, unsigned long req, void *arg)
{
    a20_perf_event_t *ev = vf ? vf->priv : NULL;
    if (!ev)
        return -EBADF;

    uint64_t flags;
    switch (req & 0xffffffffUL) {
    case PERF_EVENT_IOC_ENABLE:
        flags = spin_lock_irqsave(&ev->lock);
        perf_event_enable(ev);
        spin_unlock_irqrestore(&ev->lock, flags);
        return 0;
    case PERF_EVENT_IOC_DISABLE:
        flags = spin_lock_irqsave(&ev->lock);
        perf_event_update(ev);
        ev->disabled = 1;
        spin_unlock_irqrestore(&ev->lock, flags);
        return 0;
    case PERF_EVENT_IOC_REFRESH: {
        int val = 0;
        if (arg && copy_from_user(&val, arg, sizeof(val)) < 0)
            return -EFAULT;
        flags = spin_lock_irqsave(&ev->lock);
        perf_event_enable(ev);
        spin_unlock_irqrestore(&ev->lock, flags);
        (void)val;
        return 0;
    }
    case PERF_EVENT_IOC_RESET:
        flags = spin_lock_irqsave(&ev->lock);
        perf_event_update(ev);
        ev->base_count = 0;
        spin_unlock_irqrestore(&ev->lock, flags);
        return 0;
    case PERF_EVENT_IOC_PERIOD: {
        uint64_t period = 0;
        if (copy_from_user(&period, arg, sizeof(period)) < 0)
            return -EFAULT;
        flags = spin_lock_irqsave(&ev->lock);
        ev->sample_period = period;
        spin_unlock_irqrestore(&ev->lock, flags);
        return 0;
    }
    case PERF_EVENT_IOC_SET_OUTPUT:
        /* Redirecting samples into another perf event's ring needs the mmap
         * ring buffer this implementation does not have; there is no buffer
         * to hand the output to, so the redirect is refused instead of being
         * accepted and dropped. */
        return -EOPNOTSUPP;
    case PERF_EVENT_IOC_ID: {
        if (!arg)
            return -EFAULT;
        return copy_to_user(arg, &ev->id, sizeof(ev->id)) < 0 ? -EFAULT : 0;
    }
    default:
        return -EINVAL;
    }
}

static vfile_ops_t g_perf_event_ops = {
    .read = perf_event_read,
    .poll = perf_event_poll,
    .ioctl = perf_event_ioctl,
    .close = perf_event_close,
};

int perf_event_config_supported(uint64_t config)
{
    switch (config) {
    case PERF_COUNT_SW_CPU_CLOCK:
    case PERF_COUNT_SW_TASK_CLOCK:
    case PERF_COUNT_SW_PAGE_FAULTS:
    case PERF_COUNT_SW_CONTEXT_SWITCHES:
    case PERF_COUNT_SW_CPU_MIGRATIONS:
    case PERF_COUNT_SW_PAGE_FAULTS_MIN:
    case PERF_COUNT_SW_PAGE_FAULTS_MAJ:
    case PERF_COUNT_SW_ALIGNMENT_FAULTS:
    case PERF_COUNT_SW_EMULATION_FAULTS:
    case PERF_COUNT_SW_DUMMY:
    case PERF_COUNT_SW_BPF_OUTPUT:
    case PERF_COUNT_SW_CGROUP_SWITCHES:
        return 1;
    default:
        return 0;
    }
}

int perf_event_create_fd(uint64_t config, uint64_t read_format, task_t *target,
                         int cpu, uint64_t sample_period, int disabled,
                         int cloexec)
{
    a20_perf_event_t *ev = kmalloc(sizeof(*ev));
    if (!ev)
        return -ENOMEM;
    memset(ev, 0, sizeof(*ev));
    spin_init(&ev->lock);
    refcount_set(&ev->refcount, 1);
    ev->config = config;
    ev->read_format = read_format;
    ev->target = proc_get(target);
    ev->cpu = cpu;
    ev->sample_period = sample_period;
    ev->id = __atomic_fetch_add(&g_perf_next_id, 1, __ATOMIC_RELAXED);
    if (ev->id == 0)
        ev->id = __atomic_fetch_add(&g_perf_next_id, 1, __ATOMIC_RELAXED);

    ev->disabled = 1;
    if (!disabled)
        perf_event_enable(ev);

    vfile_t *vf = vfile_alloc();
    if (!vf) {
        proc_put(ev->target);
        kfree(ev);
        return -ENOMEM;
    }
    vf->flags = O_RDWR;
    refcount_set(&vf->ref_count, 1);
    vf->ops = &g_perf_event_ops;
    vf->priv = ev;
    return anonfd_install_vfile(vf, cloexec ? O_CLOEXEC : 0);
}
