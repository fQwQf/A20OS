#include "proc/posix_timer.h"
#include "core/errno.h"
#include "core/string.h"
#include "core/timekeeping.h"
#include "core/timer.h"
#include "proc/proc.h"
#include "proc/signal.h"

/*
 * POSIX interval-timer table — the C side.
 *
 * C owns locking, clocks, scheduler publication, and signal delivery.
 * Rust maintains the POSIX timer table and the CPU timer expiry policy.
 */

extern int a20_posix_timer_clock_supported(int clockid);
extern int a20_posix_timer_create(int owner_pid, int signo, int target_tid,
                                  int clockid);
extern int a20_posix_timer_delete(int owner_pid, int id);
extern int a20_posix_timer_get_time(int owner_pid, int id, uint64_t out[4]);
extern int a20_posix_timer_set_time(int owner_pid, int id, const uint64_t ts[4],
                                    int flags);
extern int a20_posix_timer_getoverrun(int owner_pid, int id);
extern void a20_posix_timer_tick(void);
extern uint32_t a20_cpu_itimers_charge(proc_cpu_itimer_t timers[2], int from_user);

uint64_t a20_posix_timer_ticks_per_sec(void) {
    return TICKS_PER_SEC;
}

uint64_t a20_posix_timer_now_ticks(void) {
    return timer_get_ticks();
}

void a20_posix_timer_now_wall(uint64_t ts[2]) {
    timekeeping_get_realtime(ts);
}

void a20_posix_timer_now_monotonic(uint64_t ts[2]) {
    timekeeping_get_monotonic(ts);
}

void a20_posix_timer_set_deadline(uint64_t next) {
    sched_set_posix_deadline(next);
}

void *a20_posix_timer_task_ref(int pid) {
    return proc_find_get(pid);
}

void a20_posix_timer_task_put(void *task) {
    proc_put((task_t *)task);
}

int a20_posix_timer_signal_pending(void *task, int signo, int thread_scoped) {
    return signal_signo_pending_scoped(task, signo, thread_scoped);
}

void a20_posix_timer_send(int owner_pid, int signo) {
    (void)signal_send(owner_pid, signo);
}

void a20_posix_timer_send_task(void *task, int signo) {
    (void)signal_send_task(task, signo);
}

int posix_timer_clock_supported(int clockid) {
    return a20_posix_timer_clock_supported(clockid);
}

static spinlock_t posix_lock = SPINLOCK_INIT;

int posix_timer_create(int owner_pid, int signo, int target_tid, int clockid) {
    uint64_t flags_irq = spin_lock_irqsave(&posix_lock);
    int result = a20_posix_timer_create(owner_pid, signo, target_tid, clockid);
    spin_unlock_irqrestore(&posix_lock, flags_irq);
    return result;
}

int posix_timer_delete(int owner_pid, int id) {
    uint64_t flags_irq = spin_lock_irqsave(&posix_lock);
    int result = a20_posix_timer_delete(owner_pid, id);
    spin_unlock_irqrestore(&posix_lock, flags_irq);
    return result;
}

int posix_timer_get_time(int owner_pid, int id, uint64_t out[4]) {
    uint64_t flags_irq = spin_lock_irqsave(&posix_lock);
    int result = a20_posix_timer_get_time(owner_pid, id, out);
    spin_unlock_irqrestore(&posix_lock, flags_irq);
    return result;
}

int posix_timer_set_time(int owner_pid, int id, const uint64_t ts[4],
                         int flags) {
    uint64_t flags_irq = spin_lock_irqsave(&posix_lock);
    int result = a20_posix_timer_set_time(owner_pid, id, ts, flags);
    spin_unlock_irqrestore(&posix_lock, flags_irq);
    return result;
}

int posix_timer_getoverrun(int owner_pid, int id) {
    uint64_t flags_irq = spin_lock_irqsave(&posix_lock);
    int result = a20_posix_timer_getoverrun(owner_pid, id);
    spin_unlock_irqrestore(&posix_lock, flags_irq);
    return result;
}

void posix_timer_tick(void) {
    uint64_t flags = spin_lock_irqsave(&posix_lock);
    a20_posix_timer_tick();
    spin_unlock_irqrestore(&posix_lock, flags);
}

static void publish_cpu_itimers(task_t *leader) {
    unsigned armed = leader->cpu_itimers[0].remaining || leader->cpu_itimers[1].remaining;
    __atomic_store_n(&leader->cpu_itimers_armed, armed, __ATOMIC_RELEASE);
}

int posix_itimer_exchange(task_t *t, int which, const proc_cpu_itimer_t *next,
                          proc_cpu_itimer_t *old) {
    if (!t || (unsigned)which >= 2)
        return -EINVAL;
    task_t *leader = t->tg_leader ? t->tg_leader : t;
    uint64_t flags = spin_lock_irqsave(&leader->park_lock);
    if (old)
        *old = leader->cpu_itimers[which];
    if (next) {
        leader->cpu_itimers[which] = *next;
        publish_cpu_itimers(leader);
    }
    spin_unlock_irqrestore(&leader->park_lock, flags);
    return 0;
}

void posix_itimer_cpu_tick(task_t *cur, int from_user) {
    task_t *leader = cur->tg_leader ? cur->tg_leader : cur;
    if (!__atomic_load_n(&leader->cpu_itimers_armed, __ATOMIC_ACQUIRE))
        return;
    uint64_t flags = spin_lock_irqsave(&leader->park_lock);
    uint32_t expired = a20_cpu_itimers_charge(leader->cpu_itimers, from_user);
    if (expired)
        publish_cpu_itimers(leader);
    spin_unlock_irqrestore(&leader->park_lock, flags);
    if (expired & 1)
        signal_send_task(cur, SIGVTALRM);
    if (expired & 2)
        signal_send_task(cur, SIGPROF);
}
