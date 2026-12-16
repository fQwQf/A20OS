#include "proc/proc_internal.h"
#include "proc/debug.h"
#include "proc/signal.h"
#include "core/cpu.h"
#include "core/panic.h"
#include "core/preempt.h"
#include "core/smp.h"
#include "core/sync.h"
#include "core/timer.h"
#include "cg/cgroup.h"
#include "cg/cgroup_impl.h"
#include "cluster/ssi.h"

#define DL_BW_MAX 950U   /* 95% of one CPU, in 1/1024 units */

#ifdef CONFIG_MCU
#define SCHED_REAP_BATCH 8
#else
#define SCHED_REAP_BATCH 32
#endif

unsigned sched_zombies_pending;

static uint64_t sched_ticks_to_ns(uint64_t ticks)
{
    return (ticks / TICKS_PER_SEC) * 1000000000ULL +
           ((ticks % TICKS_PER_SEC) * 1000000000ULL) / TICKS_PER_SEC;
}

static uint64_t sched_ns_to_ticks(uint64_t ns)
{
    if (!ns)
        return 0;
    uint64_t ticks = (ns / 1000000000ULL) * TICKS_PER_SEC;
    uint64_t rem = (ns % 1000000000ULL) * TICKS_PER_SEC;
    ticks += (rem + 999999999ULL) / 1000000000ULL;
    return ticks ? ticks : 1;
}

static int sched_policy_valid(int policy)
{
    return policy == SCHED_NORMAL || policy == SCHED_FIFO ||
           policy == SCHED_RR || policy == SCHED_BATCH ||
           policy == SCHED_IDLE || policy == SCHED_DEADLINE;
}

static int sched_policy_rt_value(int policy)
{
    return policy == SCHED_FIFO || policy == SCHED_RR;
}

#ifdef CONFIG_MCU
static int sched_policy_dl_value(int policy)
{
    (void)policy;
    return 0;
}

static int sched_task_dl(const task_t *t)
{
    (void)t;
    return 0;
}
#else
static int sched_policy_dl_value(int policy)
{
    return policy == SCHED_DEADLINE;
}

static int sched_task_dl(const task_t *t)
{
    return t && sched_policy_dl_value(t->sched_policy);
}
#endif

static int sched_nice_value(task_t *t)
{
    if (!sched_policy_rt_value(t->sched_policy))
        return t->priority;
    for (int nice = -20; nice <= 19; nice++) {
        if (sched_weight_for_nice(nice) == t->cfs_weight)
            return nice;
    }
    return 0;
}

static int sched_task_linked_locked(task_t *target)
{
    return target && target->state != PROC_UNUSED &&
           !__atomic_load_n(&target->destroy_started, __ATOMIC_ACQUIRE);
}

int proc_sched_priority_range(int policy, int *min, int *max)
{
    if (!sched_policy_valid(policy) || !min || !max)
        return -1;
    if (sched_policy_dl_value(policy)) {
        *min = 0;
        *max = 0;
        return 0;
    }
    *min = sched_policy_rt_value(policy) ? 1 : 0;
    *max = sched_policy_rt_value(policy) ? 99 : 0;
    return 0;
}

int proc_sched_get(task_t *t, proc_sched_config_t *out)
{
    if (!t || !out)
        return -1;
    uint64_t lock_flags = spin_lock_irqsave(&t->park_lock);
    if (!sched_task_linked_locked(t)) {
        spin_unlock_irqrestore(&t->park_lock, lock_flags);
        return -1;
    }
    out->fields = PROC_SCHED_POLICY | PROC_SCHED_PRIORITY |
                  PROC_SCHED_AFFINITY | PROC_SCHED_NICE;
    out->policy = t->sched_policy;
    out->priority = sched_policy_rt_value(t->sched_policy) ? t->priority : 0;
    out->nice = sched_nice_value(t);
    out->affinity = proc_sched_effective_affinity(t);
    out->reset_on_fork = t->sched_reset_on_fork;
    out->dl_runtime_ns = 0;
    out->dl_deadline_ns = 0;
    out->dl_period_ns = 0;
    if (sched_task_dl(t)) {
        out->fields |= PROC_SCHED_DL;
        out->dl_runtime_ns = sched_ticks_to_ns(t->dl_runtime);
        out->dl_deadline_ns = sched_ticks_to_ns(t->dl_deadline);
        out->dl_period_ns = sched_ticks_to_ns(t->dl_period);
        out->dl_overrun = t->dl_overrun;
    }
    spin_unlock_irqrestore(&t->park_lock, lock_flags);
    return 0;
}

typedef struct {
    int policy, priority, dl_policy, migrate_self;
    uint32_t affinity_eligible, dl_bw;
    uint64_t dl_runtime, dl_deadline, dl_period;
} sched_set_plan_t;

static int sched_set_validate_dl_locked(task_t *t, const proc_sched_config_t *config,
                                        sched_set_plan_t *plan)
{
    if (config->fields & PROC_SCHED_DL) {
        plan->dl_runtime = sched_ns_to_ticks(config->dl_runtime_ns);
        plan->dl_deadline = sched_ns_to_ticks(config->dl_deadline_ns);
        plan->dl_period = config->dl_period_ns ? sched_ns_to_ticks(config->dl_period_ns)
                                               : plan->dl_deadline;
    } else if (sched_task_dl(t)) {
        plan->dl_runtime = t->dl_runtime;
        plan->dl_deadline = t->dl_deadline;
        plan->dl_period = t->dl_period;
    } else {
        return -EINVAL;
    }
    if (!plan->dl_runtime || !plan->dl_deadline || !plan->dl_period ||
        plan->dl_runtime > plan->dl_deadline || plan->dl_deadline > plan->dl_period)
        return -EINVAL;
    plan->dl_bw = proc_sched_dl_bw_units(plan->dl_runtime, plan->dl_period);
    return (!plan->dl_bw || plan->dl_bw > DL_BW_MAX) ? -EINVAL : 0;
}

static int sched_set_check_caps_locked(task_t *t, const proc_sched_config_t *config,
                                       int policy, int priority)
{
    if ((config->fields & PROC_SCHED_POLICY) && t->sched_reset_on_fork &&
        !config->reset_on_fork && !proc_has_cap(proc_current(), CAP_SYS_NICE))
        return -EPERM;
    if ((config->fields & (PROC_SCHED_POLICY | PROC_SCHED_PRIORITY)) &&
        sched_policy_rt_value(policy) && !proc_has_cap(proc_current(), CAP_SYS_NICE)) {
        uint64_t ceiling = t->limits.rtprio;
        if (sched_policy_rt_value(t->sched_policy) && t->priority > 0 &&
            (uint64_t)t->priority > ceiling)
            ceiling = (uint64_t)t->priority;
        if (!ceiling || (uint64_t)priority > ceiling)
            return -EPERM;
    }
    return 0;
}

static int sched_set_validate_affinity_locked(task_t *t, const proc_sched_config_t *config,
                                              int self_can_migrate, sched_set_plan_t *plan)
{
    uint32_t eligible = config->affinity & smp_online_cpu_mask();
    if (t->cgroup)
        eligible &= ((cg_node_t *)t->cgroup)->res.cpuset.effective_cpus;
    if (!eligible) return -EINVAL;
    plan->affinity_eligible = eligible;
    unsigned owner = __atomic_load_n(&t->owner_cpu, __ATOMIC_RELAXED);
    if ((t->on_cpu || __atomic_load_n(&t->dispatching, __ATOMIC_RELAXED)) &&
        (owner >= 32 || !(eligible & (1U << owner)))) {
        if (!self_can_migrate || !t->on_cpu || t->state != PROC_RUNNING)
            return -EINVAL;
        plan->migrate_self = 1;
    }
    return 0;
}

static int sched_set_validate_locked(task_t *t, const proc_sched_config_t *config,
                                     int self_can_migrate, sched_set_plan_t *plan)
{
    if (!sched_task_linked_locked(t)) return -EINVAL;
    int policy = (config->fields & PROC_SCHED_POLICY) ? config->policy : t->sched_policy;
    int priority = (config->fields & PROC_SCHED_PRIORITY) ? config->priority
                   : (sched_policy_rt_value(policy) && sched_policy_rt_value(t->sched_policy)
                          ? t->priority : 0);
    int dl_policy = sched_policy_dl_value(policy);
    if (!sched_policy_valid(policy) ||
        (cluster_ssi_managed(t) && (sched_policy_rt_value(policy) || dl_policy)) ||
        (sched_policy_rt_value(policy) ? (priority < 1 || priority > 99) : priority != 0))
        return -EINVAL;
    if ((config->fields & PROC_SCHED_NICE) && (config->nice < -20 || config->nice > 19))
        return -EINVAL;
    if ((config->fields & PROC_SCHED_DL) && !dl_policy)
        return -EINVAL;
    *plan = (sched_set_plan_t){ .policy = policy, .priority = priority, .dl_policy = dl_policy };
    if (dl_policy) {
        int r = sched_set_validate_dl_locked(t, config, plan);
        if (r < 0) return r;
    }
    int cr = sched_set_check_caps_locked(t, config, policy, priority);
    if (cr < 0) return cr;
    return (config->fields & PROC_SCHED_AFFINITY)
               ? sched_set_validate_affinity_locked(t, config, self_can_migrate, plan)
               : 0;
}

static void sched_set_apply_policy_locked(task_t *t, const proc_sched_config_t *config,
                                          const sched_set_plan_t *plan, int old_dl,
                                          uint32_t old_bw, unsigned admit_cpu)
{
    int old_nice = sched_nice_value(t);
    int old_rt = sched_policy_rt_value(t->sched_policy);
    if (config->fields & PROC_SCHED_POLICY) {
        if (t->sched_policy != plan->policy)
            proc_sched_rr_policy_switch_locked(t, plan->policy);
        t->sched_policy = plan->policy;
        t->sched_reset_on_fork = config->reset_on_fork;
        if (sched_policy_rt_value(plan->policy)) t->sched_level = 0;
        else if (old_rt) t->priority = old_nice;
        if (plan->policy == SCHED_IDLE) t->cfs_weight = SCHED_EEVDF_NICE0_LOAD / 4;
        else if (plan->policy == SCHED_BATCH) t->cfs_weight = sched_weight_for_nice(t->priority + 5);
    }
    if (plan->dl_policy) {
        t->dl_runtime = plan->dl_runtime;
        t->dl_deadline = plan->dl_deadline;
        t->dl_period = plan->dl_period;
        t->dl_period_start = timer_get_ticks();
        t->dl_remaining = plan->dl_runtime;
        t->dl_next_release = t->dl_period_start + plan->dl_deadline;
        t->dl_throttled = 0; t->dl_admitted = 1; t->dl_overrun = 0;
        t->priority = 0; t->sched_level = 0;
        if (plan->dl_bw < old_bw)
            proc_sched_dl_uncharge(admit_cpu, old_bw - plan->dl_bw);
    } else if (old_dl) {
        t->dl_admitted = 0; t->dl_throttled = 0;
        t->dl_runtime = t->dl_deadline = t->dl_period = 0;
        t->dl_remaining = t->dl_period_start = t->dl_next_release = 0;
        proc_sched_dl_uncharge(admit_cpu, old_bw);
    }
    if (sched_policy_rt_value(plan->policy)) t->priority = plan->priority;
    if (config->fields & PROC_SCHED_NICE) {
        if (!sched_policy_rt_value(plan->policy)) t->priority = config->nice;
        t->cfs_weight = (plan->policy == SCHED_IDLE) ? SCHED_EEVDF_NICE0_LOAD / 4
                        : sched_weight_for_nice(config->nice + (plan->policy == SCHED_BATCH ? 5 : 0));
        if (!sched_policy_rt_value(plan->policy)) proc_sched_eevdf_reset_deadline(t);
    }
    if (config->fields & PROC_SCHED_AFFINITY) {
        t->cpus_allowed = config->affinity & SCHED_CPU_MASK_ALL;
        if (plan->migrate_self) t->affinity_migrate_pending = 1;
    }
}

static int sched_set_resolve_target_cpu_locked(task_t *t, const sched_set_plan_t *plan,
                                               int old_dl, unsigned *admit_cpu,
                                               int *dl_refund, uint32_t *dl_refund_bw,
                                               unsigned *target_out)
{
    unsigned target_cpu = t->cpu_id;
    if (!t->on_cpu && !__atomic_load_n(&t->dispatching, __ATOMIC_RELAXED)) {
        uint32_t eligible = proc_sched_effective_affinity(t);
        if (target_cpu >= 32 || !(eligible & (1U << target_cpu)))
            target_cpu = proc_sched_select_cpu_locked(t);
    }
    if (plan->dl_policy) {
        uint32_t eligible = proc_sched_effective_affinity(t);
        if (*admit_cpu < 32 && (eligible & (1U << *admit_cpu))) {
            target_cpu = *admit_cpu;
        } else if (target_cpu != *admit_cpu && !old_dl) {
            if (proc_sched_dl_admit(target_cpu, plan->dl_bw) < 0) {
                *dl_refund = 1; *dl_refund_bw = plan->dl_bw;
                return -EINVAL;
            }
            proc_sched_dl_uncharge(*admit_cpu, plan->dl_bw);
            *admit_cpu = target_cpu;
            *dl_refund = 0;
        }
    }
    *target_out = target_cpu;
    return 0;
}

static int sched_set_detach_and_check_locked(task_t *t, const proc_sched_config_t *config,
                                             const sched_set_plan_t *plan, int old_dl,
                                             int *ready_out)
{
    int ready = proc_sched_runq_detach_locked(t);
    if (old_dl && t->dl_throttled)
        proc_sched_dl_throttle_clear_locked(t);
    if ((config->fields & PROC_SCHED_AFFINITY) && t->dispatching &&
        (t->owner_cpu >= 32 || !(plan->affinity_eligible & (1U << t->owner_cpu))))
        return -EINVAL;
    *ready_out = ready;
    return 0;
}

static void sched_set_requeue_locked(task_t *t, int ready, unsigned old_cpu,
                                     unsigned target_cpu, int *queued_out,
                                     sched_preempt_hint_t *hint_out)
{
    if (ready) {
        proc_sched_set_task_cpu_locked(t, target_cpu);
        proc_runq_enqueue_locked(t);
        if (old_cpu != target_cpu)
            proc_sched_note_migration();
        proc_put(t);
    } else if (!t->on_cpu && !t->dispatching && !t->on_rq) {
        proc_sched_set_task_cpu_locked(t, target_cpu);
    }
    int queued = __atomic_load_n(&t->on_rq, __ATOMIC_RELAXED);
    *queued_out = queued;
    if (queued)
        proc_sched_capture_preempt_hint_locked(t, hint_out);
    proc_sched_assert_task_locked(t);
}

int proc_sched_set(task_t *t, const proc_sched_config_t *config)
{
    const uint32_t all_fields = PROC_SCHED_POLICY | PROC_SCHED_PRIORITY |
                                PROC_SCHED_AFFINITY | PROC_SCHED_NICE | PROC_SCHED_DL;
    if (!t || !config || (config->fields & ~all_fields))
        return -EINVAL;

    int self_can_migrate = t == proc_current() && t != proc_idle_task() &&
        arch_irqs_enabled() && !preempt_count() && !in_hardirq();
    int dl_refund = 0;
    uint32_t dl_refund_bw = 0;
    uint64_t lock_flags = spin_lock_irqsave(&t->park_lock);
    sched_set_plan_t plan;
    int vr = sched_set_validate_locked(t, config, self_can_migrate, &plan);
    if (vr < 0) {
        spin_unlock_irqrestore(&t->park_lock, lock_flags);
        return vr;
    }

    int old_dl = sched_task_dl(t);
    uint32_t old_bw = (old_dl && t->dl_admitted)
        ? proc_sched_dl_bw_units(t->dl_runtime, t->dl_period) : 0;
    unsigned admit_cpu = t->cpu_id < CONFIG_NR_CPUS ? t->cpu_id : cpu_current_id();
    if (plan.dl_policy && plan.dl_bw > old_bw) {
        uint32_t need = plan.dl_bw - old_bw;
        int ar = proc_sched_dl_admit(admit_cpu, need);
        if (ar < 0) {
            spin_unlock_irqrestore(&t->park_lock, lock_flags);
            return ar;
        }
        dl_refund = 1; dl_refund_bw = need;
    }

    int ready = 0;
    if (sched_set_detach_and_check_locked(t, config, &plan, old_dl, &ready) < 0)
        goto invalid;

    unsigned old_cpu = t->cpu_id;
    sched_set_apply_policy_locked(t, config, &plan, old_dl, old_bw, admit_cpu);

    unsigned target_cpu = t->cpu_id;
    if (sched_set_resolve_target_cpu_locked(t, &plan, old_dl, &admit_cpu,
                                            &dl_refund, &dl_refund_bw, &target_cpu) < 0)
        goto invalid;

    int queued = 0;
    sched_preempt_hint_t hint = {0};
    sched_set_requeue_locked(t, ready, old_cpu, target_cpu, &queued, &hint);
    spin_unlock_irqrestore(&t->park_lock, lock_flags);

    if (queued) {
        int priority_preempt = proc_sched_should_preempt_hint(target_cpu, t, &hint);
        if (target_cpu != cpu_current_id() || priority_preempt)
            proc_sched_request_cpu(target_cpu, priority_preempt);
    }
    if (plan.migrate_self) proc_yield();
    return 0;

invalid:
    if (dl_refund) proc_sched_dl_uncharge(admit_cpu, dl_refund_bw);
    spin_unlock_irqrestore(&t->park_lock, lock_flags);
    return -EINVAL;
}

/* ================================================================
 * RT priority inheritance
 * ================================================================ */

int proc_sched_rt_donate(task_t *t, int priority)
{
    if (!t)
        return -EINVAL;
    if (priority == 0) {
        task_t *donor = proc_current();
        if (!donor || !sched_policy_rt_value(donor->sched_policy) || donor->priority <= 0)
            return -EINVAL;
        priority = donor->priority;
    }
    if (priority < 1 || priority > 99)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&t->pi_lock);
    if (!t->pi_boosted) {
        proc_sched_config_t base;
        if (proc_sched_get(t, &base) != 0) {
            spin_unlock_irqrestore(&t->pi_lock, flags);
            return -EINVAL;
        }
        t->pi_saved_policy = base.policy;
        t->pi_saved_priority = base.priority;
        t->pi_saved_nice = base.nice;
        t->pi_saved_reset_on_fork = base.reset_on_fork;
        t->pi_boosted = 1;
        t->pi_rt_priority = 0;
    }

    int effective = sched_policy_rt_value(t->sched_policy) ? t->priority : 0;
    if (priority <= effective || (uint32_t)priority <= t->pi_rt_priority) {
        spin_unlock_irqrestore(&t->pi_lock, flags);
        return 0;
    }

    proc_sched_config_t config = {
        .fields = PROC_SCHED_POLICY | PROC_SCHED_PRIORITY,
        .policy = SCHED_FIFO,
        .priority = priority,
        .reset_on_fork = t->sched_reset_on_fork,
    };
    int rc = proc_sched_set(t, &config);
    if (rc == 0)
        t->pi_rt_priority = (uint32_t)priority;
    else if (t->pi_rt_priority == 0)
        t->pi_boosted = 0;
    spin_unlock_irqrestore(&t->pi_lock, flags);
    return rc;
}

int proc_sched_rt_restore(task_t *t)
{
    if (!t)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&t->pi_lock);
    if (!t->pi_boosted) {
        spin_unlock_irqrestore(&t->pi_lock, flags);
        return 0;
    }

    proc_sched_config_t config = {
        .fields = PROC_SCHED_POLICY | PROC_SCHED_PRIORITY | PROC_SCHED_NICE,
        .policy = t->pi_saved_policy,
        .priority = t->pi_saved_priority,
        .nice = t->pi_saved_nice,
        .reset_on_fork = t->pi_saved_reset_on_fork,
    };
    int rc = proc_sched_set(t, &config);
    if (rc == 0) {
        t->pi_boosted = 0;
        t->pi_rt_priority = 0;
    }
    spin_unlock_irqrestore(&t->pi_lock, flags);
    return rc;
}

/* ================================================================
 * Cooperative safe points, scheduler lock, and suspend/resume
 * ================================================================ */

void proc_sched_suspend_current(void)
{
    task_t *t = proc_current();
    if (!t || t == proc_idle_task())
        return;
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    t->suspend_pending = 0;
    t->cmsis_suspend = 1;
    t->stop_report_pending = 0;
    t->continue_report_pending = 0;
    t->state = PROC_STOPPED;
    proc_sched_assert_task_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);
    sched();
}

int proc_sched_safe_point(void)
{
    unsigned cpu = cpu_current_id();
    if (cpu >= CONFIG_NR_CPUS)
        return 0;
    task_t *cur = proc_current();
    if (cur && cur->suspend_pending && !cur->sched_lock_depth) {
        proc_sched_suspend_current();
        return 1;
    }
    if (!proc_sched_cpu_need_resched(cpu))
        return 0;
    if (cur && cur->sched_lock_depth)
        return 0;
    proc_yield();
    return 1;
}

int proc_sched_lock_set(int mode, int depth)
{
    task_t *cur = proc_current();
    if (!cur)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&cur->park_lock);
    int previous = (int)cur->sched_lock_depth;
    int next;
    switch (mode) {
    case PROC_SCHED_LOCK_ACQUIRE:
        next = previous + 1;
        break;
    case PROC_SCHED_LOCK_RELEASE:
        next = previous > 0 ? previous - 1 : 0;
        break;
    case PROC_SCHED_LOCK_RESTORE:
        next = depth > 0 ? depth : 0;
        break;
    default:
        spin_unlock_irqrestore(&cur->park_lock, flags);
        return -EINVAL;
    }
    cur->sched_lock_depth = (uint32_t)next;
    spin_unlock_irqrestore(&cur->park_lock, flags);

    if (previous != 0 && next == 0)
        (void)proc_sched_safe_point();
    return previous;
}

int proc_sched_suspend_task(task_t *t)
{
    if (!t || t == proc_idle_task())
        return -EINVAL;
    if (t == proc_current()) {
        uint64_t flags = spin_lock_irqsave(&t->park_lock);
        t->suspend_pending = 1;
        spin_unlock_irqrestore(&t->park_lock, flags);
        (void)proc_sched_safe_point();
        return 0;
    }

    unsigned kick_cpu = CONFIG_NR_CPUS;
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    if (t->state == PROC_UNUSED || t->state == PROC_ZOMBIE) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        return -ESRCH;
    }
    if (t->cmsis_suspend || t->state == PROC_STOPPED) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        return 0;
    }
    if (t->state == PROC_RUNNING || t->on_cpu || t->dispatching) {
        t->suspend_pending = 1;
        kick_cpu = t->on_cpu || t->dispatching ? t->owner_cpu : t->cpu_id;
    } else if (t->state == PROC_READY && t->on_rq) {
        proc_runq_remove_locked(t);
        t->suspend_pending = 0;
        t->cmsis_suspend = 1;
        t->stop_report_pending = 0;
        t->continue_report_pending = 0;
        t->state = PROC_STOPPED;
    } else {
        t->suspend_pending = 1;
    }
    proc_sched_assert_task_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);
    if (kick_cpu < CONFIG_NR_CPUS)
        proc_sched_request_cpu(kick_cpu, 0);
    return 0;
}

int proc_sched_resume_task(task_t *t)
{
    if (!t || t == proc_idle_task())
        return -EINVAL;
    unsigned target_cpu = cpu_current_id();
    int queued = 0;
    sched_preempt_hint_t hint = {0};
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    t->suspend_pending = 0;
    if (t->state == PROC_STOPPED && t->cmsis_suspend) {
        t->cmsis_suspend = 0;
        t->state = PROC_READY;
        if (t->on_cpu) {
            t->cpu_id = t->owner_cpu;
        } else if (!t->dispatching && !t->on_rq) {
            uint32_t eligible = proc_sched_effective_affinity(t);
            if (t->cpu_id >= 32 || !(eligible & (1U << t->cpu_id)))
                proc_sched_set_task_cpu_locked(t, proc_sched_select_cpu_locked(t));
        }
        target_cpu = t->cpu_id;
        queued = proc_runq_enqueue_locked(t);
        if (queued)
            proc_sched_capture_preempt_hint_locked(t, &hint);
    }
    proc_sched_assert_task_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);
    if (queued) {
        int preempt = proc_sched_should_preempt_hint(target_cpu, t, &hint);
        if (target_cpu != cpu_current_id() || preempt)
            proc_sched_request_cpu(target_cpu, preempt);
    }
    return 0;
}

/* ================================================================
 * Job-control / debug stop and resume transitions
 * ================================================================ */

static void sched_capture_parent_stop_notify_locked(task_t *t,
                                                    task_t **wake_for,
                                                    task_t **notify_parent)
{
    task_t *parent = t->parent;
    if (!parent)
        return;
    int pstate = proc_task_state_get(parent);
    if (pstate != PROC_UNUSED && pstate != PROC_ZOMBIE) {
        *wake_for = parent;
        if (!signal_task_sigchld_no_cldstop(parent))
            *notify_parent = proc_get(parent);
    }
}

static void sched_deliver_parent_stop_notify(task_t *wake_for,
                                             task_t *notify_parent)
{
    if (wake_for)
        proc_wake_child_waiters(wake_for);
    if (notify_parent) {
        (void)signal_send(notify_parent->pid, SIGCHLD);
        proc_put(notify_parent);
    }
}

void proc_sched_stop_current(int exit_code)
{
    task_t *t = proc_current();
    if (!t || t == proc_idle_task())
        return;

    task_t *notify_parent = NULL;
    task_t *wake_for = NULL;
    int group_stop = 0;
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    if (__atomic_load_n(&t->exit_pending, __ATOMIC_ACQUIRE) ||
        signal_task_has_fatal(t) ||
        signal_task_continue_pending(t) ||
        signal_task_group_stop_cancelled(t)) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        return;
    }
    if (t->state == PROC_RUNNING) {
        t->exit_code = exit_code;
        group_stop = signal_task_group_stop_active(t);
        t->stop_report_pending = !group_stop;
        t->continue_report_pending = 0;
        t->state = PROC_STOPPED;
        if (!group_stop)
            sched_capture_parent_stop_notify_locked(t, &wake_for, &notify_parent);
        proc_sched_assert_task_locked(t);
    }
    spin_unlock_irqrestore(&t->park_lock, flags);

    if (group_stop)
        signal_group_stop_completed(t, exit_code);
    sched_deliver_parent_stop_notify(wake_for, notify_parent);
    sched();
}

int proc_sched_stop_for_debug(task_t *t, int sig)
{
    if (!t || t == proc_idle_task())
        return -EINTR;

    task_t *notify_parent = NULL;
    task_t *wake_for = NULL;
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    if (__atomic_load_n(&t->exit_pending, __ATOMIC_ACQUIRE) ||
        signal_task_has_fatal(t) ||
        signal_task_continue_pending(t) ||
        (t->state != PROC_RUNNING && t->state != PROC_READY)) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        return -EINTR;
    }
    t->exit_code = sig;
    t->stop_report_pending = 1;
    t->continue_report_pending = 0;
    t->ptrace_stop_active = 1;
    t->state = PROC_STOPPED;
    sched_capture_parent_stop_notify_locked(t, &wake_for, &notify_parent);
    proc_sched_assert_task_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);

    sched_deliver_parent_stop_notify(wake_for, notify_parent);
    sched();

    uint64_t f2 = spin_lock_irqsave(&t->park_lock);
    t->ptrace_stop_active = 0;
    t->ptrace_stop_kind = PT_DEBUG_STOP_NONE;
    t->ptrace_event = 0;
    spin_unlock_irqrestore(&t->park_lock, f2);
    return 0;
}

int proc_sched_resume_stopped(task_t *t, int report_continued)
{
    if (!t)
        return 0;

    unsigned target_cpu = cpu_current_id();
    int queued = 0;
    int resumed = 0;
    task_t *notify_parent = NULL;
    task_t *wake_for = NULL;
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    if (t->state == PROC_STOPPED && t->cmsis_suspend && report_continued) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        return 0;
    }
    if (t->state == PROC_STOPPED) {
        t->state = PROC_READY;
        t->stop_report_pending = 0;
        t->continue_report_pending = report_continued != 0;
        if (t->on_cpu) {
            t->cpu_id = __atomic_load_n(&t->owner_cpu, __ATOMIC_RELAXED);
        } else if (!__atomic_load_n(&t->dispatching, __ATOMIC_RELAXED) &&
                   !__atomic_load_n(&t->on_rq, __ATOMIC_RELAXED)) {
            proc_sched_set_task_cpu_locked(t, proc_sched_select_cpu_locked(t));
        }
        target_cpu = t->cpu_id;
        queued = proc_runq_enqueue_locked(t);
        resumed = 1;
        if (report_continued)
            sched_capture_parent_stop_notify_locked(t, &wake_for, &notify_parent);
        proc_sched_assert_task_locked(t);
    }
    sched_preempt_hint_t hint = {0};
    if (queued)
        proc_sched_capture_preempt_hint_locked(t, &hint);
    spin_unlock_irqrestore(&t->park_lock, flags);

    if (wake_for)
        proc_wake_child_waiters(wake_for);
    if (queued) {
        int priority_preempt = proc_sched_should_preempt_hint(target_cpu, t, &hint);
        if (target_cpu != cpu_current_id() || priority_preempt)
            proc_sched_request_cpu(target_cpu, priority_preempt);
    }
    if (notify_parent) {
        (void)signal_send(notify_parent->pid, SIGCHLD);
        proc_put(notify_parent);
    }
    return resumed;
}

/* ================================================================
 * Zombie reaping and background reaper
 * ================================================================ */

void sched_reap_zombies(void)
{
    task_t *to_reap[SCHED_REAP_BATCH];
    int count;

    do {
        count = 0;
        uint64_t flags = spin_lock_irqsave(&tasklist_lock);
        task_t *current = proc_current();
        for (task_t *t = proc_first_task_locked(); t; t = proc_next_task_locked(t)) {
            if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != PROC_ZOMBIE)
                continue;
            uint64_t tf = spin_lock_irqsave(&t->park_lock);
            int state = t->state;
            int reap = 0;
            if (state == PROC_ZOMBIE && t != current &&
                t != proc_idle_task() && !proc_task_is_current_any_cpu(t)) {
                task_t *parent = t->parent;
                if (!parent || parent == proc_idle_task() || t->ppid == 0 ||
                    ((t->clone_flags & CLONE_THREAD) &&
                     !proc_native_thread_waitable(t, parent)))
                    reap = 1;
                else if (!proc_native_thread_waitable(t, parent) &&
                         signal_task_sigchld_auto_reap(parent))
                    reap = 1;
            }
            spin_unlock_irqrestore(&t->park_lock, tf);
            if (reap && !proc_tg_group_dead_locked(t))
                reap = 0;
            if (reap && count < (int)(sizeof(to_reap) / sizeof(to_reap[0]))) {
                task_t *owned = proc_get(t);
                if (owned)
                    to_reap[count++] = owned;
            }
        }

        for (int i = 0; i < count; i++) {
            uint64_t tf = spin_lock_irqsave(&to_reap[i]->park_lock);
            __atomic_store_n(&to_reap[i]->state, PROC_UNUSED, __ATOMIC_RELEASE);
            spin_unlock_irqrestore(&to_reap[i]->park_lock, tf);
            proc_unlink_task_locked(to_reap[i]);
        }

        spin_unlock_irqrestore(&tasklist_lock, flags);

        for (int i = 0; i < count; i++) {
            proc_destroy_detached_task(to_reap[i]);
            proc_put(to_reap[i]);
        }
    } while (count == (int)(sizeof(to_reap) / sizeof(to_reap[0])));
}

#ifndef CONFIG_MCU
static wait_queue_t g_zombie_reaper_wq = WAIT_QUEUE_INIT;
static int g_zombie_reaper_started;

static void sched_zombie_reaper_thread(void)
{
    proc_set_name(proc_current(), "reaper");
    for (;;) {
        if (__atomic_exchange_n(&sched_zombies_pending, 0, __ATOMIC_ACQ_REL)) {
            sched_reap_zombies();
            continue;
        }
        proc_wait_token_t token = proc_park_prepare(PROC_WAIT_UNINTERRUPTIBLE, 0);
        if (!token.task) {
            proc_yield();
            continue;
        }
        wait_queue_entry_t entry = {0};
        uint64_t wqf = spin_lock_irqsave(&g_zombie_reaper_wq.lock);
        bool linked =
            !__atomic_load_n(&sched_zombies_pending, __ATOMIC_ACQUIRE) &&
            wait_queue_link_locked(&g_zombie_reaper_wq, &entry, token, 0);
        spin_unlock_irqrestore(&g_zombie_reaper_wq.lock, wqf);
        if (linked)
            (void)proc_park_commit(token);
        else
            (void)proc_park_cancel(token);
        wait_queue_unlink(&g_zombie_reaper_wq, &entry);
        proc_park_finish(token);
    }
}

void proc_sched_reaper_init(void)
{
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_zombie_reaper_started, &expected, 1, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    if (proc_alloc_detached(sched_zombie_reaper_thread) < 0)
        panic("proc: failed to spawn zombie reaper");
    if (__atomic_load_n(&sched_zombies_pending, __ATOMIC_ACQUIRE))
        wait_queue_wake_all(&g_zombie_reaper_wq, 0, PROC_WAKE_EVENT);
}
#else
void proc_sched_reaper_init(void)
{
}
#endif

void proc_sched_note_zombie(void)
{
    __atomic_store_n(&sched_zombies_pending, 1, __ATOMIC_RELEASE);
#ifndef CONFIG_MCU
    if (__atomic_load_n(&g_zombie_reaper_started, __ATOMIC_ACQUIRE))
        wait_queue_wake_all(&g_zombie_reaper_wq, 0, PROC_WAKE_EVENT);
#endif
}
