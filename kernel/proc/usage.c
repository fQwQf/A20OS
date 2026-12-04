#include "core/timer.h"
#include "proc/proc_internal.h"
#include "proc/tasklist.h"
#include "mm/vm.h"

void proc_usage_add(proc_usage_t *sum, const proc_usage_t *part)
{
    sum->runtime += part->runtime;
    sum->user += part->user;
    sum->system += part->system;
    if (sum->max_rss_pages < part->max_rss_pages)
        sum->max_rss_pages = part->max_rss_pages;
    sum->minor_faults += part->minor_faults;
    sum->major_faults += part->major_faults;
    sum->read_bytes += part->read_bytes;
    sum->write_bytes += part->write_bytes;
    sum->voluntary += part->voluntary;
    sum->involuntary += part->involuntary;
}

static uint64_t thread_runtime_locked(task_t *t)
{
    uint64_t runtime = t->cpu_runtime;
    if (t->cpu_run_start) {
        uint64_t now = timer_get_ticks();
        if (now >= t->cpu_run_start)
            runtime += now - t->cpu_run_start;
    }
    return runtime;
}

uint64_t proc_thread_runtime(task_t *t)
{
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    uint64_t runtime = thread_runtime_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);
    return runtime;
}

void proc_thread_usage(task_t *t, proc_usage_t *out)
{
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    out->runtime = thread_runtime_locked(t);
    size_t peak = mm_peak_rss(t->mm);
    out->max_rss_pages = peak > t->saved_peak_rss ? peak : t->saved_peak_rss;
    spin_unlock_irqrestore(&t->park_lock, flags);
    out->user = __atomic_load_n(&t->utime_ticks, __ATOMIC_RELAXED);
    out->system = __atomic_load_n(&t->stime_ticks, __ATOMIC_RELAXED);
    out->major_faults = __atomic_load_n(&t->perf_page_faults_maj, __ATOMIC_RELAXED);
    uint64_t faults = __atomic_load_n(&t->perf_page_faults, __ATOMIC_RELAXED);
    out->minor_faults = faults > out->major_faults ? faults - out->major_faults : 0;
    out->read_bytes = __atomic_load_n(&t->io_read_bytes, __ATOMIC_RELAXED);
    out->write_bytes = __atomic_load_n(&t->io_write_bytes, __ATOMIC_RELAXED);
    out->voluntary = __atomic_load_n(&t->perf_switches_vol, __ATOMIC_RELAXED);
    out->involuntary = __atomic_load_n(&t->perf_switches_invol, __ATOMIC_RELAXED);
}

/* Called exactly once for each linked member, before its list slot is cleared. */
void a20_tl_retire_usage(task_t *member)
{
    proc_usage_t usage;
    proc_thread_usage(member, &usage);
    proc_usage_add(&member->tg_leader->retired_usage, &usage);
}

static unsigned collect_usage_locked(task_t *t, int thread_only, proc_usage_t *self,
                                     proc_usage_t *children)
{
    task_t *leader = t->tg_leader ? t->tg_leader : t;
    if (children)
        *children = leader->children_usage;
    unsigned threads = 0;
    if (!self)
        return 0;
    if (thread_only)
        proc_thread_usage(t, self);
    else
        *self = leader->retired_usage;
    for (task_t *m = leader; m; m = m->tg_next) {
        threads++;
        if (!thread_only) {
            proc_usage_t member;
            proc_thread_usage(m, &member);
            proc_usage_add(self, &member);
        }
    }
    return threads;
}

void proc_group_usage_locked(task_t *t, proc_usage_t *self, proc_usage_t *children)
{
    collect_usage_locked(t, 0, self, children);
}

unsigned proc_task_usage(task_t *t, int thread_only, proc_usage_t *self, proc_usage_t *children)
{
    uint64_t flags = spin_lock_irqsave(&tasklist_lock);
    unsigned threads = collect_usage_locked(t, thread_only, self, children);
    spin_unlock_irqrestore(&tasklist_lock, flags);
    return threads;
}

void proc_group_usage(task_t *t, proc_usage_t *self, proc_usage_t *children)
{
    proc_task_usage(t, 0, self, children);
}
