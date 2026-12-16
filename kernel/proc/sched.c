#include "core/trace.h"
#include "core/sync.h"
#include "proc/proc_internal.h"
#include "proc/debug.h"
#include "proc/rseq.h"
#include "proc/posix_timer.h"

#include "core/cpu.h"
#include "core/klog.h"
#include "core/timer.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/smp.h"
#include "core/progress.h"
#include "core/perf.h"
#include "core/panic.h"
#include "core/lock_counters.h"
#include "core/preempt.h"
#include "proc/signal.h"
#include "mm/vm.h"
#include "cg/cgroup.h"
#include "cg/cgroup_impl.h"
#include "proc/task_placement.h"
#include "proc/rt_sched_account.h"
#include "cluster/ssi.h"

#define DL_BW_MAX 950U   /* 95% of one CPU, in 1/1024 units */

static void sched_suspend_current(void);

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

/*
 * RT_PRI_LEVELS: exact per-priority FIFO buckets for SCHED_FIFO/SCHED_RR
 * priorities 1..99.  MCU bring-up builds collapse the range into coarse
 * buckets to keep the per-CPU runqueue inside tiny SRAM budgets; hosted
 * targets keep one bucket per RT priority so pick order matches Linux.
 */
#define RT_PRI_LEVELS PROC_RT_PRI_LEVELS
#define RT_BITMAP_WORDS ((RT_PRI_LEVELS + 31) / 32)

extern uint32_t a20_rt_priority_slot(int32_t priority, uint32_t levels);

static inline unsigned rt_prio_slot(int prio)
{
    return a20_rt_priority_slot(prio, RT_PRI_LEVELS);
}

typedef struct __attribute__((aligned(8))) proc_rt_bandwidth {
    uint64_t period_start;
    uint64_t last_account;
    uint64_t used;
    uint32_t initialized;
} proc_rt_bandwidth_t;
_Static_assert(offsetof(proc_rt_bandwidth_t, period_start) == 0, "RT budget start offset");
_Static_assert(offsetof(proc_rt_bandwidth_t, last_account) == 8, "RT budget last offset");
_Static_assert(offsetof(proc_rt_bandwidth_t, used) == 16, "RT budget used offset");
_Static_assert(offsetof(proc_rt_bandwidth_t, initialized) == 24, "RT budget init offset");
_Static_assert(sizeof(proc_rt_bandwidth_t) == 32, "RT budget ABI size");
_Static_assert(__alignof__(proc_rt_bandwidth_t) == 8, "RT budget ABI alignment");

typedef struct __attribute__((aligned(64))) proc_runq {
    spinlock_t lock;
    /* Level 0: RT — per-priority FIFO lists with an O(1) bitmap pick of the
     * highest non-empty priority, replacing the old full-queue scan. */
    proc_rt_bucket_t rt_q[RT_PRI_LEVELS];
    uint32_t rt_bitmap[RT_BITMAP_WORDS];
    /* Per-CPU RT bandwidth: reserve 5% of every second for normal work.
     * All fields are protected by this runqueue's lock. */
    proc_rt_bandwidth_t rt_bandwidth;
    /* Level 0a: SCHED_DEADLINE ready list, sorted by absolute deadline.
     * The throttle list holds runtime-exhausted tasks sorted by the next
     * period start.  Both are protected by this runqueue's lock. */
    task_t *dl_ready;
    task_t *dl_throttled;
    uint32_t dl_bw;            /* admitted bandwidth, runtime/period * 1024 */
    /* Level 1: EEVDF — randomized BST ordered by earliest virtual deadline,
     * augmented with subtree-min vruntime for eligible-gated O(log n) pick. */
    eevdf_node_t *eevdf_root;
    task_t *eevdf_first;       /* cached earliest-deadline task */
    task_t *eevdf_last;        /* cached latest-deadline task (steal target) */
    unsigned nr_running;
    uint64_t eevdf_vtime;      /* system virtual time (advances with run) */
    uint64_t eevdf_weight;     /* sum of weights of runnable EEVDF tasks */
    unsigned long lock_acquires;
    unsigned long lock_contentions;
} proc_runq_t;

typedef struct __attribute__((aligned(64))) proc_cpu_sched {
    unsigned need_resched;
    unsigned long requests;
    unsigned long priority_requests;
    unsigned long ipi_sent;
    unsigned long ipi_acks;
    unsigned long consumed;
    task_t *irq_return_preempt;
    uint64_t ctx_switches;
} proc_cpu_sched_t;

/*
 * SCHEDULER_CONCURRENCY_PREREQS:
 * - secondary CPU bootstrap must call smp_secondary_init(), set a unique
 *   arch_current_cpu_id(), initialize that CPU's idle task/current slot, then
 *   enter sched() with interrupts enabled.
 * - IPI reschedule must be safe from any CPU after proc_make_ready() publishes a
 *   remote READY task and before the target CPU picks it from its runqueue.
 * - Cross-CPU wakeup must hold the target task's park_lock before choosing
 *   target cpu_id, then acquire only the target runqueue lock for enqueue.
 *   Reverse order is banned (INV-P2).
 * - context_switch() must be the only path that publishes PROC_RUNNING for a
 *   runnable task; proc_runq_pick_local() must atomically move on_rq to
 *   dispatching before that point.
 * - Timer wake, signal wake, futex wake, wait queue wake, fork/exec/wait, and
 *   exit/reap must all preserve TASK_STATE_MUTATION_CONTRACT before NR_CPUS>1
 *   may be enabled without ALLOW_UNVERIFIED_SMP.
 */

static proc_runq_t sched_runq[CONFIG_NR_CPUS];
static proc_cpu_sched_t sched_cpu[CONFIG_NR_CPUS];

typedef struct a20_rt_bandwidth_result {
    uint32_t throttled;
    uint32_t changed;
} a20_rt_bandwidth_result_t;
_Static_assert(offsetof(a20_rt_bandwidth_result_t, throttled) == 0, "RT result throttled offset");
_Static_assert(offsetof(a20_rt_bandwidth_result_t, changed) == 4, "RT result changed offset");
_Static_assert(sizeof(a20_rt_bandwidth_result_t) == 8, "RT result ABI size");
_Static_assert(__alignof__(a20_rt_bandwidth_result_t) == 4, "RT result ABI alignment");
extern uint32_t a20_rt_policy_is_rt(uint32_t policy);
extern uint32_t a20_rt_enqueue(proc_rt_bucket_t *buckets, uint32_t *bitmap,
                               uint32_t levels, proc_rt_node_t *node,
                               int32_t priority, uint32_t policy,
                               uint64_t *rr_remaining, uint64_t rr_quantum);
extern uint32_t a20_rt_rr_account(uint64_t *remaining, uint64_t *last, uint64_t now);
extern void a20_rt_rr_dispatch(uint64_t *remaining, uint64_t *last,
                               uint64_t now, uint64_t quantum);
extern uint32_t a20_rt_strictly_preempts(uint32_t candidate_policy,
                                         int32_t candidate_priority,
                                         uint32_t current_policy,
                                         int32_t current_priority);
extern uint32_t a20_rt_dequeue(proc_rt_bucket_t *buckets, uint32_t *bitmap,
                               uint32_t levels, proc_rt_node_t *node);
extern proc_rt_node_t *a20_rt_pick(proc_rt_bucket_t *buckets,
                                   uint32_t *bitmap, uint32_t levels);
extern uint32_t a20_rt_take_best(proc_rt_bucket_t *buckets,
                                  uint32_t *bitmap, uint32_t levels,
                                  proc_rt_node_t **out_node);
extern uint32_t a20_rt_controller_pick(
    proc_rt_bucket_t *buckets, uint32_t *bitmap, uint32_t levels,
    proc_rt_bandwidth_t *bandwidth, uint64_t now, uint64_t ticks_per_sec,
    uint32_t current_policy, uint32_t current_valid,
    proc_rt_node_t **out_node);
extern uint32_t a20_rt_is_empty(const uint32_t *bitmap, uint32_t levels);
extern a20_rt_bandwidth_result_t a20_rt_account(
    proc_rt_bandwidth_t *bandwidth, uint64_t now, uint64_t ticks_per_sec,
    uint32_t current_is_rt);

/* Picks and empty picks are counted on every local dispatch, by every CPU.
 * As globals they shared one line with the counters below, so each context
 * switch invalidated it for every other CPU. */
typedef struct __attribute__((aligned(64))) sched_pick_stats {
    unsigned long picks;
    unsigned long empty_picks;
} sched_pick_stats_t;
static sched_pick_stats_t sched_pick[CONFIG_NR_CPUS];

/* How many local picks are in flight at once across the whole system is a
 * system-wide property, not a per-CPU one, so the count and its high-water
 * mark stay global; they get their own line only so the per-pick bumps above
 * cannot drag them along. */
typedef struct __attribute__((aligned(64))) sched_pick_parallel {
    unsigned long active;
    unsigned long peak;
} sched_pick_parallel_t;
static sched_pick_parallel_t sched_pick_parallel;

/* Migrations and contract violations are rare and system-wide. */
static unsigned sched_zombies_pending;
static unsigned long sched_runqueue_migrations;
static unsigned long sched_violations;

/*
 * SCHEDULER_CPU_OWNERSHIP:
 *   on_rq -> dispatching -> on_cpu -> unowned
 *
 * Task state and CPU ownership are serialized per task: park_lock owns
 * ->state/->on_cpu, the per-CPU runqueue lock owns ->on_rq and publishes
 * dispatching/->owner_cpu. The global proc_lock is gone from the switch path
 * entirely; what remains global is tasklist_lock, which covers list membership
 * and the parent/children and thread-group chains only. All enqueue, migration,
 * unpick, Park, exit, and reap paths keep the park_lock -> runqueue lock
 * direction, and no path takes park_lock while holding a runqueue lock
 * (INV-P4b). An outgoing task keeps on_cpu set across __switch;
 * proc_switch_complete() clears ownership only after the replacement task is
 * executing on its own stack.
 */





unsigned proc_sched_select_cpu(task_t *t);


#ifdef CONFIG_MCU
#define SCHED_REAP_BATCH   8
#else
#define SCHED_REAP_BATCH   32
#endif

/* Per-CPU runqueue lock.
 * runq_lock protects enqueue/dequeue/pick and per-runqueue state, including
 * the dispatching/->owner_cpu publication.
 * park_lock protects task->state transitions; tasklist_lock protects task_list
 * and the parent/children and thread-group chains.
 *
 * Ordering: park_lock -> runq_lock (never the reverse, INV-P4b), and
 * tasklist_lock -> park_lock. A local picker acquires only its runqueue lock
 * and releases it before the caller takes the selected task's park_lock. */
static uint64_t sched_runq_lock_irq(unsigned cpu)
{
    proc_runq_t *rq = &sched_runq[cpu];
    int contended =
        __atomic_load_n(&rq->lock.locked, __ATOMIC_RELAXED) != 0;
    uint64_t flags = spin_lock_irqsave(&rq->lock);
    __atomic_fetch_add(&rq->lock_acquires, 1, __ATOMIC_RELAXED);
    if (contended)
        __atomic_fetch_add(&rq->lock_contentions, 1, __ATOMIC_RELAXED);
    return flags;
}

static void sched_runq_unlock_irq(unsigned cpu, uint64_t flags)
{
    spin_unlock_irqrestore(&sched_runq[cpu].lock, flags);
}

#define RUNQ_LOCK_IRQ(cpu) sched_runq_lock_irq(cpu)
#define RUNQ_UNLOCK_IRQ(cpu, f) sched_runq_unlock_irq((cpu), (f))

static int sched_level_clamp(int level) {
    if (level < 0) return 0;
    if (level >= SCHED_LEVELS) return SCHED_LEVELS - 1;
    return level;
}

static int sched_task_rt(task_t *t)
{
    return t && a20_rt_policy_is_rt((uint32_t)t->sched_policy);
}

#ifdef CONFIG_MCU
/* The MCU profile has no Linux ABI and no deadline personality.  Keeping the
 * EDF class out of the 320 KiB image leaves heap for the CMSIS experiments;
 * the fields remain in task_t but no dispatch path uses them. */
static int sched_policy_dl_value(int policy)
{
    (void)policy;
    return 0;
}
#else
static int sched_policy_dl_value(int policy)
{
    return policy == SCHED_DEADLINE;
}
#endif

#ifndef CONFIG_MCU
static int sched_dl_admit(unsigned cpu, uint32_t bw)
{
    if (cpu >= CONFIG_NR_CPUS)
        return -EINVAL;
    uint64_t flags = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];
    if (rq->dl_bw + bw > DL_BW_MAX) {
        RUNQ_UNLOCK_IRQ(cpu, flags);
        return -EBUSY;
    }
    rq->dl_bw += bw;
    RUNQ_UNLOCK_IRQ(cpu, flags);
    return 0;
}

static void sched_dl_uncharge(unsigned cpu, uint32_t bw)
{
    if (cpu >= CONFIG_NR_CPUS || !bw)
        return;
    uint64_t flags = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];
    rq->dl_bw = rq->dl_bw > bw ? rq->dl_bw - bw : 0;
    RUNQ_UNLOCK_IRQ(cpu, flags);
}
#endif /* !CONFIG_MCU */

#ifdef CONFIG_MCU
static int sched_dl_admit(unsigned cpu, uint32_t bw)
{
    (void)cpu;
    (void)bw;
    return 0;
}
static void sched_dl_uncharge(unsigned cpu, uint32_t bw)
{
    (void)cpu;
    (void)bw;
}

static int sched_task_dl(const task_t *t)
{
    (void)t;
    return 0;
}
#else
static int sched_task_dl(const task_t *t)
{
    return t && sched_policy_dl_value(t->sched_policy);
}
#endif

static task_t *rt_node_task(proc_rt_node_t *node)
{
    return (task_t *)((char *)node - offsetof(task_t, rt_node));
}

static inline int sched_rt_bitmap_empty(const uint32_t *bm)
{
    for (unsigned i = 0; i < RT_BITMAP_WORDS; i++)
        if (bm[i]) return 0;
    return 1;
}

uint64_t proc_sched_total_context_switches(void)
{
    uint64_t total = __atomic_load_n(&g_perf_sw_context_switches, __ATOMIC_RELAXED);
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++)
        total += __atomic_load_n(&sched_cpu[cpu].ctx_switches, __ATOMIC_RELAXED);
    return total;
}

#ifdef CONFIG_MCU
/*
 * A20OS MCU images are dedicated RTOS images: there is no general-purpose
 * work class to reserve CPU for.  The hosted 5%-per-second RT budget exists
 * to stop a runaway SCHED_FIFO task from starving the desktop, but applied to
 * a CMSIS-RTOS2 application it would silently suspend the highest-priority
 * thread for up to 50 ms every second -- exactly the guarantee CMSIS asks for
 * and a missed deadline for any control loop.  Keep the accounting out of the
 * MCU dispatch path and use the plain pick-and-unlink primitive instead.
 */
static int sched_rt_account_locked(proc_runq_t *rq, uint64_t now)
{
    (void)rq;
    (void)now;
    return 0;
}

static task_t *sched_rt_controller_pick_locked(proc_runq_t *rq, uint64_t now,
                                               int *throttled_out)
{
    (void)now;
    *throttled_out = 0;
    proc_rt_node_t *node = NULL;
    if (a20_rt_take_best(rq->rt_q, rq->rt_bitmap, RT_PRI_LEVELS, &node) != 1)
        return NULL;
    return rt_node_task(node);
}
#else
static int sched_rt_account_locked(proc_runq_t *rq, uint64_t now)
{
    task_t *current = proc_current();
    a20_rt_bandwidth_result_t result = a20_rt_account(
        &rq->rt_bandwidth, now, (uint64_t)TICKS_PER_SEC,
        current && current->pid && sched_task_rt(current));
    a20_rt_account_effects(result.changed, result.throttled,
                           cpu_current_id());
    return (int)result.throttled;
}

/* Rust owns budget accounting and RT head selection behind one hot-path
 * boundary. C keeps the runqueue lock, perf counter, and reschedule request. */
static task_t *sched_rt_controller_pick_locked(proc_runq_t *rq, uint64_t now,
                                               int *throttled_out)
{
    task_t *current = proc_current();
    if (sched_rt_bitmap_empty(rq->rt_bitmap) && rq->rt_bandwidth.used == 0 &&
        (!current || !current->pid || !sched_task_rt(current))) {
        *throttled_out = 0;
        return NULL;
    }
    proc_rt_node_t *node = NULL;
    uint32_t flags = a20_rt_controller_pick(
        rq->rt_q, rq->rt_bitmap, RT_PRI_LEVELS, &rq->rt_bandwidth,
        now, (uint64_t)TICKS_PER_SEC,
        current ? (uint32_t)current->sched_policy : 0,
        current && current->pid != 0, &node);
    if (flags & 8u)
        panic("rt controller rejected queue state cpu=%u flags=%u",
              arch_current_cpu_id(), flags);
    if (flags & 2u) {
        a20_rt_account_effects(1, flags & 1u, cpu_current_id());
    }
    *throttled_out = (flags & 1u) != 0;
    if (!(flags & 4u))
        return NULL;
    if (!node)
        panic("rt controller returned null selected node cpu=%u flags=%u",
              arch_current_cpu_id(), flags);
    return rt_node_task(node);
}
#endif

static int sched_rt_throttled_local(void)
{
    unsigned cpu = cpu_current_id();
    uint64_t rf = RUNQ_LOCK_IRQ(cpu);
    int throttled = sched_rt_account_locked(&sched_runq[cpu], timer_get_ticks());
    RUNQ_UNLOCK_IRQ(cpu, rf);
    return throttled;
}

static int sched_task_strictly_preempts(task_t *candidate, task_t *running)
{
    if (!candidate || !running || candidate == running)
        return 0;

    int cand_dl = sched_task_dl(candidate);
    int run_dl = sched_task_dl(running);
    if (cand_dl || run_dl) {
        if (cand_dl != run_dl)
            return cand_dl;
        if (candidate->dl_throttled)
            return 0;
        if (running->dl_throttled)
            return 1;
        return candidate->dl_next_release < running->dl_next_release;
    }

    a20_task_preemption_snapshot_t snapshot = {0};
    snapshot.candidate_policy = (uint32_t)candidate->sched_policy;
    snapshot.candidate_priority = candidate->priority;
    snapshot.candidate_deadline = proc_sched_deadline_snapshot(candidate);
    snapshot.current_valid = 1;
    snapshot.current_idle = running->pid == 0;
    /* Local keep-current call sites pass the incumbent as `candidate` (it may
     * already be READY but still own the CPU) and the picked READY task as
     * `running`. Do not use either state as a gate for this strict key compare;
     * remote requests use proc_sched_should_preempt_locked() instead. */
    snapshot.current_running = 1;
    snapshot.same_task = candidate == running;
    snapshot.current_policy = (uint32_t)running->sched_policy;
    snapshot.current_priority = running->priority;
    snapshot.current_deadline = proc_sched_deadline_snapshot(running);
    return a20_task_placement_strictly_outranks(&snapshot);
}

/* ================================================================
 * EEVDF proportional-share core
 *
 * Normal tasks are served in Earliest-Eligible-Virtual-Deadline-First order.
 * Each task accumulates a weighted virtual run time
 * (`vruntime += dt * NICE0 / weight`), so a heavier (lower nice) task accrues
 * virtual time more slowly and is entitled to more real CPU.  The runqueue
 * also tracks a system virtual time `eevdf_vtime` that advances at the
 * aggregate rate `dt * NICE0 / total_weight`; a task is *eligible* when
 * `vruntime <= vtime` (it has not yet consumed more than its fair share).
 * Among eligible tasks the earliest `deadline = vruntime + virtual slice` is
 * picked, which is what gives short-slice (latency sensitive) tasks an early
 * turn without letting them exceed their weighted share.
 *
 * A freshly-woken task keeps its historical vruntime (sleeper bonus), but the
 * bonus is clamped to EEVDF_MAX_LAG so a task that sleeps for a long time
 * cannot then hog the CPU.
 *
 * RT tasks stay on runqueue level 0 with their existing fixed-priority
 * FIFO/RR semantics and are never charged virtual time, so they always run
 * ahead of the EEVDF treap on level 1.
 */
#define EEVDF_LEVEL           1     /* runqueue slot holding the EEVDF treap */
#define EEVDF_NICE0_LOAD      1024UL
#define EEVDF_BASE_SLICE      (TICKS_PER_SEC / 100)   /* 10 ms base slice */
#define EEVDF_MAX_LAG         (TICKS_PER_SEC / 100)   /* max sleeper bonus */

extern uint64_t a20_eevdf_effective_weight(uint32_t base, uint32_t boost);
extern uint64_t a20_eevdf_virtual_slice(int32_t configured_ms,
                                        uint64_t ticks_per_sec,
                                        uint64_t weight);
extern uint64_t a20_eevdf_advance_vruntime(uint64_t vruntime,
                                           uint64_t elapsed,
                                           uint64_t weight);
extern uint64_t a20_eevdf_deadline(uint64_t vruntime, uint64_t slice);
extern uint64_t a20_eevdf_advance_vtime(uint64_t vtime, uint64_t elapsed,
                                        uint64_t total_weight);
extern uint32_t a20_eevdf_eligible(uint64_t vruntime, uint64_t vtime);
extern uint64_t a20_eevdf_clamp_sleeper(uint64_t vruntime, uint64_t vtime,
                                        uint64_t max_lag);

/* Schedulable base slice (ms), writable via /proc/a20/sched_base_slice. */
extern int g_sched_base_slice_ms;

static inline uint64_t eevdf_weight(task_t *t)
{
    uint32_t w = t->cfs_weight;
    uint32_t boost = __atomic_load_n(&t->pi_boost_weight, __ATOMIC_RELAXED);
    return a20_eevdf_effective_weight(w, boost);
}

void proc_sched_pi_boost(task_t *owner, task_t *pi_waiter)
{
    if (!owner || !pi_waiter)
        return;
    uint32_t w = pi_waiter->cfs_weight;
    if (!w)
        w = EEVDF_NICE0_LOAD;
    uint32_t old = __atomic_load_n(&owner->pi_boost_weight, __ATOMIC_RELAXED);
    while (old < w &&
           !__atomic_compare_exchange_n(&owner->pi_boost_weight, &old, w, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

void proc_sched_pi_unboost(task_t *owner)
{
    if (owner)
        __atomic_store_n(&owner->pi_boost_weight, 0, __ATOMIC_RELAXED);
}

static inline uint64_t eevdf_vslice(task_t *t)
{
    return a20_eevdf_virtual_slice(g_sched_base_slice_ms,
                                   (uint64_t)TICKS_PER_SEC,
                                   eevdf_weight(t));
}

static void eevdf_reset_deadline(task_t *t)
{
    uint64_t flags = spin_lock_irqsave(&t->eevdf_deadline_lock);
    t->eevdf_deadline = a20_eevdf_deadline(t->eevdf_vruntime,
                                           eevdf_vslice(t));
    spin_unlock_irqrestore(&t->eevdf_deadline_lock, flags);
}

extern uint64_t a20_eevdf_rebase(uint64_t runtime, uint64_t source, uint64_t destination);

/* park_lock owns an unqueued task; the steal path instead owns both runqueues.
 * Virtual times are CPU-local coordinates. Carry lag across a move, rather
 * than making a task wait for the destination clock to catch up by seconds.
 * Sampling the clocks independently avoids blocking on a second runqueue in
 * the ordinary park-lock path; their small sampling skew is bounded by the
 * IRQ-masked caller, and sleeper credit is clamped when the task is queued. */
void proc_sched_set_task_cpu_locked(task_t *t, unsigned destination)
{
    unsigned source = t->cpu_id;
    if (source != destination && source < CONFIG_NR_CPUS &&
        destination < CONFIG_NR_CPUS && t->eevdf_deadline &&
        !sched_task_rt(t) && !sched_task_dl(t)) {
        uint64_t from = __atomic_load_n(&sched_runq[source].eevdf_vtime, __ATOMIC_RELAXED);
        uint64_t to = __atomic_load_n(&sched_runq[destination].eevdf_vtime, __ATOMIC_RELAXED);
        t->eevdf_vruntime = a20_eevdf_rebase(t->eevdf_vruntime, from, to);
        eevdf_reset_deadline(t);
    }
    t->cpu_id = destination;
}

static void eevdf_account_run(task_t *t, uint64_t dt)
{
    uint64_t flags = spin_lock_irqsave(&t->eevdf_deadline_lock);
    t->eevdf_vruntime = a20_eevdf_advance_vruntime(
        t->eevdf_vruntime, dt, eevdf_weight(t));
    t->eevdf_deadline = a20_eevdf_deadline(t->eevdf_vruntime,
                                           eevdf_vslice(t));
    spin_unlock_irqrestore(&t->eevdf_deadline_lock, flags);
}

uint64_t proc_sched_deadline_snapshot(task_t *task)
{
    if (!task)
        return 0;
    uint64_t flags = spin_lock_irqsave(&task->eevdf_deadline_lock);
    uint64_t deadline = task->eevdf_deadline;
    spin_unlock_irqrestore(&task->eevdf_deadline_lock, flags);
    return deadline;
}

static inline int eevdf_eligible(proc_runq_t *rq, task_t *t)
{
    return a20_eevdf_eligible(t->eevdf_vruntime, rq->eevdf_vtime);
}

/* Charge `now - last_account` of run time to t and advance system vtime. */
static void eevdf_charge(proc_runq_t *rq, task_t *t, uint64_t now)
{
    if (!t || sched_task_rt(t) || sched_task_dl(t) || t->pid == 0)
        return;
    uint64_t dt = now - t->eevdf_last_account;
    t->eevdf_last_account = now;
    if (!dt)
        return;
    eevdf_account_run(t, dt);
    /* rq weight counts queued tasks only. The current task is detached
     * from the tree, but still participates in fair virtual time; omitting
     * it freezes the clock while it is alone and overcharges it otherwise. */
    uint64_t total = rq->eevdf_weight + eevdf_weight(t);
    rq->eevdf_vtime = a20_eevdf_advance_vtime(rq->eevdf_vtime, dt, total);
}

/* ---- Level 0: RT per-priority FIFO queues ---- */

/* RR quantum is 100 ms in the same monotonic tick domain used by EEVDF. */
#define RT_RR_QUANTUM_TICKS ((TICKS_PER_SEC / 10) ? (TICKS_PER_SEC / 10) : 1)

static int rt_rr_account_task(task_t *t, uint64_t now)
{
    if (!t || t->sched_policy != SCHED_RR)
        return 0;
    return (int)a20_rt_rr_account(&t->rt_rr_remaining,
                                  &t->rt_rr_last_account, now);
}

static void rt_rr_dispatch_task(task_t *t, uint64_t now)
{
    if (!t || t->sched_policy != SCHED_RR)
        return;
    a20_rt_rr_dispatch(&t->rt_rr_remaining, &t->rt_rr_last_account,
                       now, RT_RR_QUANTUM_TICKS);
}

static void rt_enqueue_locked(proc_runq_t *rq, task_t *t)
{
    if (!a20_rt_enqueue(rq->rt_q, rq->rt_bitmap, RT_PRI_LEVELS,
                        &t->rt_node, t->priority,
                        (uint32_t)t->sched_policy, &t->rt_rr_remaining,
                        RT_RR_QUANTUM_TICKS))
        panic("rt enqueue rejected pid=%d slot=%d", t->pid,
              t->rt_node.queued_slot);
}

static void rt_unlink_locked(proc_runq_t *rq, task_t *t)
{
    if (!a20_rt_dequeue(rq->rt_q, rq->rt_bitmap, RT_PRI_LEVELS,
                        &t->rt_node))
        panic("rt dequeue rejected pid=%d slot=%d", t->pid,
              t->rt_node.queued_slot);
}

/* ---- SCHED_DEADLINE EDF lists ---- */
static uint32_t dl_bw_units(uint64_t runtime, uint64_t period)
{
    if (!period)
        return 1024U;
    uint64_t units = (runtime * 1024ULL + period - 1) / period;
    return units > 1024U ? 1024U : (uint32_t)units;
}

static void dl_ready_insert_locked(proc_runq_t *rq, task_t *t)
{
    task_t **pp = &rq->dl_ready;
    while (*pp && (*pp)->dl_next_release <= t->dl_next_release)
        pp = &(*pp)->dl_ready_next;
    t->dl_ready_next = *pp;
    *pp = t;
}

static void dl_ready_remove_locked(proc_runq_t *rq, task_t *t)
{
    task_t **pp = &rq->dl_ready;
    while (*pp && *pp != t)
        pp = &(*pp)->dl_ready_next;
    if (*pp == t) {
        *pp = t->dl_ready_next;
        t->dl_ready_next = NULL;
    }
}

static void dl_throttle_insert_locked(proc_runq_t *rq, task_t *t)
{
    task_t **pp = &rq->dl_throttled;
    while (*pp && (*pp)->dl_next_release <= t->dl_next_release)
        pp = &(*pp)->dl_throttle_next;
    t->dl_throttle_next = *pp;
    *pp = t;
}

static void dl_throttle_remove_locked(proc_runq_t *rq, task_t *t)
{
    task_t **pp = &rq->dl_throttled;
    while (*pp && *pp != t)
        pp = &(*pp)->dl_throttle_next;
    if (*pp == t) {
        *pp = t->dl_throttle_next;
        t->dl_throttle_next = NULL;
    }
}

/* Highest-priority non-empty RT queue via bitmap word scan: O(words).
 * FIFO and RR both dequeue from the bucket head. RR fairness is driven by
 * elapsed quantum accounting; an expired running task returns at the tail.
 */

/* Select and detach under the same runqueue lock. Rust owns both operations
 * behind one ABI crossing; the C reference keeps its established picker and
 * unlink primitives in the same order. */

static inline int rt_queues_empty(const proc_runq_t *rq)
{
    return a20_rt_is_empty(rq->rt_bitmap, RT_PRI_LEVELS) != 0;
}

/* ---- Level 1: EEVDF randomized BST keyed by earliest virtual deadline ---- */

static unsigned long long g_eevdf_rng_seq = 0x853C49E6748FEA9BULL;

static inline uint32_t eevdf_heap_prio(void)
{
    unsigned long long x = __atomic_fetch_add(&g_eevdf_rng_seq, 1ULL,
                                              __ATOMIC_RELAXED);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return (uint32_t)(x >> 32) | 1u;
}

extern uint32_t a20_eevdf_tree_insert(eevdf_node_t **root, eevdf_node_t *node,
                                      void *owner, uint64_t deadline,
                                      uint64_t vruntime, uint32_t heap_prio);
extern uint32_t a20_eevdf_tree_remove(eevdf_node_t **root, eevdf_node_t *node);
extern void *a20_eevdf_tree_first(eevdf_node_t *root);
extern void *a20_eevdf_tree_last(eevdf_node_t *root);
extern void *a20_eevdf_tree_pick(eevdf_node_t *root, uint64_t vtime);
extern uint32_t a20_eevdf_tree_contains(eevdf_node_t *root,
                                       const eevdf_node_t *target);

static void eevdf_insert_locked(proc_runq_t *rq, task_t *t)
{
    eevdf_node_t *n = &t->eevdf_node;

    if (n->owner || n->left || n->right || n->parent)
        panic("EEVDF Rust duplicate insert");

    if (t->eevdf_deadline == 0)
        eevdf_reset_deadline(t);

    /* An empty tree can still have a running incumbent. Clamp newcomers
     * there too: a fresh vruntime=0 must not receive the whole CPU history
     * as credit and keep the incumbent's peers waiting for seconds. */
    {
        uint64_t clamped = a20_eevdf_clamp_sleeper(
            t->eevdf_vruntime, rq->eevdf_vtime, EEVDF_MAX_LAG);
        if (clamped != t->eevdf_vruntime) {
            t->eevdf_vruntime = clamped;
            eevdf_reset_deadline(t);
        }
    }

    /* An empty tree can still have a running fair task. A sleeper's
     * allowed bonus must never rewind that CPU's virtual clock: repeated
     * 5 ms wakeups would otherwise erase the incumbent's accounted time. */
    if (!rq->eevdf_root && t->eevdf_vruntime > rq->eevdf_vtime)
        rq->eevdf_vtime = t->eevdf_vruntime;

    n->left = NULL;
    n->right = NULL;
    n->parent = NULL;
    n->heap_prio = eevdf_heap_prio();
    if (!a20_eevdf_tree_insert(&rq->eevdf_root, n, t,
                               t->eevdf_deadline, t->eevdf_vruntime,
                               n->heap_prio))
        panic("EEVDF Rust insert invariant");
    rq->eevdf_first = (task_t *)a20_eevdf_tree_first(rq->eevdf_root);
    rq->eevdf_last = (task_t *)a20_eevdf_tree_last(rq->eevdf_root);

    rq->eevdf_weight += eevdf_weight(t);
}

static void eevdf_remove_locked(proc_runq_t *rq, task_t *t)
{
    eevdf_node_t *n = &t->eevdf_node;
    if (n->owner != t ||
        !a20_eevdf_tree_remove(&rq->eevdf_root, n))
        panic("EEVDF Rust remove invariant");
    rq->eevdf_first = (task_t *)a20_eevdf_tree_first(rq->eevdf_root);
    rq->eevdf_last = (task_t *)a20_eevdf_tree_last(rq->eevdf_root);
}

/*
 * Earliest-deadline task among eligible (vruntime <= system vtime) members,
 * found by descending the deadline-ordered tree and pruning any subtree whose
 * min vruntime proves it holds no eligible task.  Equivalent to scanning the
 * old sorted list for the first eligible entry, in O(log n) amortized.
 */
static task_t *eevdf_pick_eligible_locked(proc_runq_t *rq)
{
    return (task_t *)a20_eevdf_tree_pick(rq->eevdf_root, rq->eevdf_vtime);
}

static void sched_runq_eevdf_del_weight(proc_runq_t *rq, task_t *t)
{
    uint64_t w = eevdf_weight(t);
    rq->eevdf_weight = (rq->eevdf_weight > w) ? rq->eevdf_weight - w : 0;
}

void proc_sched_runq_init(void) {
    memset(sched_runq, 0, sizeof(sched_runq));
    memset(sched_cpu, 0, sizeof(sched_cpu));
    for (unsigned i = 0; i < CONFIG_NR_CPUS; i++) {
        spin_init(&sched_runq[i].lock);
        lock_counters_register(&sched_runq[i].lock, "runq");
        preempt_state_init(i);
    }
    sched_runqueue_migrations = 0;
    sched_violations = 0;
    memset(sched_pick, 0, sizeof(sched_pick));
    sched_pick_parallel.active = 0;
    sched_pick_parallel.peak = 0;
    proc_timer_heap_init();
}


#if CONFIG_NR_CPUS >= 32
#define SCHED_CPU_MASK_ALL (~0U)
#else
#define SCHED_CPU_MASK_ALL ((1U << CONFIG_NR_CPUS) - 1U)
#endif

static uint32_t sched_task_cpu_mask(task_t *t)
{
    uint32_t affinity = t ? t->cpus_allowed : SCHED_CPU_MASK_ALL;
    uint32_t cpuset = SCHED_CPU_MASK_ALL;

    if (t && t->cgroup) {
        cg_node_t *node = (cg_node_t *)t->cgroup;
        cpuset = node->res.cpuset.effective_cpus;
    }

    return a20_task_placement_eligible_mask(affinity, cpuset,
                                            smp_online_cpu_mask(),
                                            CONFIG_NR_CPUS);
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

/*
 * Liveness gate for sched_get/set on a task the caller reached through
 * proc_find_get() (refcounted).  Global-list membership is implied by
 * state != PROC_UNUSED under the task's park_lock: the list unlink happens
 * together with the UNUSED transition at reap/destroy, and half-initialized
 * allocation slots (linked but UNUSED) must be rejected anyway.
 */
static int sched_task_linked_locked(task_t *target)
{
    return target && target->state != PROC_UNUSED &&
           !__atomic_load_n(&target->destroy_started, __ATOMIC_ACQUIRE);
}

/*
 * SMP_RUNQUEUE_MIGRATION_PROTOCOL:
 * Detach a queued task before changing its scheduling keys. park_lock keeps
 * wakers away; the source runqueue lock excludes picks/steals. The caller
 * retains the queue reference until it re-enqueues or cancels the task.
 */
static int sched_runq_detach_locked(task_t *t)
{
    if (!t || !__atomic_load_n(&t->on_rq, __ATOMIC_RELAXED)) return 0;
    unsigned cpu = __atomic_load_n(&t->cpu_id, __ATOMIC_RELAXED);
    if (cpu >= CONFIG_NR_CPUS) return 0;
    uint64_t rf = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];
    if (!t->on_rq || t->cpu_id != cpu) {
        RUNQ_UNLOCK_IRQ(cpu, rf);
        return 0;
    }
    if (sched_task_dl(t))
        dl_ready_remove_locked(rq, t);
    else if (sched_task_rt(t))
        rt_unlink_locked(rq, t);
    else {
        eevdf_remove_locked(rq, t);
        sched_runq_eevdf_del_weight(rq, t);
    }
    t->on_rq = 0;
    t->ready_since = 0;
    __atomic_fetch_sub(&rq->nr_running, 1, __ATOMIC_RELAXED);
    RUNQ_UNLOCK_IRQ(cpu, rf);
    return 1;
}

uint32_t proc_sched_effective_affinity(task_t *t)
{
    return sched_task_cpu_mask(t);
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
    /* D': the scheduler attributes and the queue position they select are
     * published together, so the target's park_lock covers both. */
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
    plan->dl_bw = dl_bw_units(plan->dl_runtime, plan->dl_period);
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
        if (t->sched_policy != plan->policy) {
            uint64_t policy_now = timer_get_ticks();
            if (t->sched_policy == SCHED_RR) (void)rt_rr_account_task(t, policy_now);
            t->rt_rr_remaining = (plan->policy == SCHED_RR) ? RT_RR_QUANTUM_TICKS : 0;
            t->rt_rr_last_account = policy_now;
        }
        t->sched_policy = plan->policy;
        t->sched_reset_on_fork = config->reset_on_fork;
        if (sched_policy_rt_value(plan->policy)) t->sched_level = 0;
        else if (old_rt) t->priority = old_nice;
        if (plan->policy == SCHED_IDLE) t->cfs_weight = EEVDF_NICE0_LOAD / 4;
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
            sched_dl_uncharge(admit_cpu, old_bw - plan->dl_bw);
    } else if (old_dl) {
        t->dl_admitted = 0; t->dl_throttled = 0;
        t->dl_runtime = t->dl_deadline = t->dl_period = 0;
        t->dl_remaining = t->dl_period_start = t->dl_next_release = 0;
        sched_dl_uncharge(admit_cpu, old_bw);
    }
    if (sched_policy_rt_value(plan->policy)) t->priority = plan->priority;
    if (config->fields & PROC_SCHED_NICE) {
        if (!sched_policy_rt_value(plan->policy)) t->priority = config->nice;
        t->cfs_weight = (plan->policy == SCHED_IDLE) ? EEVDF_NICE0_LOAD / 4
                        : sched_weight_for_nice(config->nice + (plan->policy == SCHED_BATCH ? 5 : 0));
        if (!sched_policy_rt_value(plan->policy)) eevdf_reset_deadline(t);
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
        uint32_t eligible = sched_task_cpu_mask(t);
        if (target_cpu >= 32 || !(eligible & (1U << target_cpu)))
            target_cpu = proc_sched_select_cpu_locked(t);
    }
    if (plan->dl_policy) {
        uint32_t eligible = sched_task_cpu_mask(t);
        if (*admit_cpu < 32 && (eligible & (1U << *admit_cpu))) {
            target_cpu = *admit_cpu;
        } else if (target_cpu != *admit_cpu && !old_dl) {
            if (sched_dl_admit(target_cpu, plan->dl_bw) < 0) {
                *dl_refund = 1; *dl_refund_bw = plan->dl_bw;
                return -EINVAL;
            }
            sched_dl_uncharge(*admit_cpu, plan->dl_bw);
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
    int ready = sched_runq_detach_locked(t);
    if (old_dl && t->dl_throttled && t->cpu_id < CONFIG_NR_CPUS) {
        uint64_t tf = RUNQ_LOCK_IRQ(t->cpu_id);
        dl_throttle_remove_locked(&sched_runq[t->cpu_id], t);
        t->dl_throttled = 0;
        RUNQ_UNLOCK_IRQ(t->cpu_id, tf);
    }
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
            __atomic_fetch_add(&sched_runqueue_migrations, 1, __ATOMIC_RELAXED);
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
    uint32_t old_bw = (old_dl && t->dl_admitted) ? dl_bw_units(t->dl_runtime, t->dl_period) : 0;
    unsigned admit_cpu = t->cpu_id < CONFIG_NR_CPUS ? t->cpu_id : cpu_current_id();
    if (plan.dl_policy && plan.dl_bw > old_bw) {
        uint32_t need = plan.dl_bw - old_bw;
        int ar = sched_dl_admit(admit_cpu, need);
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
    if (dl_refund) sched_dl_uncharge(admit_cpu, dl_refund_bw);
    spin_unlock_irqrestore(&t->park_lock, lock_flags);
    return -EINVAL;
}

/* ================================================================
 * RT priority inheritance
 *
 * The user-space personality decides *when* a donation is needed (a mutex
 * waiter blocking on an owner).  The scheduler owns the donation itself:
 * the maximum requested priority, the base snapshot, and the restore.  This
 * is the RT counterpart of the EEVDF PI weight above, and it deliberately
 * reuses proc_sched_set() so a READY owner is re-keyed through exactly the
 * same detach/re-enqueue path as any other priority change.
 * ================================================================ */

int proc_sched_rt_donate(task_t *t, int priority)
{
    if (!t)
        return -EINVAL;
    /*
     * priority 0 means "donate the caller's effective RT priority".  A waiter
     * that is itself executing a donation must propagate that higher value,
     * otherwise chained inversions (A waits on B, B waits on C) would
     * under-donate.  The scheduler owns the effective value, so the caller
     * does not have to cache it.
     */
    if (priority == 0) {
        task_t *donor = proc_current();
        if (!donor || !sched_task_rt(donor) || donor->priority <= 0)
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
        t->pi_boosted = 0;   /* no donation was applied; drop the snapshot */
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

unsigned proc_sched_select_cpu(task_t *t)
{
    unsigned current = cpu_current_id();
    a20_task_placement_snapshot_t snapshot = {0};
    snapshot.current_cpu = current;
    snapshot.nr_cpus = CONFIG_NR_CPUS;
    snapshot.eligible_mask = CONFIG_NR_CPUS <= 1 ? 0 : sched_task_cpu_mask(t);
    snapshot.prefer_current =
        t && t == proc_current() && current < 32 &&
        (snapshot.eligible_mask & (1U << current));

    /* The Rust module decides placement from this bounded value snapshot.
     * C alone reads task/cgroup/runqueue/current-task structures so the
     * policy never keeps borrowed kernel-object pointers. */
    if (snapshot.prefer_current == 0 && snapshot.eligible_mask != 0) {
        unsigned limit = CONFIG_NR_CPUS < A20_TASK_PLACEMENT_MAX_CPUS
                             ? CONFIG_NR_CPUS
                             : A20_TASK_PLACEMENT_MAX_CPUS;
        for (unsigned cpu = 0; cpu < limit; cpu++) {
            if (!(snapshot.eligible_mask & (1U << cpu)))
                continue;
            unsigned load = __atomic_load_n(&sched_runq[cpu].nr_running,
                                            __ATOMIC_RELAXED);
            proc_current_sched_snapshot_t running = {0};
            proc_current_sched_snapshot(cpu, t, &running);
            if (running.valid && !running.idle && running.running)
                load++;
            snapshot.cpu_load[cpu] = load;
        }
    }
    return a20_task_placement_select(&snapshot);
}

/* Keep old name as compat wrapper for proc_internal.h callers */
unsigned proc_sched_select_cpu_locked(task_t *t)
{
    return proc_sched_select_cpu(t);
}

void proc_sched_capture_preempt_hint_locked(const task_t *t,
                                            sched_preempt_hint_t *out)
{
    out->policy = (uint32_t)t->sched_policy;
    out->priority = t->priority;
    out->deadline = proc_sched_deadline_snapshot((task_t *)t);
    out->dl_next_release = t->dl_next_release;
    out->dl_throttled = t->dl_throttled;
}

int proc_sched_should_preempt_hint(unsigned cpu, const task_t *candidate,
                                   const sched_preempt_hint_t *hint)
{
    if (!hint || cpu >= CONFIG_NR_CPUS)
        return 0;

    proc_current_sched_snapshot_t current = {0};
    proc_current_sched_snapshot(cpu, candidate, &current);

    int cand_dl = sched_policy_dl_value((int)hint->policy);
    int run_dl = current.valid && !current.idle &&
                 current.policy == SCHED_DEADLINE;
    if (cand_dl || run_dl) {
        if (cand_dl != run_dl)
            return cand_dl;
        if (hint->dl_throttled)
            return 0;
        if (current.dl_throttled)
            return 1;
        return hint->dl_next_release < current.dl_deadline;
    }

    a20_task_preemption_snapshot_t snapshot = {0};
    snapshot.candidate_policy = hint->policy;
    snapshot.candidate_priority = hint->priority;
    snapshot.candidate_deadline = hint->deadline;
    snapshot.current_valid = current.valid;
    snapshot.current_idle = current.idle;
    snapshot.current_running = current.running;
    snapshot.same_task = current.same_task;
    snapshot.current_policy = current.policy;
    snapshot.current_priority = current.priority;
    snapshot.current_deadline = current.eevdf_deadline;
    return a20_task_placement_should_preempt(&snapshot);
}

void proc_sched_kick_from_hint(const proc_wake_kick_t *kick,
                               uint64_t *remote_cpus,
                               uint64_t *priority_cpus)
{
    if (!kick || !kick->active)
        return;
    unsigned target_cpu = kick->cpu;
    int priority_preempt =
        proc_sched_should_preempt_hint(target_cpu, kick->task, &kick->hint);
    if (target_cpu != cpu_current_id()) {
        if (remote_cpus && target_cpu < 64) {
            *remote_cpus |= 1ULL << target_cpu;
            if (priority_preempt && priority_cpus)
                *priority_cpus |= 1ULL << target_cpu;
        } else {
            proc_sched_request_cpu(target_cpu, priority_preempt);
        }
    } else if (priority_preempt) {
        proc_sched_request_cpu(target_cpu, 1);
    }
}

int proc_sched_should_preempt_locked(task_t *t, unsigned cpu)
{
    if (!t || cpu >= CONFIG_NR_CPUS)
        return 0;
    sched_preempt_hint_t hint;
    proc_sched_capture_preempt_hint_locked(t, &hint);
    return proc_sched_should_preempt_hint(cpu, t, &hint);
}

void proc_sched_request_cpu(unsigned cpu, int priority)
{
    if (cpu >= CONFIG_NR_CPUS || !smp_cpu_is_online(cpu)) {
        __atomic_fetch_add(&sched_violations, 1, __ATOMIC_RELAXED);
        return;
    }

    proc_cpu_sched_t *state = &sched_cpu[cpu];
    __atomic_fetch_add(&state->requests, 1, __ATOMIC_RELAXED);
    if (priority)
        __atomic_fetch_add(&state->priority_requests, 1, __ATOMIC_RELAXED);

    unsigned already_pending =
        __atomic_exchange_n(&state->need_resched, 1, __ATOMIC_RELEASE);
    if (cpu == cpu_current_id() || already_pending)
        return;

    __atomic_fetch_add(&state->ipi_sent, 1, __ATOMIC_RELAXED);
    smp_send_reschedule(cpu);
}

void proc_sched_kick_cpu(unsigned cpu)
{
    proc_sched_request_cpu(cpu, 0);
}

void proc_sched_request_current(void)
{
    proc_sched_request_cpu(cpu_current_id(), 0);
}

void proc_sched_handle_reschedule_ipi(void)
{
    unsigned cpu = cpu_current_id();
    if (cpu >= CONFIG_NR_CPUS) {
        __atomic_fetch_add(&sched_violations, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_add(&sched_cpu[cpu].ipi_acks, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    smp_membarrier_ipi_ack(cpu);
}

/* Per-CPU jiffy accounting backing /proc/stat and /proc/<pid>/stat.  One
 * tick (10 ms) is charged per timer interrupt to the running context class:
 * idle task, user mode, or kernel mode.  Only the local CPU writes its own
 * slots; readers take benign races on 64-bit values.  The three classes are
 * interleaved per CPU rather than kept as three parallel arrays because a
 * timer interrupt writes one of them, and adjacent arrays put two CPUs'
 * hot counters on the same line. */
typedef struct __attribute__((aligned(64))) proc_cpu_ticks {
    uint64_t user;
    uint64_t system;
    uint64_t idle;
} proc_cpu_ticks_t;
static proc_cpu_ticks_t g_cpu_ticks[CONFIG_NR_CPUS];

void proc_get_cpu_times(unsigned cpu, uint64_t *user, uint64_t *system,
                        uint64_t *idle)
{
    if (!user || !system || !idle || cpu >= CONFIG_NR_CPUS)
        return;
    *user = __atomic_load_n(&g_cpu_ticks[cpu].user, __ATOMIC_RELAXED);
    *system = __atomic_load_n(&g_cpu_ticks[cpu].system, __ATOMIC_RELAXED);
    *idle = __atomic_load_n(&g_cpu_ticks[cpu].idle, __ATOMIC_RELAXED);
}

/*
 * Replenish SCHED_DEADLINE tasks whose next period has started.  The
 * throttle list is sorted by dl_period_start, so an exhausted task is only
 * looked at when its period boundary is due.  A task that is still current
 * keeps the CPU with a fresh budget; a READY task is put back on the EDF
 * ready list.  Called from the timer tick, before ordinary accounting.
 */
static void sched_dl_replenish(uint64_t now)
{
#ifdef CONFIG_MCU
    (void)now;   /* deadline class is not built into the MCU profile */
#else
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
        int kick = 0;
        uint64_t flags = RUNQ_LOCK_IRQ(cpu);
        proc_runq_t *rq = &sched_runq[cpu];
        while (rq->dl_throttled &&
               rq->dl_throttled->dl_period_start <= now) {
            task_t *t = rq->dl_throttled;
            dl_throttle_remove_locked(rq, t);
            do {
                t->dl_period_start += t->dl_period;
                t->dl_next_release += t->dl_period;
            } while (t->dl_period_start <= now);
            t->dl_remaining = t->dl_runtime;
            t->dl_throttled = 0;
            if (t->state == PROC_READY) {
                dl_ready_insert_locked(rq, t);
                t->on_rq = 1;
                __atomic_fetch_add(&rq->nr_running, 1, __ATOMIC_RELAXED);
                kick = 1;
            }
        }
        uint64_t next = rq->dl_throttled
                            ? rq->dl_throttled->dl_period_start
                            : 0;
        RUNQ_UNLOCK_IRQ(cpu, flags);
        if (next)
            sched_note_timer_deadline(next);
        if (kick)
            proc_sched_request_cpu(cpu, 1);
    }
#endif
}

void proc_sched_tick(int from_user)
{
    task_t *cur = proc_current();
    if (!cur)
        return;
    uint64_t now = timer_get_ticks();
    sched_dl_replenish(now);

    if (sched_task_dl(cur) && cur->state == PROC_RUNNING) {
        unsigned cpu = cpu_current_id();
        int exhausted = 0;
        uint64_t flags = spin_lock_irqsave(&cur->park_lock);
        if (!cur->dl_throttled && cur->dl_remaining) {
            if (now > cur->dl_next_release)
                cur->dl_overrun = 1;
            cur->dl_remaining--;
            exhausted = cur->dl_remaining == 0;
            if (exhausted) {
                cur->dl_throttled = 1;
                cur->dl_period_start += cur->dl_period;
                cur->dl_next_release += cur->dl_period;
            }
        }
        spin_unlock_irqrestore(&cur->park_lock, flags);
        if (exhausted && cpu < CONFIG_NR_CPUS) {
            uint64_t rf = RUNQ_LOCK_IRQ(cpu);
            dl_throttle_insert_locked(&sched_runq[cpu], cur);
            uint64_t next = cur->dl_period_start;
            RUNQ_UNLOCK_IRQ(cpu, rf);
            sched_note_timer_deadline(next);
            proc_sched_request_cpu(cpu, 1);
        }
    }
    proc_sched_expire_wait_timers(now);
    /* Load average must be sampled at the fixed tick rate: its EMAs decay
     * per window, so an opportunistic sample (as sched_scan_timers is)
     * would silently skew the 1/5/15-minute figures. */
    proc_loadavg_tick();
    /* Signal timers (SIGALRM alarms, POSIX compat timers) must fire on
     * deadline even when every task is asleep and no sched() pass runs. */
    if (proc_sched_timers_due(now))
        proc_sched_scan_signal_timers(now);
    unsigned tick_cpu = cpu_current_id();
    if (tick_cpu < CONFIG_NR_CPUS) {
        (void)sched_rt_throttled_local();
        if (cur->pid == 0)
            __atomic_fetch_add(&g_cpu_ticks[tick_cpu].idle, 1,
                               __ATOMIC_RELAXED);
        else if (from_user)
            __atomic_fetch_add(&g_cpu_ticks[tick_cpu].user, 1,
                               __ATOMIC_RELAXED);
        else
            __atomic_fetch_add(&g_cpu_ticks[tick_cpu].system, 1,
                               __ATOMIC_RELAXED);
    }
    if (from_user) {
        cur->total_time++;
        __atomic_fetch_add(&cur->utime_ticks, 1, __ATOMIC_RELAXED);
    } else if (cur->pid != 0) {
        __atomic_fetch_add(&cur->stime_ticks, 1, __ATOMIC_RELAXED);
    }
#if defined(CONFIG_ABI_LINUX) || defined(CONFIG_ABI_BOTH)
    /* ITIMER_VIRTUAL/ITIMER_PROF expiry is driven off these counters. */
    posix_itimer_cpu_tick(cur, from_user);
#endif
    if (cur->pid == 0 || cur->state != PROC_RUNNING)
        return;

    if (sched_task_rt(cur)) {
        /* RR accounting shares park_lock with remote sched_setscheduler so
         * its 64-bit timestamps cannot tear on ILP32 and policy transitions
         * cannot race a tick. */
        uint64_t flags = spin_lock_irqsave(&cur->park_lock);
        int rr_expired = rt_rr_account_task(cur, now);
        spin_unlock_irqrestore(&cur->park_lock, flags);
        if (rr_expired)
            proc_sched_request_cpu(cpu_current_id(), 0);
        return;
    }
    if (sched_task_dl(cur))
        return;

    eevdf_charge(&sched_runq[cpu_current_id()], cur, now);

    uint64_t slice = EEVDF_BASE_SLICE;
    if (slice == 0)
        slice = 1;
    if (now - cur->exec_start >= slice)
        proc_sched_request_cpu(cpu_current_id(), 0);
}

/* Sum of runnable tasks across online runqueues (used by the PSI tracker). */
uint64_t proc_runq_load_sum(void)
{
    uint64_t sum = 0;
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++)
        sum += __atomic_load_n(&sched_runq[cpu].nr_running, __ATOMIC_RELAXED);
    return sum;
}

int proc_sched_safe_point(void)
{
    unsigned cpu = cpu_current_id();
    if (cpu >= CONFIG_NR_CPUS)
        return 0;
    task_t *cur = proc_current();
    /* A cross-thread suspend is consumed even when no reschedule request is
     * pending: osThreadSuspend() must not wait for the next unrelated IPI. */
    if (cur && cur->suspend_pending && !cur->sched_lock_depth) {
        sched_suspend_current();
        return 1;
    }
    if (!__atomic_load_n(&sched_cpu[cpu].need_resched, __ATOMIC_ACQUIRE))
        return 0;
    /* osKernelLock(): a pending reschedule is deferred until the task drops
     * its last lock level.  The request survives in need_resched. */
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

    /* park_lock serializes this field with the wake/preemption paths and is
     * available on every architecture; the old arch_irq_save() pair only
     * exists on some 32-bit ports. */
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

    /* Dropping the last level is the release point: run the safe point here
     * so the deferred higher-priority task starts before the unlock syscall
     * returns to the caller. */
    if (previous != 0 && next == 0)
        (void)proc_sched_safe_point();
    return previous;
}

/* Stop the current task at a safe point.  Unlike job-control stop this must
 * not produce SIGCHLD or a continued report; resume is solely the paired
 * proc_sched_resume_task(). */
static void sched_suspend_current(void)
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
        /* Blocked/preparing: it is already not running.  The pending flag
         * makes the eventual wake publish STOPPED instead of READY. */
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
            uint32_t eligible = sched_task_cpu_mask(t);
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

/*
 * Kernel preemption decision point, called by the trap layer once an interrupt
 * it was handling is done and only if the interrupted context had interrupts
 * enabled.
 *
 * The resume path is the reason this needs no new assembly.  At the call site
 * the current task's kstack holds, from high to low:
 *
 *     [interrupted kernel frame]
 *     [CPU-pushed IRQ frame]
 *     [trap_context_t]
 *     [kernel_trap_handler() frame]  <- includes this call
 *     [proc_yield() / sched() frames]
 *
 * __switch() saves the callee-saved set plus rsp/ra/sstatus/rflags and parks
 * them at the bottom of that same stack.  When the task is later resumed, it
 * returns from sched(), unwinds proc_yield() and this function, returns from
 * kernel_trap_handler(), and lands in the arch interrupt epilogue, which
 * restores the CPU frame and iretq/sret/eret straight back into the code that
 * was interrupted.  Every frame it walks past is still on its own stack.
 *
 * The cost is a stack that is deeper than any voluntary sched() call chain
 * (the whole interrupt entry above), which is why KERNEL_STACK_SIZE has to
 * cover a full interrupt nest on top of the deepest kernel call.
 */
/* IRQ_RETURN_PREEMPT_WINDOW:
 *
 * This preemption point enables interrupts before it enters the scheduler, so
 * an interrupt can arrive inside the window.  If that interrupt reaches this
 * function again, the two windows nest on the same kernel stack, and a
 * level-triggered line that is still asserted (a device whose handler cannot
 * quiesce the source -- see IRQF_ONESHOT) can supply those interrupts
 * back-to-back until the stack overruns the saved task_context_t parked at
 * its bottom.  That is exactly how a storming INTx source corrupted unrelated
 * task state.
 *
 * One window per CPU at a time is enough: the outer attempt re-evaluates the
 * runqueue after the nested handler returns, so the nested attempt has no
 * decision of its own to make.  The flag is cleared again before __switch()
 * publishes a different stack, so whichever task runs next is free to
 * preempt at its own interrupt returns.
 */
#ifdef CONFIG_KERNEL_PREEMPT
static inline void sched_clear_irq_return_preempt(task_t *cur)
{
    uint64_t irq_f = arch_local_irq_save();
    unsigned cur_cpu = cpu_current_id();
    if (cur_cpu < CONFIG_NR_CPUS) {
        task_t *expected = cur;
        (void)__atomic_compare_exchange_n(&sched_cpu[cur_cpu].irq_return_preempt,
                                          &expected, NULL, 0,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    if (irq_f)
        arch_local_irq_enable();
}
#endif

void kernel_preempt_at_irq_return(void)
{
#ifdef CONFIG_KERNEL_PREEMPT
    if (!preempt_allowed())
        return;
    unsigned cpu = cpu_current_id();
    if (cpu >= CONFIG_NR_CPUS)
        return;
    if (!__atomic_load_n(&sched_cpu[cpu].need_resched, __ATOMIC_ACQUIRE))
        return;
    task_t *cur = proc_current();
    if (!cur || cur->pid == 0 || cur == proc_idle_task())
        return;
    if (cur->state != PROC_RUNNING)
        return;
    if (cur->sched_lock_depth)
        return;
    /*
     * A task freshly published by context_switch_locked() has not run
     * proc_task_first_entry() yet.  If the tick lands in the two-instruction
     * window inside __switch() where mstatus.MIE is already set but `ret` has
     * not executed, preempting here would strand the task: its saved context
     * is the switch frame, not a task frame, and the CPU keeps re-entering the
     * interrupt at the same PC.  Let it start first.
     */
    if (cur->first_kernel_entry)
        return;
    if (cur->suspend_pending) {
        task_t *expected = NULL;
        if (!__atomic_compare_exchange_n(&sched_cpu[cpu].irq_return_preempt, &expected,
                                         cur, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED))
            return;
        arch_local_irq_enable();
        sched_suspend_current();
        sched_clear_irq_return_preempt(cur);
        return;
    }
    /*
     * Nothing else is runnable, so the yield can only keep `cur`.  Skipping
     * it keeps the IRQ handler shorter than the tick period on slow MCUs.
     */
    if (proc_runq_load_sum() == 0)
        return;
    {
        task_t *expected = NULL;
        if (!__atomic_compare_exchange_n(&sched_cpu[cpu].irq_return_preempt, &expected,
                                         cur, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED))
            return;
    }
    a20_perf_count(A20_PERF_KERNEL_PREEMPTS);
    /* sched()'s slow helpers (bottom halves, zombie reaping, the timer scan)
     * reach code that expects interrupts on, so hand them a CPU with
     * interrupts on rather than resuming into them masked. */
    arch_local_irq_enable();
    proc_yield();
    sched_clear_irq_return_preempt(cur);
#endif
}

static void sched_consume_resched(unsigned cpu)
{
    if (cpu >= CONFIG_NR_CPUS)
        return;
    if (__atomic_exchange_n(&sched_cpu[cpu].need_resched, 0,
                            __ATOMIC_ACQ_REL))
        __atomic_fetch_add(&sched_cpu[cpu].consumed, 1,
                           __ATOMIC_RELAXED);
}

/* Called only by the local idle task with IRQs disabled. The runqueue lock
 * closes the check-to-sleep window against remote enqueue: an enqueue after
 * this snapshot must send a reschedule IPI before the target can remain idle.
 */
int proc_sched_idle_prepare(void)
{
    unsigned cpu = cpu_current_id();
    if (cpu >= CONFIG_NR_CPUS || arch_irqs_enabled())
        return 0;

    uint64_t rf = RUNQ_LOCK_IRQ(cpu);
    int rt_throttled = sched_rt_account_locked(&sched_runq[cpu], timer_get_ticks());
    int idle = (rt_queues_empty(&sched_runq[cpu]) || rt_throttled) &&
               sched_runq[cpu].eevdf_root == NULL &&
               !__atomic_load_n(&sched_cpu[cpu].need_resched,
                                __ATOMIC_ACQUIRE);
    RUNQ_UNLOCK_IRQ(cpu, rf);

    if (idle && proc_sched_timers_due(timer_get_ticks()))
        idle = 0;
    return idle;
}

void proc_sched_diag_snapshot(proc_sched_diag_t *diag)
{
    if (!diag)
        return;
    memset(diag, 0, sizeof(*diag));
    diag->runqueue_migrations =
        __atomic_load_n(&sched_runqueue_migrations, __ATOMIC_RELAXED);
    diag->scheduler_violations =
        __atomic_load_n(&sched_violations, __ATOMIC_RELAXED);
    diag->runqueue_local_picks = 0;
    diag->runqueue_empty_picks = 0;
    diag->runqueue_parallel_pick_peak =
        __atomic_load_n(&sched_pick_parallel.peak, __ATOMIC_RELAXED);
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
        diag->runqueue_local_picks +=
            __atomic_load_n(&sched_pick[cpu].picks, __ATOMIC_RELAXED);
        diag->runqueue_empty_picks +=
            __atomic_load_n(&sched_pick[cpu].empty_picks, __ATOMIC_RELAXED);
        proc_runq_t *rq = &sched_runq[cpu];
        proc_cpu_sched_t *state = &sched_cpu[cpu];
        diag->runqueue_lock_acquires +=
            __atomic_load_n(&rq->lock_acquires, __ATOMIC_RELAXED);
        diag->runqueue_lock_contentions +=
            __atomic_load_n(&rq->lock_contentions, __ATOMIC_RELAXED);
        diag->resched_requests +=
            __atomic_load_n(&state->requests, __ATOMIC_RELAXED);
        diag->resched_priority_requests +=
            __atomic_load_n(&state->priority_requests, __ATOMIC_RELAXED);
        diag->resched_ipi_sent +=
            __atomic_load_n(&state->ipi_sent, __ATOMIC_RELAXED);
        diag->resched_ipi_acks +=
            __atomic_load_n(&state->ipi_acks, __ATOMIC_RELAXED);
        diag->resched_consumed +=
            __atomic_load_n(&state->consumed, __ATOMIC_RELAXED);
        diag->resched_pending +=
            !!__atomic_load_n(&state->need_resched, __ATOMIC_ACQUIRE);
    }
}

/*
 * Debug-only membership probe: the task sits in exactly one queue, chosen by
 * its policy, so a keyed tree search (EEVDF) or per-priority list walk (RT)
 * is sufficient; keys of queued tasks are immutable until dispatch.
 */
static int sched_runq_contains_locked(proc_runq_t *rq, task_t *t)
{
    if (sched_task_dl(t)) {
        for (task_t *it = rq->dl_ready; it; it = it->dl_ready_next)
            if (it == t)
                return 1;
        return 0;
    }
    if (sched_task_rt(t)) {
        for (proc_rt_node_t *it = rq->rt_q[rt_prio_slot(t->priority)].head;
             it; it = it->next) {
            if (it == &t->rt_node)
                return 1;
        }
        return 0;
    }
    return a20_eevdf_tree_contains(rq->eevdf_root, &t->eevdf_node) != 0;
}

/*
 * The cross-runqueue scan below takes every runqueue lock and walks every
 * queue, which costs NR_CPUS lock round trips at each of the two dozen places
 * that assert a task invariant.  CONFIG_DEBUG_SCHED_STATE is on for any
 * -DDEBUG build, and the benchmark profile is a -DDEBUG build, so leaving the
 * scan under that switch means the profile measures the assertion rather than
 * the scheduler.  Opt in by name instead: bring-up runs that want the
 * invariant checked have to ask for it.
 */
#ifndef CONFIG_SCHED_MEMBERSHIP_CHECK
#define CONFIG_SCHED_MEMBERSHIP_CHECK 0
#endif

void proc_sched_assert_task_locked(task_t *t)
{
#if CONFIG_DEBUG_SCHED_STATE
    if (!t)
        return;
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    /* A local yield may publish READY while preserving a PREPARING token.
     * The task remains runnable and will consume that token after dispatch. */
    if (t->park_state == PROC_PARK_PREPARING &&
        t->state != PROC_RUNNING && t->state != PROC_READY)
        panic("sched invariant: pid=%d preparing state=%d", t->pid, t->state);
    if (t->park_state == PROC_PARK_PARKED &&
        t->state != PROC_BLOCKED)
        panic("sched invariant: pid=%d parked state=%d", t->pid, t->state);

    unsigned memberships = 0;
    uint64_t membership_cpus = 0;
#if CONFIG_SCHED_MEMBERSHIP_CHECK
    /*
     * Take a stable cross-runqueue snapshot. A picker needs no task lock,
     * so checking one queue at a time would race with a dequeue between the
     * scan and the final on_rq read and report a false invariant failure.
     * No scheduler path holds two runqueue locks, so CPU order is deadlock-free.
     */
    uint64_t rq_flags[CONFIG_NR_CPUS];
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
        rq_flags[cpu] = RUNQ_LOCK_IRQ(cpu);
    }
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
        if (sched_runq_contains_locked(&sched_runq[cpu], t)) {
            memberships++;
            if (cpu < 64)
                membership_cpus |= 1ULL << cpu;
        }
    }
#endif
    int on_rq = t->on_rq;
    int dispatching = t->dispatching;
    int on_cpu = t->on_cpu;
    unsigned owner_cpu = t->owner_cpu;
    int state = t->state;
#if CONFIG_SCHED_MEMBERSHIP_CHECK
    unsigned task_cpu = t->cpu_id;
    for (unsigned cpu = CONFIG_NR_CPUS; cpu > 0; cpu--)
        RUNQ_UNLOCK_IRQ(cpu - 1, rq_flags[cpu - 1]);
    if (on_rq && state != PROC_READY)
        panic("sched invariant: pid=%d on_rq state=%d task_cpu=%u queues=0x%lx caller=0x%lx",
              t->pid, state, task_cpu, (unsigned long)membership_cpus,
              (unsigned long)caller);
    if ((state == PROC_BLOCKED || state == PROC_RUNNING ||
         state == PROC_STOPPED || state == PROC_ZOMBIE ||
         state == PROC_UNUSED) && on_rq)
        panic("sched invariant: pid=%d non-ready state=%d queued",
              t->pid, state);
    if (memberships > 1 || (!!on_rq != (memberships == 1)))
        panic("sched invariant: pid=%d on_rq=%d memberships=%u",
              t->pid, on_rq, memberships);
    if (on_rq &&
        (task_cpu >= 64 || membership_cpus != (1ULL << task_cpu)))
        panic("sched invariant: pid=%d cpu_id=%u membership_cpus=0x%lx",
              t->pid, task_cpu, (unsigned long)membership_cpus);
#else
    (void)caller;
    (void)memberships;
    (void)membership_cpus;
#endif
    if (on_rq && (dispatching || on_cpu))
        panic("sched invariant: pid=%d on_rq=%d dispatching=%d on_cpu=%d",
              t->pid, on_rq, dispatching, on_cpu);
    if (dispatching && on_cpu)
        panic("sched invariant: pid=%d dispatching and on_cpu owner=%u",
              t->pid, owner_cpu);
    if (dispatching && state != PROC_READY)
        panic("sched invariant: pid=%d dispatching state=%d owner=%u",
              t->pid, state, owner_cpu);
    if (!!(dispatching || on_cpu) != (owner_cpu != PROC_CPU_NONE))
        panic("sched invariant: pid=%d dispatching=%d on_cpu=%d owner=%u",
              t->pid, dispatching, on_cpu, owner_cpu);
    if ((dispatching || on_cpu) && owner_cpu >= CONFIG_NR_CPUS)
        panic("sched invariant: pid=%d invalid owner=%u",
              t->pid, owner_cpu);
    if (state == PROC_RUNNING && t != proc_idle_task() && !on_cpu)
        panic("sched invariant: running pid=%d without cpu ownership",
              t->pid);
    if (state == PROC_UNUSED && (on_rq || dispatching || on_cpu))
        panic("sched invariant: unused pid=%d rq=%d dispatch=%d cpu=%d",
              t->pid, on_rq, dispatching, on_cpu);
#else
    (void)t;
#endif
}

void proc_sched_task_snapshot_locked(task_t *t,
                                     proc_sched_task_snapshot_t *snapshot)
{
    if (!snapshot)
        return;
    memset(snapshot, 0, sizeof(*snapshot));
    if (!t)
        return;

    uint64_t rq_flags[CONFIG_NR_CPUS];
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++)
        rq_flags[cpu] = RUNQ_LOCK_IRQ(cpu);

    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
        if (sched_runq_contains_locked(&sched_runq[cpu], t)) {
            snapshot->memberships++;
            if (cpu < 64)
                snapshot->cpu_mask |= 1ULL << cpu;
        }
    }
    snapshot->on_rq = t->on_rq;
    snapshot->dispatching = t->dispatching;
    snapshot->on_cpu = t->on_cpu;
    snapshot->state = t->state;
    snapshot->owner_cpu = t->owner_cpu;
    snapshot->cpu_id = t->cpu_id;

    for (unsigned cpu = CONFIG_NR_CPUS; cpu > 0; cpu--)
        RUNQ_UNLOCK_IRQ(cpu - 1, rq_flags[cpu - 1]);
}

void proc_make_ready(task_t *t)
{
    if (!t)
        return;

    unsigned target_cpu = cpu_current_id();
    /* D: the state transition, the park wake and the runqueue publication are
     * one critical section on the target task's park_lock.  park_lock ->
     * runq_lock is the documented order (INV-P2), so proc_runq_enqueue_locked()
     * nests safely here. */
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    if (t->state == PROC_UNUSED || t->state == PROC_ZOMBIE) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        return;
    }
    /* A newly published task starts out PROC_BLOCKED, just like a task that
     * is being woken.  Unlike a normal wake, its inherited cpu_id is only an
     * initialization hint: choose its first runqueue from the effective CPU
     * mask and current load when it first becomes runnable.  Capture this
     * before EVENT_READY advances PUBLISHED to RUNNABLE; later wakeups must
     * retain their existing CPU-affinity behavior. */
    int first_ready = t->lifecycle_phase == PROC_TASK_PHASE_PUBLISHED;
    if (proc_task_lifecycle_advance(t, PROC_TASK_EVENT_READY) < 0) {
        spin_unlock_irqrestore(&t->park_lock, flags);
        panic("proc_make_ready: invalid task lifecycle pid=%d phase=%u",
              t->pid, t->lifecycle_phase);
    }
    if (t->park_state == PROC_PARK_PREPARING ||
        t->park_state == PROC_PARK_PARKED) {
        proc_wake_kick_t kick;
        (void)proc_try_wake_locked_kick(t, t->wait_seq, PROC_WAKE_EVENT, &kick);
        spin_unlock_irqrestore(&t->park_lock, flags);
        if (kick.active)
            proc_sched_kick_from_hint(&kick, NULL, NULL);
        return;
    }

    /*
     * A remote RUNNING task is already making progress and must not be
     * converted to READY behind its owner CPU. The local current task reaches
     * this path for yield and publishes READY without becoming queueable until
     * switch completion.
     */
    if (t->state == PROC_RUNNING &&
        (t != proc_current() || !t->on_cpu ||
         __atomic_load_n(&t->owner_cpu, __ATOMIC_RELAXED) !=
             cpu_current_id())) {
        proc_sched_assert_task_locked(t);
        spin_unlock_irqrestore(&t->park_lock, flags);
        return;
    }

    int was_blocked = t->state == PROC_BLOCKED;
    if (t->state != PROC_READY)
        t->state = PROC_READY;
    if (t->on_cpu) {
        t->cpu_id = __atomic_load_n(&t->owner_cpu, __ATOMIC_RELAXED);
    } else if (!__atomic_load_n(&t->dispatching, __ATOMIC_RELAXED) &&
               !__atomic_load_n(&t->on_rq, __ATOMIC_RELAXED)) {
        if (first_ready || !was_blocked)
            proc_sched_set_task_cpu_locked(t, proc_sched_select_cpu_locked(t));
    }
    target_cpu = t->cpu_id;
    /* A runtime-exhausted deadline task is already on the throttle list; it
     * becomes runnable again only when sched_dl_replenish() moves it back. */
    if (sched_task_dl(t) && t->dl_throttled) {
        proc_sched_assert_task_locked(t);
        spin_unlock_irqrestore(&t->park_lock, flags);
        return;
    }
    int queued = proc_runq_enqueue_locked(t);
    sched_preempt_hint_t hint = {0};
    if (queued)
        proc_sched_capture_preempt_hint_locked(t, &hint);
    proc_sched_assert_task_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);

    if (queued) {
        int priority_preempt = proc_sched_should_preempt_hint(target_cpu, t, &hint);
        if (target_cpu != cpu_current_id() || priority_preempt)
            proc_sched_request_cpu(target_cpu, priority_preempt);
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
    /*
     * D: only this task's park_lock is held here.  The child-waiter wake walks
     * the global list and takes each candidate's park_lock, so it runs after
     * this lock is released rather than nested inside it -- nesting two task
     * park_locks here would need INV-P3 address ordering with an unbounded
     * candidate set, and the wake is a best-effort notification anyway.
     */
    uint64_t flags = spin_lock_irqsave(&t->park_lock);
    /*
     * SIGCONT generation publishes a persistent pending marker before it
     * attempts to resume STOPPED.  If it raced the stop transition and found
     * the task still RUNNING, consume that fact here by declining to publish
     * STOPPED.
     */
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
        task_t *parent = t->parent;
        if (parent && !group_stop) {
            int pstate = proc_task_state_get(parent);
            if (pstate != PROC_UNUSED && pstate != PROC_ZOMBIE) {
                wake_for = parent;
                if (!signal_task_sigchld_no_cldstop(parent))
                    notify_parent = proc_get(parent);
            }
        }
        proc_sched_assert_task_locked(t);
    }
    spin_unlock_irqrestore(&t->park_lock, flags);

    if (group_stop)
        signal_group_stop_completed(t, exit_code);
    if (wake_for)
        proc_wake_child_waiters(wake_for);
    if (notify_parent) {
        (void)signal_send(notify_parent->pid, SIGCHLD);
        proc_put(notify_parent);
    }
    sched();
}

/*
 * Debug-stop transition (kernel/proc/debug.c ptrace semantics), tracee
 * context.  Same STOPPED publication as proc_sched_stop_current() but the
 * caller first publishes the observer-visible fields (ptrace_stop_active
 * etc.), so wait4 can report the stop even without WUNTRACED, and the
 * stop is cleared again on resume.  Returns 0 after resume, -EINTR if a
 * fatal signal or an inconsistent state raced the stop.
 */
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
    task_t *parent = t->parent;
    if (parent) {
        int pstate = proc_task_state_get(parent);
        if (pstate != PROC_UNUSED && pstate != PROC_ZOMBIE) {
            wake_for = parent;
            if (!signal_task_sigchld_no_cldstop(parent))
                notify_parent = proc_get(parent);
        }
    }
    proc_sched_assert_task_locked(t);
    spin_unlock_irqrestore(&t->park_lock, flags);

    if (wake_for)
        proc_wake_child_waiters(wake_for);
    if (notify_parent) {
        (void)signal_send(notify_parent->pid, SIGCHLD);
        proc_put(notify_parent);
    }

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
    /* SIGCONT must not override an explicit CMSIS suspend.  Fatal signals
     * still pass report_continued == 0 and may remove the task normally. */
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

        if (report_continued) {
            task_t *parent = t->parent;
            if (parent) {
                int pstate = proc_task_state_get(parent);
                if (pstate != PROC_UNUSED && pstate != PROC_ZOMBIE) {
                    wake_for = parent;
                    if (!signal_task_sigchld_no_cldstop(parent))
                        notify_parent = proc_get(parent);
                }
            }
        }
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


/* Enqueue a task onto its CPU's runqueue.  Caller must hold the task's
 * park_lock (which is what makes park_lock -> runq_lock legal here).
 * Returns the task's ->on_rq as it stands when this call returns, read under
 * the runqueue lock on the paths where that lock is held: the caller used to
 * re-read ->on_rq after the call with a relaxed atomic load, which is both an
 * unsynchronised read of a runq-owned field (INV-P4b) and, at this call
 * site's position in proc_make_ready(), a construct GCC's -Waccess pass
 * rejects outright ("__atomic_load_4 writing 4 bytes into a region of size 0"
 * once the callee is inlined and proc_make_ready is split into .part.0).
 * Taking the value from inside the lock removes both problems; the only
 * out-of-lock read left is the early-out below, which stays an explicit
 * relaxed atomic read exactly as INV-P4b requires. */
int proc_runq_enqueue_locked(task_t *t) {
    /* A NULL task has no ->on_rq to read, so it answers "not queued"
     * directly.  Folding NULL into the early-out below instead would make the
     * relaxed load itself conditional on t being non-NULL, and that is the
     * shape the LoongArch -Waccess pass rejects when the callee is inlined
     * into proc_make_ready.part.0 ("__atomic_load_4 writing 4 bytes into a
     * region of size 0", destination object at address zero). */
    if (!t)
        return 0;
    if (t == proc_idle_task() || t->state != PROC_READY)
        return __atomic_load_n(&t->on_rq, __ATOMIC_RELAXED);
    if (sched_task_dl(t) && t->dl_throttled)
        return 0;

    unsigned cpu = t->cpu_id < CONFIG_NR_CPUS ? t->cpu_id : cpu_current_id();

    uint64_t rf = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];

    if (t->on_rq || t->dispatching || t->on_cpu) {
        int was_queued = t->on_rq;
        RUNQ_UNLOCK_IRQ(cpu, rf);
        return was_queued;
    }
#if CONFIG_DEBUG_SCHED_STATE
    if (t->owner_cpu != PROC_CPU_NONE)
        panic("runq enqueue: pid=%d unowned with owner=%u",
              t->pid, t->owner_cpu);
#endif

    int q = sched_task_dl(t) ? 2 : (sched_task_rt(t) ? 0 : EEVDF_LEVEL);
    if (!proc_get(t)) {
        RUNQ_UNLOCK_IRQ(cpu, rf);
        return 0;
    }
    t->sched_level = q;
    t->cpu_id = cpu;
    t->ready_since = timer_get_ticks();
    if (q == 2)
        dl_ready_insert_locked(rq, t);
    else if (q == 0)
        rt_enqueue_locked(rq, t);
    else
        eevdf_insert_locked(rq, t);
    t->on_rq = 1;
    __atomic_fetch_add(&rq->nr_running, 1, __ATOMIC_RELAXED);
    RUNQ_UNLOCK_IRQ(cpu, rf);
    return 1;
}

/* Remove a queued task.  Caller must hold the task's park_lock. */
void proc_runq_remove_locked(task_t *t) {
    if (sched_runq_detach_locked(t)) proc_put(t);
}

/* Drop a deadline task's admission and throttle-list membership.  Called
 * from task destruction while park_lock is held (park_lock -> runq_lock). */
void proc_sched_dl_release(task_t *t)
{
    if (!t || !t->dl_admitted)
        return;
    unsigned cpu = t->cpu_id < CONFIG_NR_CPUS ? t->cpu_id : cpu_current_id();
    uint64_t flags = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];
    if (t->dl_throttled)
        dl_throttle_remove_locked(rq, t);
    if (rq->dl_bw)
        rq->dl_bw = rq->dl_bw > dl_bw_units(t->dl_runtime, t->dl_period)
                        ? rq->dl_bw - dl_bw_units(t->dl_runtime, t->dl_period)
                        : 0;
    t->dl_throttled = 0;
    t->dl_admitted = 0;
    RUNQ_UNLOCK_IRQ(cpu, flags);
}

/*
 * Idle-task stealing: when the local runqueue is empty, pull a runnable task
 * from a remote CPU's runqueue so idle CPUs keep absorbing load (prevents
 * persistent per-CPU imbalance under bursty wakeups, e.g. Cargo spawning many
 * compiler threads).  The local runqueue lock is already held; each remote
 * queue is tried non-blockingly so an idle CPU never waits on a busy one.
 * The stolen runqueue reference is transferred to the local dispatch without
 * a put/get gap, matching the migration protocol.  Only EEVDF (normal) tasks
 * are stolen: RT tasks are deliberately placed by the wakeup path and must
 * not be yanked off their target CPU by an idle peer (keeps sched_setaffinity
 * and wake-affinity placement deterministic).  We prefer the least-urgent task
 * (latest EEVDF deadline) so the remote keeps its hot work.
 */
static task_t *sched_runq_steal_locked(proc_runq_t *lrq, unsigned local)
{
    (void)lrq;
    for (unsigned remote = 0; remote < CONFIG_NR_CPUS; remote++) {
        if (remote == local || !smp_cpu_is_online(remote))
            continue;
        proc_runq_t *rrq = &sched_runq[remote];
        /* This is only a hint to avoid an empty-queue lock round trip. Like
         * trylock and the later scan, it may miss a concurrent enqueue; the
         * waker/rescheduler or a later idle pass will check that work again. */
        if (__atomic_load_n(&rrq->nr_running, __ATOMIC_RELAXED) == 0)
            continue;
        uint64_t rrf = 0;
        if (!spin_trylock_irqsave(&rrq->lock, &rrf))
            continue;

        /* nr_running counts queued tasks, excluding the current task. One
         * queued task behind a non-idle current is already a surplus. Keep a
         * lone task on an idle remote, and retain the affinity/RT checks below.
         * The current-slot snapshot is only a balancing hint. */
        unsigned queued = __atomic_load_n(&rrq->nr_running, __ATOMIC_RELAXED);
        if (!rrq->eevdf_last || (queued < 2 && proc_cpu_is_idle(remote))) {
            spin_unlock_irqrestore(&rrq->lock, rrf);
            continue;
        }
        task_t *t = rrq->eevdf_last;
        if (!t || t->state != PROC_READY || !t->on_rq ||
            __atomic_load_n(&t->on_cpu, __ATOMIC_RELAXED) ||
            __atomic_load_n(&t->dispatching, __ATOMIC_RELAXED) ||
            !t->kstack || t->cg_throttled ||
            !(sched_task_cpu_mask(t) & (1U << local))) {
            spin_unlock_irqrestore(&rrq->lock, rrf);
            continue;
        }

        eevdf_remove_locked(rrq, t);
        sched_runq_eevdf_del_weight(rrq, t);
        t->on_rq = 0;
        t->ready_since = 0;
        if (__atomic_load_n(&rrq->nr_running, __ATOMIC_RELAXED) > 0)
            __atomic_fetch_sub(&rrq->nr_running, 1, __ATOMIC_RELAXED);
        /* Transfer ownership before releasing the source queue. A waker
         * must never observe an unqueued task without a dispatch owner:
         * it could enqueue a second copy during that gap. Both source and
         * destination queues are locked until this publication is complete. */
        proc_sched_set_task_cpu_locked(t, local);
        t->dispatching = 1;
        t->owner_cpu = local;
        spin_unlock_irqrestore(&rrq->lock, rrf);
        __atomic_fetch_add(&sched_runqueue_migrations, 1, __ATOMIC_RELAXED);
        return t;
    }
    return NULL;
}

/*
 * SCHED_LOCAL_PICK_LOCK_SPLIT_BEGIN
 *
 * Pick the next task and transfer on_rq -> dispatching using only the current
 * CPU's runqueue lock. Queue membership, cpu_id, and the dispatch owner are
 * published as one local critical section.  The caller acquires the selected
 * task's park_lock only after this function returns, to validate
 * current-versus-next and publish the context switch.  A path holding a
 * runqueue lock must never acquire a park_lock (INV-P4b).
 */
static task_t *sched_runq_pick_local(int *rt_throttled_out)
{
    unsigned cpu = cpu_current_id();
    task_t *picked = NULL;
    unsigned long active = __atomic_add_fetch(&sched_pick_parallel.active, 1,
                                              __ATOMIC_ACQ_REL);
    unsigned long peak =
        __atomic_load_n(&sched_pick_parallel.peak, __ATOMIC_RELAXED);
    while (active > peak &&
           !__atomic_compare_exchange_n(&sched_pick_parallel.peak,
                                        &peak, active, 0,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
    __atomic_fetch_add(&sched_pick[cpu].picks, 1, __ATOMIC_RELAXED);

    uint64_t rf = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];

    uint64_t rt_now = 0;
    int rt_now_valid = 0;
    int rt_throttled = 0;
    for (;;) {
        task_t *t = NULL;
        int q = -1;

        task_t *dl = rq->dl_ready;
        task_t *rt = NULL;
        if (dl) {
            t = dl;
            q = 2;
        } else {
            task_t *cur = proc_current();
            if (!sched_rt_bitmap_empty(rq->rt_bitmap) ||
                rq->rt_bandwidth.used != 0 ||
                (cur && cur->pid && sched_task_rt(cur))) {
                if (!rt_now_valid) {
                    rt_now = timer_get_ticks();
                    rt_now_valid = 1;
                }
                rt = sched_rt_controller_pick_locked(rq, rt_now,
                                                     &rt_throttled);
            }
        }
        if (t) {
            /* EDF head already selected. */
        } else if (rt) {
            t = rt;
            q = 0;
        } else if (rq->eevdf_root) {
            /* Earliest eligible virtual deadline: prune ineligible subtrees
             * via the subtree-min vruntime augmentation; when nothing is
             * eligible, keep the earliest deadline as a progress fallback. */
            t = eevdf_pick_eligible_locked(rq);
            if (!t)
                t = rq->eevdf_first;
            if (t && !cluster_ssi_task_allowed(t)) {
                /* Leave frozen siblings linked, with their queue references.
                 * Search by deadline without removing any blocked candidate. */
                eevdf_node_t *node = rq->eevdf_first ? &rq->eevdf_first->eevdf_node : NULL;
                t = NULL;
                while (node) {
                    task_t *candidate = node->owner;
                    if (cluster_ssi_task_allowed(candidate)) { t = candidate; break; }
                    if (node->right) {
                        node = node->right;
                        while (node->left) node = node->left;
                    } else {
                        while (node->parent && node == node->parent->right) node = node->parent;
                        node = node->parent;
                    }
                }
            }
            q = EEVDF_LEVEL;
        }
        if (!t)
            break;

        if (q == 2) {
            dl_ready_remove_locked(rq, t);
        } else if (q != 0) {
            eevdf_remove_locked(rq, t);
            sched_runq_eevdf_del_weight(rq, t);
        }
        t->on_rq = 0;
        t->ready_since = 0;
        if (__atomic_load_n(&rq->nr_running, __ATOMIC_RELAXED) > 0)
            __atomic_fetch_sub(&rq->nr_running, 1, __ATOMIC_RELAXED);

        if (t != proc_idle_task() && t->state == PROC_READY && t->kstack
            && !t->cg_throttled) {
            t->dispatching = 1;
            t->owner_cpu = cpu;
            picked = t;
            break;
        }
        /* The removed runqueue reference was not transferred to dispatch. */
        proc_put(t);
    }

    if (!picked)
        picked = sched_runq_steal_locked(rq, cpu);

    if (!picked)
        __atomic_fetch_add(&sched_pick[cpu].empty_picks, 1, __ATOMIC_RELAXED);
    /* Return the RT budget snapshot collected by this pick's locked account.
     * sched() calls this helper with IRQs disabled and consumes the snapshot
     * without relocking or reading the timer again. The public wrapper keeps
     * the old picker IRQ behavior for callers with IRQs enabled. */
    if (rt_throttled_out)
        *rt_throttled_out = rt_throttled;
    RUNQ_UNLOCK_IRQ(cpu, rf);
    __atomic_fetch_sub(&sched_pick_parallel.active, 1, __ATOMIC_RELEASE);
    return picked;
}

task_t *proc_runq_pick_local(void)
{
    return sched_runq_pick_local(NULL);
}
/* SCHED_LOCAL_PICK_LOCK_SPLIT_END */

/*
 * Reverse an unpublished on_rq -> dispatching transfer. This is needed when a
 * yielding current task still strictly outranks the selected task: the old
 * stack cannot relinquish CPU ownership before the replacement stack runs, so
 * retaining the current task avoids exposing a lower-priority interval.
 * Caller holds the task's park_lock (park_lock -> runq_lock) and the dispatch
 * reference becomes the runqueue reference again without a put/get gap.
 */
static void sched_runq_unpick_locked(task_t *t)
{
    if (!t || !t->dispatching || t->on_rq || t->on_cpu ||
        t->owner_cpu >= CONFIG_NR_CPUS) {
        __atomic_fetch_add(&sched_violations, 1, __ATOMIC_RELAXED);
        return;
    }

    unsigned cpu = t->owner_cpu;
    uint64_t rf = RUNQ_LOCK_IRQ(cpu);
    proc_runq_t *rq = &sched_runq[cpu];
    int q = sched_task_dl(t) ? 2
                             : (sched_task_rt(t) ? 0
                                                 : sched_level_clamp(t->sched_level));
    t->dispatching = 0;
    t->owner_cpu = PROC_CPU_NONE;
    if (t->state != PROC_READY || !t->kstack) {
        /* Exit/stop can win after the pick. Cancel the dispatch reference
         * instead of leaving the task permanently marked as selected. */
        RUNQ_UNLOCK_IRQ(cpu, rf);
        proc_put(t);
        return;
    }
    t->cpu_id = cpu;
    t->sched_level = q;
    t->ready_since = timer_get_ticks();
    if (q == 2)
        dl_ready_insert_locked(rq, t);
    else if (q == 0)
        rt_enqueue_locked(rq, t);
    else
        eevdf_insert_locked(rq, t);
    t->on_rq = 1;
    __atomic_fetch_add(&rq->nr_running, 1, __ATOMIC_RELAXED);
    RUNQ_UNLOCK_IRQ(cpu, rf);
}


/* Scan for reapable zombies.  sched() calls this whenever
 * proc_sched_note_zombie() has fired, so it is on the context-switch path even
 * though a pass only runs when there is something to collect.
 *
 * Safely reaps orphaned zombies (parent=idle, ppid=0, CLONE_THREAD,
 * or SIGCHLD ignored).  The walk holds tasklist_lock for list membership and
 * takes each candidate's park_lock to read its state (INV-P5: tasklist_lock
 * alone would give the ->state read no synchronisation relationship at all).
 * proc_wait4() contends on the same tasklist_lock for the same reason it used
 * to contend on proc_lock.
 *
 * Repeat only when a pass filled the batch.  A zombie left behind was rejected
 * on parent, SIGCHLD, or thread-group liveness, and every event that can later
 * satisfy one of those announces itself through proc_sched_note_zombie(), so
 * the second full walk that reaping anything at all used to force bought
 * nothing.
 */
void sched_reap_zombies(void)
{
    task_t *to_reap[SCHED_REAP_BATCH];
    int count;

    do {
        count = 0;
        uint64_t flags = spin_lock_irqsave(&tasklist_lock);
        task_t *current = proc_current();
        for (task_t *t = proc_first_task_locked(); t; t = proc_next_task_locked(t)) {
            /* PROC_ZOMBIE is a terminal state: an acquire load filters out all
             * live tasks without taking t->park_lock or scanning per-CPU slots
             * while holding tasklist_lock. */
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
            /* The thread-group liveness probe samples each member's park_lock
             * one at a time, so it runs with no task lock held here -- nesting
             * it inside t->park_lock would order two task locks outside
             * INV-P3. */
            if (reap && !proc_tg_group_dead_locked(t))
                reap = 0;   /* leader still has live member threads */
            if (reap && count < (int)(sizeof(to_reap) / sizeof(to_reap[0]))) {
                task_t *owned = proc_get(t);
                if (owned)
                    to_reap[count++] = owned;
            }
        }

        /* Reserve and detach the zombies while still holding tasklist_lock.
         * Nodes are unlinked here so proc_destroy_detached_task() skips
         * reacquiring tasklist_lock completely. */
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

/*
 * Publish the switch of the CPU from prev to @next.
 *
 * LOCKING (docs/zh/roadmap/lock-serialization-split.md §1.2 INV-P1/P3/P4a):
 * The publication no longer takes any global lock.  It is split into three
 * single-task-lock windows on this CPU only:
 *
 *   1. g_cpu_switch_out[cpu] -> pending->park_lock, finishing a predecessor
 *      left behind by an earlier switch on this CPU (A');
 *   2. next->park_lock, publishing dispatching -> on_cpu for the incoming task;
 *   3. after __switch() on the new stack, old->park_lock under
 *      g_cpu_switch_out[cpu], releasing the outgoing ownership.
 *
 * No two task park_locks are ever held at once here, so INV-P3's address
 * ordering has no window to order in this path; it applies to the lifecycle
 * paths that do nest them.  Lock order is g_cpu_switch_out[cpu] -> park_lock
 * -> runq_lock, and the pick side never takes park_lock (INV-P4b).
 */
/* SCHED_SWITCH_PATH_BEGIN */
static void sched_validate_next_stack(task_t *next)
{
    if (next->pid == 0)
        return;
    uintptr_t kc = (uintptr_t)next->kstack;
    uintptr_t kb = (uintptr_t)next->kstack_base;
    if (!kb || kc < kb || kc - kb > KERNEL_STACK_SIZE - sizeof(task_context_t))
        panic("context switch: next pid=%d kstack=0x%lx base=%p outside kernel stack",
              next->pid, (unsigned long)kc, next->kstack_base);
    uintptr_t ksp = arch_task_context_resume_sp((task_context_t *)kc);
    int sp_valid = ksp >= kb && ksp - kb <= KERNEL_STACK_SIZE;
#ifdef ARCH_TASK_EXTRA_RESUME_STACK_VALID
    if (!sp_valid)
        sp_valid = ARCH_TASK_EXTRA_RESUME_STACK_VALID(next, ksp);
#endif
    if (!sp_valid)
        panic("context switch: next pid=%d saved sp=0x%lx kstack=0x%lx base=%p",
              next->pid, (unsigned long)ksp, (unsigned long)kc, next->kstack_base);
}

static void sched_charge_outgoing(task_t *prev, task_t *next,
                                  unsigned cpu, uint64_t now)
{
    eevdf_charge(&sched_runq[cpu], prev, now);
    if (prev && prev->cgroup && prev->cg_cpu_start > 0) {
        cg_cpu_state_t *cpu_state = &((cg_node_t *)prev->cgroup)->res.cpu;
        if (__atomic_load_n(&cpu_state->quota, __ATOMIC_RELAXED) !=
                CG_CPU_QUOTA_MAX ||
            __atomic_load_n(&cpu_state->throttled, __ATOMIC_RELAXED)) {
            uint64_t elapsed_ticks = now - prev->cg_cpu_start;
            uint64_t elapsed_ns = elapsed_ticks * 1000000000ULL / TICKS_PER_SEC;
            int throttled = cg_cpu_account(prev->cgroup, elapsed_ns, now);
            if (throttled)
                prev->cg_throttled = 1;
            cg_cpu_check_unthrottle(prev->cgroup, now);
        }
    }
    next->cg_cpu_start = now;
}

static void sched_finish_switch_body(task_t *prev, task_t *next, task_t *old,
                                     unsigned cpu, uint64_t switch_irq_flags)
{
    if (preempt_count() != 0)
        panic("context switch with preempt_count=%u", preempt_count());
    if (prev && prev->pid != 0) {
        __atomic_fetch_add(&prev->perf_switches, 1, __ATOMIC_RELAXED);
        if (prev->state == PROC_BLOCKED)
            __atomic_fetch_add(&prev->perf_switches_vol, 1, __ATOMIC_RELAXED);
        else
            __atomic_fetch_add(&prev->perf_switches_invol, 1, __ATOMIC_RELAXED);
        if (cpu < CONFIG_NR_CPUS)
            __atomic_store_n(&sched_cpu[cpu].ctx_switches,
                             sched_cpu[cpu].ctx_switches + 1, __ATOMIC_RELAXED);
        else
            __atomic_fetch_add(&g_perf_sw_context_switches, 1, __ATOMIC_RELAXED);
    }
    a20_trace_event((A20_TRACE_SCHED << 8) | 3, 0,
                    prev ? (uint64_t)prev->pid : 0, next->pid);
    if (prev && prev->pid >= 4 && next->pid >= 4)
        ktrace_sched("[SCHED] ctxsw: %d -> %d\n", prev->pid, next->pid);
    if (old)
        arch_set_task_pointer(old);
    if (prev && prev->trap_ctx)
        ARCH_TRAP_FAST_RETURN_DISARM(prev->trap_ctx);
    arch_switch_tls_save(prev);
    ARCH_SCHED_SWITCH(next);
    if (cpu < CONFIG_NR_CPUS)
        __atomic_store_n(&sched_cpu[cpu].irq_return_preempt, NULL, __ATOMIC_RELEASE);
    __switch(next->kstack);
    arch_local_irq_disable();
    arch_switch_tls_restore();
    proc_switch_complete();
    if (switch_irq_flags)
        arch_local_irq_enable();
}

static void context_switch_locked(task_t *next) {
    if (preempt_count() != 0)
        panic("context switch with preempt_count=%u", preempt_count());
    if (!next || !next->kstack)
        return;
    sched_validate_next_stack(next);

    uint64_t switch_irq_flags = arch_local_irq_save();
    uint64_t now = timer_get_ticks();
    task_t *prev = proc_current();
    unsigned cpu = cpu_current_id();

    if ((prev && prev->pid && sched_task_rt(prev)) ||
        (next->pid && sched_task_rt(next)) ||
        __atomic_load_n(&sched_runq[cpu].rt_bandwidth.used, __ATOMIC_RELAXED) != 0)
        (void)sched_rt_throttled_local();

    if (prev && prev != next &&
        __atomic_load_n(&prev->sched_policy, __ATOMIC_RELAXED) == SCHED_RR) {
        uint64_t rr_flags = spin_lock_irqsave(&prev->park_lock);
        uint64_t end = timer_get_ticks();
        if (prev->cpu_run_start && end >= prev->cpu_run_start)
            prev->cpu_runtime += end - prev->cpu_run_start;
        prev->cpu_run_start = 0;
        (void)rt_rr_account_task(prev, now);
        spin_unlock_irqrestore(&prev->park_lock, rr_flags);
    }
    if (next != prev &&
        __atomic_load_n(&next->sched_policy, __ATOMIC_RELAXED) == SCHED_RR) {
        uint64_t rr_flags = spin_lock_irqsave(&next->park_lock);
        next->cpu_run_start = timer_get_ticks();
        rt_rr_dispatch_task(next, now);
        spin_unlock_irqrestore(&next->park_lock, rr_flags);
    }
    sched_charge_outgoing(prev, next, cpu, now);

    if (next == prev) {
        int had_dispatch_ref =
            __atomic_load_n(&next->dispatching, __ATOMIC_RELAXED);
        uint64_t nf = spin_lock_irqsave(&next->park_lock);
        next->state = PROC_RUNNING;
        next->on_rq = 0;
        __atomic_store_n(&next->dispatching, 0, __ATOMIC_RELAXED);
        next->on_cpu = 1;
        __atomic_store_n(&next->owner_cpu, cpu, __ATOMIC_RELAXED);
        rseq_publish(next);
        proc_sched_assert_task_locked(next);
        spin_unlock_irqrestore(&next->park_lock, nf);
        if (had_dispatch_ref)
            proc_put(next);
        if (switch_irq_flags)
            arch_local_irq_enable();
        return;
    }
#if CONFIG_DEBUG_SCHED_STATE
    if (next != proc_idle_task() &&
        (!__atomic_load_n(&next->dispatching, __ATOMIC_RELAXED) ||
         __atomic_load_n(&next->on_cpu, __ATOMIC_RELAXED) ||
         __atomic_load_n(&next->owner_cpu, __ATOMIC_RELAXED) != cpu))
        panic("context switch: next=%d dispatch=%d on_cpu=%d owner=%u cpu=%u",
              next->pid, next->dispatching, next->on_cpu,
              next->owner_cpu, cpu);
    if (__atomic_load_n(&next->on_rq, __ATOMIC_RELAXED))
        panic("context switch: queued next pid=%d", next->pid);
#endif

    proc_switch_out_finish_pending();

    int had_dispatch_ref = __atomic_load_n(&next->dispatching, __ATOMIC_RELAXED);
    mm_struct_t *next_mm = next->mm;
    if (next_mm && (!prev || prev->mm != next_mm ||
                    !(__atomic_load_n(&next_mm->active_cpus, __ATOMIC_RELAXED) &
                      (1U << cpu))))
        mm_context_enter(next_mm, cpu);
    task_t *old = proc_set_current(next);
    uint64_t nf = spin_lock_irqsave(&next->park_lock);
    next->state  = PROC_RUNNING;
    next->on_rq  = 0;
    __atomic_store_n(&next->dispatching, 0, __ATOMIC_RELAXED);
    next->on_cpu = 1;
    __atomic_store_n(&next->owner_cpu, cpu, __ATOMIC_RELAXED);
    rseq_publish(next);
    proc_sched_assert_task_locked(next);
    spin_unlock_irqrestore(&next->park_lock, nf);
    if (had_dispatch_ref)
        proc_put(next);
    sched_finish_switch_body(prev, next, old, cpu, switch_irq_flags);
}

void context_switch(task_t *next) {
    if (!next || !next->kstack)
        return;
    context_switch_locked(next);
}

/* SCHED_SWITCH_PATH_END */

/* Caller holds cur->park_lock.  RR quantum renewal belongs in the same
 * critical section as the keep decision; fair tasks need no clock sample. */
static int sched_try_keep_current_locked(task_t *cur, int rt_throttled)
{
    if (!cur)
        return 0;
    int keep = 0;
    if (!rt_throttled && !cur->affinity_migrate_pending &&
        (cur->state == PROC_READY || cur->state == PROC_RUNNING)) {
        if (__atomic_load_n(&cur->on_rq, __ATOMIC_RELAXED))
            proc_runq_remove_locked(cur);
        cur->state = PROC_RUNNING;
        proc_sched_assert_task_locked(cur);
        /* A lone expired RR task starts its next quantum here. */
        if (cur->sched_policy == SCHED_RR)
            rt_rr_dispatch_task(cur, timer_get_ticks());
        keep = 1;
    }
    return keep;
}

/* Publish `next` into current/PROC_RUNNING inside the caller's already-held
 * `next->park_lock` (releasing it before accounting and __switch), merging the
 * sched() validation and context_switch() publication windows into one lock. */
static void sched_publish_and_switch_locked(task_t *current, task_t *next,
                                            task_t *idle, unsigned cpu,
                                            uint64_t now, uint64_t nf)
{
    sched_validate_next_stack(next);
#if CONFIG_DEBUG_SCHED_STATE
    if (next != idle &&
        (!__atomic_load_n(&next->dispatching, __ATOMIC_RELAXED) ||
         __atomic_load_n(&next->on_cpu, __ATOMIC_RELAXED) ||
         __atomic_load_n(&next->owner_cpu, __ATOMIC_RELAXED) != cpu ||
         __atomic_load_n(&next->on_rq, __ATOMIC_RELAXED)))
        panic("sched switch: next=%d dispatch=%d on_cpu=%d on_rq=%d owner=%u cpu=%u",
              next->pid, next->dispatching, next->on_cpu, next->on_rq,
              next->owner_cpu, cpu);
#else
    (void)idle;
#endif
    int had_dispatch_ref = __atomic_load_n(&next->dispatching, __ATOMIC_RELAXED);
    mm_struct_t *next_mm = next->mm;
    if (next_mm && (!current || current->mm != next_mm ||
                    !(__atomic_load_n(&next_mm->active_cpus, __ATOMIC_RELAXED) &
                      (1U << cpu))))
        mm_context_enter(next_mm, cpu);
    task_t *old = proc_set_current(next);
    next->state = PROC_RUNNING;
    next->on_rq = 0;
    __atomic_store_n(&next->dispatching, 0, __ATOMIC_RELAXED);
    next->on_cpu = 1;
    __atomic_store_n(&next->owner_cpu, cpu, __ATOMIC_RELAXED);
    rseq_publish(next);
    proc_sched_assert_task_locked(next);
    spin_unlock_irqrestore(&next->park_lock, nf);
    if (had_dispatch_ref)
        proc_put(next);
    sched_charge_outgoing(current, next, cpu, now);
    sched_finish_switch_body(current, next, old, cpu, 0);
}

static inline int sched_can_skip_cur_lock(task_t *cur, int current_throttled)
{
    if (current_throttled || sched_task_rt(cur) || sched_task_dl(cur) ||
        __atomic_load_n(&cur->affinity_migrate_pending, __ATOMIC_RELAXED))
        return 0;
    int st = __atomic_load_n(&cur->state, __ATOMIC_ACQUIRE);
    return st == PROC_BLOCKED || st == PROC_ZOMBIE || st == PROC_STOPPED;
}

static void sched_fall_to_idle(task_t *current, task_t *idle)
{
    if (current->pid >= 4)
        ktrace_sched("[SCHED] fall-to-idle: cur=%d state=%d\n", current->pid,
                     current->state);
    context_switch(idle);
}

void sched(void) {
    task_t *sched_owner = proc_current();
    /* Interrupts are masked for the pick->publish->__switch region below and
     * restored at out:.  Each task leaves sched() with the flag state it
     * entered with, because __switch saves and restores rflags/sstatus per
     * task from the task's own switch frame: the outgoing task stores the
     * flags it is running with, and the incoming task is popped back into the
     * flags it was last switched out with.  So the region is invisible to the
     * interrupted context -- a task never observes an interrupt taken in the
     * middle of someone else's switch window -- and the outgoing task
     * resuming here finds sched_irq_flags in its own C frame, still 1. */
    uint64_t sched_irq_flags = arch_irqs_enabled() ? 1 : 0;
    ARCH_SCHED_ENTER(sched_owner);
    sched_consume_resched(cpu_current_id());
    uint64_t now = timer_get_ticks();

    /* Run event-driven network bottom-halves before picking the next task.
     * This replaces the old generic block/network polling hot path. */
    kernel_progress_run_bottom_halves();

#ifdef CONFIG_MCU
    /* MCU profiles stub out blocking VFS/MM/driver teardown and run
     * constrained-SRAM builds without a dedicated reaper kthread. Non-MCU
     * kernels offload zombie reaping to sched_zombie_reaper_thread() so
     * sched() never executes blocking mutex_lock/vfs_close/mm_destroy. */
    if (__atomic_exchange_n(&sched_zombies_pending, 0, __ATOMIC_ACQ_REL))
        sched_reap_zombies();
#endif

    /* Timer scanning: only scan when a deadline has actually been reached,
     * avoiding O(n) traversal on every sched() call. */
    if (proc_sched_timers_due(now))
        sched_scan_timers(now);

    /* From here to __switch() nothing may be interrupted: the pick publishes
     * dispatch ownership and the switch publishes on_cpu, and an interrupt
     * landing between the two would observe a task that is neither queued nor
     * owned.  See the declaration above for why each task restores its own
     * flags. */
    if (sched_irq_flags)
        arch_local_irq_disable();

    /*
     * Local queue traversal and on_rq -> dispatching no longer serialize on
     * any global lock across CPUs.  The publication below takes the selected
     * task's own park_lock, and only after proc_runq_pick_local() has released
     * the runqueue lock, so the two never nest (INV-P4b).
     */
    int rt_throttled = 0;
    task_t *next = sched_runq_pick_local(&rt_throttled);
    /*
     * Window W1: between the pick and the park_lock acquires below, the picked
     * task is dispatch-owned but its state has not been re-validated.  The
     * recheck under next->park_lock is what closes that window, and it is a
     * real serialization (not an incidental one): the waker side
     * (proc_try_wake_locked_common) only ever held the task's park_lock, so
     * before this change the late-wake recheck and the waker wrote the same
     * fields under two different locks.
     *
     * INV-P3: the keep-current branch publishes the publication for `next` and
     * a state transition for `current`, so both task locks are held at once and
     * must be taken in ascending task-pointer order.  This CPU's own current
     * task is not an exception here -- a remote CPU can still move it (stop,
     * exit, debug kill), which is exactly what the global lock used to exclude.
     */
    task_t *current = proc_current();
    task_t *idle = proc_idle_task();
    unsigned cpu = cpu_current_id();
    if (!next && (!current || current == idle))
        goto out;
    if (next && next != current)
        proc_switch_out_finish_pending();

    int current_rt_throttled = rt_throttled && sched_task_rt(current);
    int current_dl_throttled =
        current && sched_task_dl(current) && current->dl_throttled;
    int current_throttled = current_rt_throttled || current_dl_throttled;
    task_t *picked = next;
    task_t *lock_cur = (current && current != idle) ? current : NULL;
    if (lock_cur && picked && sched_can_skip_cur_lock(lock_cur, current_throttled))
        lock_cur = NULL;
    uint64_t nf = 0, cf = 0;
    if (lock_cur)
        proc_lock_two_tasks(lock_cur, picked, &cf, &nf);
    else
        nf = spin_lock_irqsave(&picked->park_lock);
    if (lock_cur && (current_throttled || current->affinity_migrate_pending) &&
        current->state == PROC_RUNNING)
        current->state = PROC_READY;
    if (next && !(next->state == PROC_READY && next->kstack &&
                  !__atomic_load_n(&next->on_cpu, __ATOMIC_RELAXED))) {
        sched_runq_unpick_locked(next);
        next = NULL;
    }
    if (next && lock_cur && !current_throttled &&
        current->state == PROC_READY && current->on_cpu &&
        !current->affinity_migrate_pending &&
        __atomic_load_n(&current->owner_cpu, __ATOMIC_RELAXED) == cpu &&
        sched_task_strictly_preempts(current, next)) {
        sched_runq_unpick_locked(next);
        current->state = PROC_RUNNING;
        next = NULL;
    }
    if (next) {
        proc_sched_assert_task_locked(next);
        if (lock_cur && current->state == PROC_RUNNING)
            panic("sched: outgoing pid=%d still PROC_RUNNING before switch",
                  current->pid);
        next->exec_start = now;
        next->eevdf_last_account = now;
        if (next != current && next->sched_policy != SCHED_RR &&
            (!current || current->sched_policy != SCHED_RR)) {
            if (lock_cur)
                spin_unlock_irqrestore(&lock_cur->park_lock, cf);
            sched_publish_and_switch_locked(current, next, idle, cpu, now, nf);
            goto out;
        }
        if (lock_cur) proc_unlock_two_tasks(lock_cur, picked, cf, nf);
        else spin_unlock_irqrestore(&picked->park_lock, nf);
        context_switch_locked(next);
        goto out;
    }
    if (!lock_cur) {
        spin_unlock_irqrestore(&picked->park_lock, nf);
        if (!current || current == idle)
            goto out;
        uint64_t rcf = spin_lock_irqsave(&current->park_lock);
        int kept = sched_try_keep_current_locked(current, current_throttled);
        spin_unlock_irqrestore(&current->park_lock, rcf);
        if (!kept)
            sched_fall_to_idle(current, idle);
        goto out;
    }
    int kept = sched_try_keep_current_locked(current, current_throttled);
    proc_unlock_two_tasks(lock_cur, picked, cf, nf);
    if (!kept)
        sched_fall_to_idle(current, idle);

out:
    /* A switched-out task returns here only when that same task is resumed. */
    ARCH_SCHED_LEAVE(sched_owner);
    if (sched_irq_flags)
        arch_local_irq_enable();
}

void proc_yield(void) {
    task_t *cur = proc_current();
    task_t *idle = proc_idle_task();
    if (cur && cur != idle && cur->state == PROC_RUNNING) {
#ifndef CONFIG_KERNEL_PREEMPT
        uint64_t now = timer_get_ticks();
        eevdf_charge(&sched_runq[cpu_current_id()], cur, now);
#endif
        if (cur->pid >= 4)
            ktrace_sched("[SCHED] yield: pid=%d\n", cur->pid);
        /* A local reschedule is not an event wake. In particular, when a
         * wait token is PREPARING, proc_make_ready() records an early wake
         * without changing RUNNING; sched() could then switch this task out
         * permanently because switch completion only queues READY tasks.
         * Publish the local RUNNING -> READY transition under park_lock while
         * leaving the park token untouched for commit() to consume. */
        uint64_t flags = spin_lock_irqsave(&cur->park_lock);
        if (cur->state == PROC_RUNNING) {
            if (!cur->on_cpu ||
                __atomic_load_n(&cur->owner_cpu, __ATOMIC_RELAXED) !=
                    cpu_current_id())
                panic("sched yield: pid=%d not owned by current cpu", cur->pid);
#ifdef CONFIG_KERNEL_PREEMPT
            /* The tick path charges this same task. Sample and account with
             * local IRQs masked so an intervening tick cannot make `now`
             * older than last_account (unsigned elapsed-time underflow).
             * park_lock already pins this RUNNING -> READY publication. */
            uint64_t now = timer_get_ticks();
            eevdf_charge(&sched_runq[cpu_current_id()], cur, now);
#endif
            cur->state = PROC_READY;
            cur->cpu_id = cpu_current_id();
        }
        proc_sched_assert_task_locked(cur);
        spin_unlock_irqrestore(&cur->park_lock, flags);
    }
    sched();
}

void proc_yield_user(void)
{
    task_t *cur = proc_current();
    if (!cur || cur == proc_idle_task()) {
        proc_yield();
        return;
    }

    /* A lone fair task has nobody to yield to. Keep the normal scheduling
     * path for policy accounting, runnable peers and pending kernel work.
     * A concurrent enqueue can still request rescheduling after this check. */
    uint64_t flags = spin_lock_irqsave(&cur->park_lock);
    unsigned cpu = cpu_current_id();
    bool keep = cur->sched_policy == SCHED_NORMAL && cur->state == PROC_RUNNING &&
                cur->on_cpu && cur->owner_cpu == cpu && !cur->on_rq &&
                !cur->affinity_migrate_pending && !cur->suspend_pending &&
                !cur->cg_throttled &&
                !__atomic_load_n(&sched_cpu[cpu].need_resched, __ATOMIC_ACQUIRE) &&
#ifdef CONFIG_MCU
                !__atomic_load_n(&sched_zombies_pending, __ATOMIC_ACQUIRE) &&
#endif
                proc_runq_load_sum() == 0 && !kernel_progress_work_pending();
    spin_unlock_irqrestore(&cur->park_lock, flags);
    if (!keep)
        proc_yield();
}
