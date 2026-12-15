#ifndef _SIGNAL_H
#define _SIGNAL_H

#include "core/types.h"
#include "core/consts.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "core/sync.h"
#include "core/trap.h"
#include <signal_abi.h>

#include "proc/signal_core.h"

/* ============================================================
 * POSIX Signal Handling
 * ============================================================ */

#define NSIG    64
#define SIGNAL_INFO_SIZE 128

/* sigaction structure */
typedef struct sigaction {
    uintptr_t sa_handler;   /* signal handler address (SIG_DFL=0, SIG_IGN=1) */
    uint64_t  sa_mask;      /* signals to block during handler */
    int       sa_flags;
} sigaction_t;

#define SIG_DFL  ((uintptr_t)0)
#define SIG_IGN  ((uintptr_t)1)

#define SA_NOCLDSTOP  1
#define SA_NOCLDWAIT  2
#define SA_SIGINFO    4
#define SA_ONSTACK    0x08000000
#define SA_RESTART    0x10000000
#define SA_NODEFER    0x40000000
#define SA_RESETHAND  0x80000000

#define SI_USER     0
#define SI_KERNEL   0x80
#define SI_QUEUE    (-1)
#define SI_TKILL    (-6)
#define CLD_EXITED     1
#define CLD_KILLED     2
#define CLD_DUMPED     3

/* Per-process signal state */
typedef struct signal_pending_info {
    uint8_t has_info[NSIG];
    uint8_t info[NSIG][SIGNAL_INFO_SIZE];
} signal_pending_info_t;

typedef struct signal_state {
    refcount_t refcount;
    /*
     * SIGNAL_STATE_LOCK_CONTRACT: protects shared actions/process pending
     * state and the per-task mask/thread-pending/sigwait fields of every task
     * referencing this object.  When the task's park_lock is also needed the
     * order is park_lock -> signal_state.lock.  No global task lock takes
     * part in the park protocol any more.
     */
    spinlock_t lock;
    wait_queue_t readiness_waiters;
    sigaction_t actions[NSIG];
    uint64_t    pending;     /* bitmask of pending signals */
    uint8_t     pending_has_info[NSIG];
    uint8_t     pending_info[NSIG][SIGNAL_INFO_SIZE];
    /* Per-process RLIMIT_CORE (soft limit; Linux keeps rlimits in the shared
     * signal struct).  Inherited across fork via signal_copy(), preserved by
     * signal_exec_reset().  0 suppresses core dumps. */
    uint64_t    rlim_core;
    uint64_t    rlim_fsize[2]; /* soft, hard; shared by the thread group */

} signal_state_t;

/*
 * Internal masks use bit position == signum (bit 0 unused) to keep the code
 * readable when iterating `for (sig = 1; sig < NSIG; sig++)`.
 *
 * The user/kernel syscall ABI, however, follows Linux and encodes signal N at
 * bit (N-1). Convert at the syscall boundary.
 */
static inline uint64_t signal_mask_bit(int sig) {
    return (sig > 0 && sig < 64) ? (1ULL << sig) : 0;
}

static inline uint64_t signal_mask_from_user(uint64_t user_mask) {
    return user_mask << 1;
}

static inline uint64_t signal_mask_to_user(uint64_t kernel_mask) {
    return kernel_mask >> 1;
}

/* Initialize signal state for a new process */
void signal_init(signal_state_t *ss);

/* Defined in kernel/proc/signal.c: borrowed-pointer view of the queue state
 * for the Rust transaction core. */
a20_signal_queue_state_t signal_queue_state_fill(void *task, signal_state_t *ss);

/* Copy signal state on fork */
void signal_copy(const signal_state_t *src, signal_state_t *dst);
int signal_exec_unshare(void *task);

/* Queue a signal to a process */
int  signal_send(int pid, int signum);
/* Caller must hold a task reference for the duration of this call. */
int  signal_send_task(void *task, int signum);
int  signal_send_thread_task(void *task, int signum);
/* Process-directed signal with siginfo to the exact referenced task; never
 * resolves a PID. Caller holds the task reference through this call. */
int  signal_send_task_info(void *task, int signum, const void *info,
                           size_t info_size);
void signal_notify_child_exit(void *parent, void *child);
int  signal_send_user(int pid, int signum);
int  signal_send_info(int pid, int signum, const void *info, size_t info_size);
int  signal_send_thread(int tid, int signum);
int  signal_send_thread_fault(int tid, int signum, uintptr_t addr, int code);
int  signal_send_thread_info(int tid, int signum, const void *info, size_t size);
/* Caller holds signals->lock; consumes only one scope, thread before process. */
int signal_take_pending_info_locked(void *task, int sig, void *out, size_t size);
int  signal_send_thread_user(int tid, int signum);

/* Copy the siginfo queued for `signum` into `out` (ptrace GETSIGINFO
 * snapshot).  Returns 0 and fills `out` when the pending signal carries
 * queued info, -ENOENT otherwise. */
int signal_task_get_pending_info(void *task, int signum, void *out,
                                 size_t size);

/* Whether `signum` is still pending (undelivered) for @task, scoped to the
 * per-thread queue when @thread_scoped is nonzero and to the shared process
 * queue otherwise.  Caller must hold a task reference for @task.  Exists so
 * POSIX-timer overrun accounting can ask without touching signal-state
 * internals from outside this file (signal-exit boundary contract). */
int signal_signo_pending_scoped(void *task, int signum, int thread_scoped);

int signal_task_blocks_or_ignores(void *task, int sig);
int  signal_task_has_unblocked(void *task);
int  signal_task_has_fatal(void *task);
int  signal_task_should_restart(void *task);
int  signal_task_user_handler_available(void *task, int signum);
int  signal_task_sigchld_auto_reap(void *task);
int  signal_task_sigchld_no_cldstop(void *task);
int  signal_task_continue_pending(void *task);
int  signal_task_group_stop_cancelled(void *task);
void signal_group_stop_inherit(void *task);
int signal_task_group_stop_active(void *task);
void signal_group_stop_completed(void *task, int sig);
int  signal_task_set_temporary_mask(void *task, uint64_t new_mask,
                                    uint64_t *old_mask);
void signal_task_restore_mask(void *task, uint64_t old_mask);
void signal_task_defer_mask_restore(void *task, uint64_t old_mask);
void signal_task_restore_sigsuspend(void *task);
void signal_exec_reset(void *task);
uint64_t signal_task_pending_blocked(void *task);

/* Per-process RLIMIT_CORE accessors (stored in signal_state; guarded by its
 * lock).  Used by the rlimit syscalls and the fatal-signal coredump hook. */
uint64_t signal_task_rlim_core(void *task);
void     signal_task_set_rlim_core(void *task, uint64_t soft);
void     signal_task_get_rlim_fsize(void *task, uint64_t pair[2]);
int      signal_task_set_rlim_fsize(void *task, uint64_t soft, uint64_t hard);

/* Fatal-signal classification helpers shared with the trap.c unhandled-fault
 * fast path: whether the default action dumps core, and the wait-status
 * encoded exit code (negative, with the WCOREDUMP 0x80 bit when dumping). */
int signal_dumps_core(int sig);
int signal_fatal_exit_code(int sig);
int signal_fatal_exit_code_dumped(int sig, int dumped);

void signal_deliver(void);
void signal_deliver_user(trap_context_t *ctx);

/* System call handlers */
int  sys_sigaction_impl(int signum, const void *act, void *oldact, size_t sigsetsize);
int  sys_sigprocmask_impl(int how, const void *set, void *oldset, size_t sigsetsize);

#define SS_ONSTACK  1
#define SS_DISABLE  2

#define MINSIGSTKSZ 2048

#define SIG_BLOCK    0
#define SIG_UNBLOCK  1
#define SIG_SETMASK  2

int64_t sys_rt_sigreturn_impl(trap_context_t *ctx);

static inline int signal_altstack_active(const arch_sigaltstack_t *sas) {
    return sas &&
           !(sas->ss_flags & SS_DISABLE) &&
           (uintptr_t)sas->ss_sp != 0 &&
           sas->ss_size >= MINSIGSTKSZ;
}

int signal_on_altstack(const void *task_ptr, uint64_t sp);

int arch_signal_restore_rt_frame(trap_context_t *ctx,
                                 arch_sig_rt_frame_t *frame);

/*
 * Architecture-specific hook called just before a signal frame is copied to
 * user memory.  The generic code has already filled @frame and computed the
 * trampoline address.  Architectures that need to adjust the frame (for
 * example x86_64, where the top-of-stack word is the signal handler's return
 * address) can modify it here.  The default weak implementation is a no-op.
 */
void arch_signal_prepare_frame(arch_sig_rt_frame_t *frame, vaddr_t tramp_addr,
                                trap_context_t *ctx);

/*
 * Architecture-specific hook returning the stack pointer the signal handler
 * is entered with, given the 16-aligned frame base.  The default returns the
 * frame base.  x86_64 overrides it to enter 8 bytes lower (rsp ≡ 8 mod 16 per
 * the SysV ABI); the generic delivery then places the handler's return address
 * at the returned sp.
 */
uint64_t arch_signal_handler_sp(uint64_t frame_sp);
/* Usable top of the interrupted stack, excluding any ABI red zone. */
uint64_t arch_signal_stack_top(uint64_t sp);


/*
 * Architecture-specific hook called once when a new user address space is
 * created (exec).  It can map a per-process signal-trampoline page.  The
 * default weak implementation is a no-op.
 */
struct mm_struct;
void arch_setup_signal_trampoline(struct mm_struct *mm);

/*
 * Architecture-specific hook returning the address the signal handler returns
 * to, given the trampoline slot inside the signal frame.  The default is that
 * slot, which is what any architecture whose frame memory is executable can
 * use.  An architecture that cannot execute the frame in place overrides it to
 * return the dedicated page installed by arch_setup_signal_trampoline(): on
 * aarch64 SCTLR_EL1.WXN is set, so a writable stack page is execute-never at
 * EL0 and the in-frame trampoline could never be fetched.
 */
uint64_t arch_signal_tramp_addr(struct mm_struct *mm, uint64_t stack_tramp_addr);

#endif /* _SIGNAL_H */
