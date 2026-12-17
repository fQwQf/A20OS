#ifndef _PROC_INTERNAL_H
#define _PROC_INTERNAL_H

#include "proc/proc.h"
#include "proc/debug_regs.h"
#include "proc/task_lifecycle.h"
#include "core/lock.h"

#define SCHED_LEVELS 8
#define SCHED_NO_DEADLINE (~0ULL)

#ifndef CONFIG_DEBUG_SCHED_STATE
#ifdef DEBUG
#define CONFIG_DEBUG_SCHED_STATE 1
#else
#define CONFIG_DEBUG_SCHED_STATE 0
#endif
#endif

#define SCHED_NORMAL   0
#define SCHED_FIFO     1
#define SCHED_RR       2
#define SCHED_BATCH    3
#define SCHED_IDLE     5
#define SCHED_DEADLINE 6
#define SCHED_RESET_ON_FORK 0x40000000

#define CLONE_VM             0x00000100
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_VFORK          0x00004000
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_NEWNS          0x00020000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000

/*
 * nice -> weight table (Linux orientation): lower nice = higher priority =
 * larger weight = more CPU share.  This was previously stored in reverse,
 * which made nice levels behave as decorative only in the level scheduler.
 * EEVDF relies on this table being correct: a task's weight scales its
 * virtual runtime so proportional fairness actually holds.
 */
static const uint32_t sched_prio_to_weight[40] = {
    43020, 36814, 31492, 26940, 23044, 19711, 16860, 14424,
    12340, 10562,  9041,  7738,  6623,  5668,  4851,  4148,
     3546,  3032,  2593,  2218,  1898,  1622,  1386,  1185,
     1013,   867,   742,   635,   543,   465,   399,   341,
      292,   251,   215,   183,   156,   132,   110,    88,
};

static inline uint32_t sched_weight_for_nice(int nice)
{
    int idx = nice + 20;
    if (idx < 0) idx = 0;
    if (idx > 39) idx = 39;
    return sched_prio_to_weight[idx];
}

/* tasklist_lock guards global task-list membership and the parent/children
 * and thread-group chains only.  Scheduling state (->state, ->on_cpu, ...) and
 * CPU ownership live on the owning task's park_lock / runqueue lock; the
 * context-switch publication path takes no global lock at all. */
extern spinlock_t tasklist_lock;
void proc_sched_note_zombie(void);
task_t *proc_current_on_cpu(unsigned cpu);
/* Copy scheduler scalars while the per-CPU current-slot reference is protected.
 * No task pointer escapes this helper. */
typedef struct proc_current_sched_snapshot {
    uint32_t valid;
    uint32_t idle;
    uint32_t running;
    uint32_t same_task;
    uint32_t policy;
    int32_t priority;
    uint64_t eevdf_deadline;
    uint64_t dl_deadline;
    uint32_t dl_throttled;
} proc_current_sched_snapshot_t;
int proc_current_sched_snapshot(unsigned cpu, const task_t *candidate,
                                proc_current_sched_snapshot_t *out);
uint64_t proc_sched_deadline_snapshot(task_t *task);
int proc_task_is_current_any_cpu(task_t *task);
int proc_sched_resume_stopped(task_t *task, int report_continued);
int proc_sched_stop_for_debug(task_t *task, int sig);
void proc_wake_child_waiters(task_t *parent);
/* Caller pins task and holds no scheduler or park lock. */
void proc_notify_reap_ready(task_t *task);
void proc_finish_exit_signal(task_t *task);
void proc_switch_complete(void);
/* Finish a pending outgoing task left by a previous switch on this CPU.
 * Separate window (g_cpu_switch_out[cpu] -> park_lock) so the context-switch
 * publication path never nests two task locks. */
void proc_switch_out_finish_pending(void);
void proc_current_slots_init(void);

task_t *proc_idle_task(void);
int proc_cpu_is_idle(unsigned cpu);
task_t *proc_first_task_locked(void);
task_t *proc_next_task_locked(task_t *t);
/* INV-P3: nest two different tasks' park_locks in ascending task-pointer
 * order and release them in reverse order.  Every site that holds two task
 * locks goes through this pair.  Passing b == NULL or b == a takes only a.
 * Per-CPU slots (g_cpu_switch_out[cpu]) sit outside this order. */
void proc_lock_two_tasks(task_t *a, task_t *b, uint64_t *flags_a,
                         uint64_t *flags_b);
void proc_unlock_two_tasks(task_t *a, task_t *b, uint64_t flags_a,
                           uint64_t flags_b);
void proc_unlink_task_locked(task_t *t);
void proc_children_link_locked(task_t *parent, task_t *child);
int proc_link_newborn(task_t *t);
/* Called with tasklist_lock held; publishes a fully initialized task. */
int proc_publish_task_slot_locked(task_t *t);
void proc_children_unlink_locked(task_t *t);
void proc_reparent_task_locked(task_t *new_parent, task_t *t);
int proc_tg_link_locked(task_t *t);
void proc_tg_unlink_locked(task_t *t);
void proc_group_usage_locked(task_t *task, proc_usage_t *self, proc_usage_t *children);
void proc_usage_add(proc_usage_t *sum, const proc_usage_t *part);
void proc_tg_leader_ref_release(task_t *t);
task_t *proc_set_current(task_t *next);
pt_root_t *proc_kernel_pgdir_shared(void);

void proc_pid_init(void);
int proc_pid_alloc(void);
int proc_pid_claim_init(void);
void proc_pid_register(task_t *t);
void proc_pid_unregister(task_t *t);
int proc_pid_next_value(void);

void proc_task_init_common(task_t *t, task_t *parent, uint64_t clone_flags);
/* Fork-only initializer: leave files unpublished so checked inheritance can
 * report allocation/corruption errors instead of panicking. */
void proc_task_init_common_deferred_files(task_t *t, task_t *parent,
                                         uint64_t clone_flags);
/* Base initialization is resource-free; Rust construction chooses later
 * seccomp, cwd/cgroup, files and signal stages. */
void proc_task_init_base(task_t *t, task_t *parent);
void proc_task_init_seccomp(task_t *t, task_t *parent);
void proc_task_init_fs_cgroup(task_t *t, task_t *parent);
void proc_task_init_files(task_t *t, task_t *parent, uint64_t clone_flags);
int proc_task_init_signals(task_t *t, task_t *parent, uint64_t clone_flags,
                           int checked);
void proc_task_park_counters_init(void);
void proc_task_init_detached(task_t *t);
task_t *proc_task_alloc_storage(void);
void proc_task_init_idle_state(task_t *t, unsigned cpu);
void proc_task_first_entry(void) NORETURN;
void proc_destroy_task(task_t *t);
void proc_destroy_detached_task(task_t *t);
task_t *proc_alloc_task_slot(void);
int proc_clone_deferred(vaddr_t stack, task_t **out_task);
int proc_copy_to_task_user(task_t *task, void *dst, const void *src, size_t n);
void proc_complete_vfork(task_t *child);
/* The UNUSED transition is park_lock-owned and the list unlink is
 * tasklist_lock-owned; tasklist_lock is strictly outside park_lock.  The
 * caller must already hold tasklist_lock and no task park_lock. */
void proc_reap_detach_list_locked(task_t *t);
int proc_tg_group_dead_locked(task_t *t);

void proc_sched_runq_init(void);
void proc_timer_heap_init(void);
int  proc_sched_timers_due(uint64_t now);
void proc_sched_scan_signal_timers(uint64_t now);
void sched_scan_timers(uint64_t now);
void proc_sched_expire_wait_timers(uint64_t now);
void proc_sched_set_task_cpu_locked(task_t *t, unsigned destination);
unsigned proc_sched_select_cpu_locked(task_t *t);
void proc_sched_kick_cpu(unsigned cpu);
void proc_sched_request_cpu(unsigned cpu, int priority);
void proc_sched_request_current(void);
void proc_sched_handle_reschedule_ipi(void);
void proc_sched_tick(int from_user);
int proc_sched_safe_point(void);
int proc_sched_idle_prepare(void);
void proc_sched_stop_current(int exit_code);
void proc_sched_assert_task_locked(task_t *t);
typedef struct proc_sched_task_snapshot {
    unsigned memberships;
    uint64_t cpu_mask;
    int on_rq;
    int dispatching;
    int on_cpu;
    int state;
    unsigned owner_cpu;
    unsigned cpu_id;
} proc_sched_task_snapshot_t;
void proc_sched_task_snapshot_locked(task_t *t,
                                     proc_sched_task_snapshot_t *snapshot);
int proc_sched_should_preempt_locked(task_t *t, unsigned cpu);
unsigned proc_current_owner_memberships_locked(task_t *t);
unsigned proc_current_slot_count_locked(void);
unsigned proc_current_lifetime_violations_locked(void);
typedef struct proc_wait_timer_stats {
    unsigned entries;
    unsigned capacity;
    unsigned long full_failures;
    unsigned long duplicate_rejections;
    unsigned long stale_expirations;
    unsigned violations;
} proc_wait_timer_stats_t;
void proc_wait_timer_snapshot(proc_wait_timer_stats_t *stats);
/* Both entry points acquire the wait-timer heap lock internally. The
 * *_locked forms are called with the target park_lock held, preserving the
 * lock order park_lock -> wait-timer lock. */
int proc_wait_timer_register(task_t *t, uint64_t deadline, uint64_t wait_seq);
void proc_wait_timer_cancel(task_t *t, uint64_t wait_seq);
/* Snapshot of task preemption keys taken under park_lock so remote
 * proc_current_sched_snapshot() + IPI kick can execute after park_lock unlock. */
typedef struct sched_preempt_hint {
    uint32_t policy;
    int      priority;
    uint64_t deadline;
    uint64_t dl_next_release;
    uint32_t dl_throttled;
} sched_preempt_hint_t;

typedef struct proc_wake_kick {
    int                  active;
    unsigned             cpu;
    const task_t        *task;
    sched_preempt_hint_t hint;
} proc_wake_kick_t;

void proc_sched_capture_preempt_hint_locked(const task_t *t,
                                            sched_preempt_hint_t *out);
int proc_sched_should_preempt_hint(unsigned cpu, const task_t *candidate,
                                   const sched_preempt_hint_t *hint);
void proc_sched_kick_from_hint(const proc_wake_kick_t *kick,
                               uint64_t *remote_cpus,
                               uint64_t *priority_cpus);

/* Park-state wake transition; requires task->park_lock held (tasklist_lock ->
 * park_lock is the documented order). */
int proc_try_wake_locked_common(task_t *task, uint64_t seq,
                                proc_wake_reason_t reason,
                                uint64_t *remote_cpus,
                                uint64_t *priority_cpus);
int proc_try_wake_locked_kick(task_t *task, uint64_t seq,
                              proc_wake_reason_t reason,
                              proc_wake_kick_t *kick_out);
/* Remove a task's SIGALRM deadline from the alarm heap (acquires the alarm
 * heap lock; task destruction calls this while holding the target's
 * park_lock, which nests inside tasklist_lock). */
void proc_alarm_cancel(task_t *t);
/* Enqueues t and returns its resulting ->on_rq, read under the runqueue lock
 * (see the definition for why the caller must not re-read ->on_rq itself). */
int proc_runq_enqueue_locked(task_t *t);
void proc_runq_remove_locked(task_t *t);
task_t *proc_runq_pick_local(void);
void sched_reap_zombies(void);

#define SCHED_EEVDF_NICE0_LOAD 1024UL
#if CONFIG_NR_CPUS >= 32
#define SCHED_CPU_MASK_ALL (~0U)
#else
#define SCHED_CPU_MASK_ALL ((1U << CONFIG_NR_CPUS) - 1U)
#endif
extern unsigned sched_zombies_pending;
int proc_sched_cpu_need_resched(unsigned cpu);
void proc_sched_suspend_current(void);
int proc_sched_dl_admit(unsigned cpu, uint32_t bw);
void proc_sched_dl_uncharge(unsigned cpu, uint32_t bw);
uint32_t proc_sched_dl_bw_units(uint64_t runtime, uint64_t period);
void proc_sched_dl_throttle_clear_locked(task_t *t);
int proc_sched_runq_detach_locked(task_t *t);
void proc_sched_note_migration(void);
void proc_sched_rr_policy_switch_locked(task_t *t, int new_policy);
void proc_sched_eevdf_reset_deadline(task_t *t);

typedef struct proc_sched_diag {
    unsigned long runqueue_migrations;
    unsigned long runqueue_local_picks;
    unsigned long runqueue_empty_picks;
    unsigned long runqueue_lock_acquires;
    unsigned long runqueue_lock_contentions;
    unsigned long runqueue_parallel_pick_peak;
    unsigned long resched_requests;
    unsigned long resched_priority_requests;
    unsigned long resched_ipi_sent;
    unsigned long resched_ipi_acks;
    unsigned long resched_consumed;
    unsigned long resched_pending;
    unsigned long scheduler_violations;
} proc_sched_diag_t;

void proc_sched_diag_snapshot(proc_sched_diag_t *diag);

void arch_ckpt_capture_task_extra(const task_t *t, proc_debug_regs_t *regs);
int  arch_ckpt_validate_regs(const proc_debug_regs_t *regs);
void arch_ckpt_restore_task_extra(task_t *t, trap_context_t *trap,
                                  const proc_debug_regs_t *regs);

#endif
