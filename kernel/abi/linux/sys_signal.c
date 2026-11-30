#include "syscall_impl.h"
#include "proc/proc_internal.h"
#include "proc/signal_core.h"

static int signal_send_permission(task_t *self, task_t *target) {
    sec_cred_t *ss = task_cred_snapshot(self);
    sec_cred_t *ts = task_cred_snapshot(target);
    if (!ss || !ts)
        return -EPERM;
    return a20_signal_kill_permission(proc_has_cap(self, CAP_KILL),
                                      (uint32_t)ss->v.uid,
                                      (uint32_t)ss->v.euid,
                                      (uint32_t)ts->v.uid,
                                      (uint32_t)ts->v.suid);
}

/*
 * Process-group signal delivery for the kill(2) path.
 *
 * By default a process-group send must apply the same credential rule as
 * kill(pid, sig).  The old unchecked proc_kill_pgid() primitive let a task
 * that ended up sharing a pgid with a process of another uid signal it; it
 * had no remaining in-kernel callers and was removed rather than kept as a
 * bypass.  signum == 0 is the permission probe and sends nothing.
 */
static int signal_send_pgid_checked(task_t *self, int pgid, int signum,
                                    int skip_self) {
    int count = 0;
    int max_pid = proc_pid_max();
    for (int p = 2; p <= max_pid; p++) {
        task_t *target = proc_find_get_user(p);
        if (!target)
            continue;
        int match = target->pgid == pgid && (!skip_self || target != self);
        if (match && signal_send_permission(self, target) >= 0) {
            if (signum == 0)
                count++;
            else if (signal_send_user(target->pid, signum) == 0)
                count++;
        }
        proc_put(target);
    }
    return count ? 0 : -ESRCH;
}

int64_t sys_kill(int pid, int sig) {
    if (sig < 0 || sig >= NSIG) return -EINVAL;
    if (sig == 0) {
        /* kill(pid, 0) is a pure permission probe.  Returning 0 before the
         * permission check made every pid observable and contradicted the
         * non-zero-signal path, which does check. */
        task_t *self = proc_current();
        if (!self) return -ESRCH;
        if (pid > 0) {
            task_t *target = proc_find_get_user(pid);
            if (!target)
                return -ESRCH;
            int perm = signal_send_permission(self, target);
            proc_put(target);
            return perm < 0 ? perm : 0;
        }
        if (pid == 0)
            return signal_send_pgid_checked(self, self->pgid, 0, 0);
        if (pid < -1)
            return signal_send_pgid_checked(self, -pid, 0, 0);
        int max_pid = proc_pid_max();
        for (int p = 2; p <= max_pid; p++) {
            task_t *target = proc_find_get_user(p);
            if (!target)
                continue;
            if (target != self && target->mm != NULL &&
                signal_send_permission(self, target) >= 0) {
                proc_put(target);
                return 0;
            }
            proc_put(target);
        }
        return -ESRCH;
    }
    if (pid > 0) {
        task_t *self = proc_current();
        task_t *target = proc_find_get_user(pid);
        if (!target) return -ESRCH;
        int perm = signal_send_permission(self, target);
        proc_put(target);
        if (perm < 0) return perm;
        return proc_kill(pid, sig);
    }
    if (pid == 0) {
        task_t *self = proc_current();
        if (!self) return -ESRCH;
        return signal_send_pgid_checked(self, self->pgid, sig, 0);
    }
    if (pid < -1) {
        task_t *self = proc_current();
        if (!self) return -ESRCH;
        return signal_send_pgid_checked(self, -pid, sig, 0);
    }

    task_t *self = proc_current();
    int self_tgid = self ? (self->tgid > 0 ? self->tgid : self->pid) : 0;
    int count = 0;
    int max_pid = proc_pid_max();
    for (int p = 2; p <= max_pid; p++) {
        task_t *target = proc_find_get_user(p);
        if (!target)
            continue;
        int tgid = target->tgid > 0 ? target->tgid : target->pid;
        /* kill(-1) addresses processes once, excluding the caller and PID1.
         * Iterating every TID can redeliver a catchable signal on other CPUs
         * after the first thread consumed it. Kernel workers are not user
         * processes even when they carry the shared kernel page table. */
        if (target->pid == tgid && tgid != self_tgid && target->mm) {
            int perm = signal_send_permission(proc_current(), target);
            if (perm >= 0 && proc_kill(target->pid, sig) == 0)
                count++;
        }
        proc_put(target);
    }
    return count ? 0 : -ESRCH;
}

int64_t sys_tgkill(int tgid, int tid, int sig) {
    task_t *self = proc_current();
    task_t *target = proc_find_get_user(tid);
    if (!target) return -ESRCH;
    if (target->state == PROC_ZOMBIE) {
        proc_put(target);
        return -ESRCH;
    }
    int target_tgid = target->tgid > 0 ? target->tgid : target->pid;
    if (target_tgid != tgid) {
        proc_put(target);
        return -ESRCH;
    }
    int perm = signal_send_permission(self, target);
    proc_put(target);
    if (perm < 0) return perm;
    if (sig == 0) return 0;
    return signal_send_thread_user(tid, sig);
}

int64_t sys_tkill(int tid, int sig) {
    task_t *self = proc_current();
    task_t *target = proc_find_get_user(tid);
    if (!target) return -ESRCH;
    if (target->state == PROC_ZOMBIE) {
        proc_put(target);
        return -ESRCH;
    }
    int perm = signal_send_permission(self, target);
    proc_put(target);
    if (perm < 0) return perm;
    if (sig == 0) return 0;
    return signal_send_thread_user(tid, sig);
}

int64_t sys_rt_sigqueueinfo(int tgid, int sig, void *uinfo) {
    if (sig <= 0 || sig >= NSIG) return -EINVAL;
    if (!uinfo) return -EFAULT;
    task_t *self = proc_current();
    task_t *target = proc_find_get_user(tgid);
    if (!target) return -ESRCH;
    int perm = signal_send_permission(self, target);
    proc_put(target);
    if (perm < 0) return perm;
    uint8_t info[SIGNAL_INFO_SIZE];
    if (copy_from_user(info, uinfo, sizeof(info)) < 0) return -EFAULT;
    *(int *)info = sig;
    return signal_send_info(tgid, sig, info, sizeof(info));
}

int64_t sys_sigaction(int signum, void *act, void *oldact, size_t sigsetsize) {
    return sys_sigaction_impl(signum, act, oldact, sigsetsize);
}

int64_t sys_sigprocmask(int how, void *set, void *oldset, size_t sigsetsize) {
    return sys_sigprocmask_impl(how, set, oldset, sigsetsize);
}

int64_t sys_sigreturn(trap_context_t *ctx) {
    /*
     * Linux syscall 139 is rt_sigreturn on RISC-V, LoongArch and AArch64.
     * Restoring from task->sig_saved_ctx is not sufficient: it is only one
     * slot per task, so nested or adjacent signal delivery can corrupt the
     * context that user space expects rt_sigreturn to restore from its stack
     * frame.  The rt frame is the ABI source of truth.
     */
    return sys_rt_sigreturn_impl(ctx);
}

int64_t sys_sigsuspend(void *mask, size_t sigsetsize) {
    task_t *t = proc_current();
    if (!t || !t->signals || !mask) return -EINVAL;
    if (sigsetsize != ARCH_SIGSET_SIZE) return -EINVAL;

    arch_sigset_t user_mask;
    if (copy_from_user(&user_mask, mask, sizeof(user_mask)) < 0) return -EFAULT;

    /* Can't block SIGKILL or SIGSTOP */
    uint64_t new_mask = arch_user_sigset_to_kernel(&user_mask);
    new_mask = a20_signal_temporary_mask(new_mask);

    /*
     * SIGNAL_MASK_PARK_PROTOCOL: park_lock excludes the sender's wake half
     * while the temporary mask is published and the Park token is prepared.
     */
    signal_state_t *ss = (signal_state_t *)t->signals;
    proc_wait_token_t token = {0};
    /* park_lock -> signal_state.lock; no global task lock takes part in the
     * park protocol. */
    uint64_t park_flags = spin_lock_irqsave(&t->park_lock);
    uint64_t signal_flags = spin_lock_irqsave(&ss->lock);
    t->sigsuspend_old_blocked = t->sig_blocked;
    t->sigsuspend_active = 1;
    t->sig_blocked = new_mask;
    spin_unlock_irqrestore(&ss->lock, signal_flags);
    if (!signal_task_has_unblocked(t))
        token = proc_park_prepare_locked(PROC_WAIT_INTERRUPTIBLE, 0);
    spin_unlock_irqrestore(&t->park_lock, park_flags);

    if (token.task) {
        (void)proc_park_commit(token);
        proc_park_finish(token);
    }
    return -EINTR;
}

int64_t sys_sigaltstack(void *ss, void *old_ss) {
    task_t *t = proc_current();
    if (!t || !t->signals) return -EINVAL;
    signal_state_t *signal_state = (signal_state_t *)t->signals;

    /* Return current alt-stack info if requested */
    if (old_ss) {
        arch_sigaltstack_t cur;
        memset(&cur, 0, sizeof(cur));
        uint64_t flags = spin_lock_irqsave(&signal_state->lock);
        cur.ss_sp    = t->sigaltstack.ss_sp;
        cur.ss_size  = t->sigaltstack.ss_size;
        cur.ss_flags = t->sigaltstack.ss_flags;
        spin_unlock_irqrestore(&signal_state->lock, flags);
        if (cur.ss_flags & SS_DISABLE)
            cur.ss_flags = SS_DISABLE;
        else
            cur.ss_flags = 0;
        if (copy_to_user(old_ss, &cur, sizeof(cur)) < 0)
            return -EFAULT;
    }

    /* Set new alt-stack if requested */
    if (ss) {
        arch_sigaltstack_t new_ss;
        if (copy_from_user(&new_ss, ss, sizeof(new_ss)) < 0)
            return -EFAULT;
        int altstack_err =
            a20_signal_sigaltstack_valid(new_ss.ss_flags, new_ss.ss_size,
                                         MINSIGSTKSZ);
        if (altstack_err < 0)
            return altstack_err;
        uint64_t flags = spin_lock_irqsave(&signal_state->lock);
        if (new_ss.ss_flags & SS_DISABLE) {
            t->sigaltstack.ss_sp    = 0;
            t->sigaltstack.ss_size  = 0;
            t->sigaltstack.ss_flags = SS_DISABLE;
        } else {
            if (new_ss.ss_size < MINSIGSTKSZ)
            {
                spin_unlock_irqrestore(&signal_state->lock, flags);
                return -ENOMEM;
            }
            t->sigaltstack.ss_sp    = new_ss.ss_sp;
            t->sigaltstack.ss_size  = new_ss.ss_size;
            t->sigaltstack.ss_flags = 0;
        }
        spin_unlock_irqrestore(&signal_state->lock, flags);
    }

    return 0;
}

int64_t sys_sigtimedwait(const uint64_t *set, void *info, const void *timeout, size_t sigsetsize) {
    task_t *t = proc_current();
    if (!t || !t->signals || !set) return -EINVAL;
    if (sigsetsize != ARCH_SIGSET_SIZE) return -EINVAL;

    arch_sigset_t user_mask;
    if (copy_from_user(&user_mask, set, sizeof(user_mask)) < 0) return -EFAULT;
    uint64_t mask = arch_user_sigset_to_kernel(&user_mask);
    uint64_t until = 0;
    int poll_only = 0;
    if (timeout) {
        uint64_t to[2];
        if (copy_from_user(to, timeout, sizeof(to)) < 0) return -EFAULT;
        uint64_t sec = to[0];
        uint64_t nsec = to[1];
        if (nsec >= 1000000000ULL) return -EINVAL;
        if (sec == 0 && nsec == 0)
            poll_only = 1;
        else {
            uint64_t ticks = sec * TICKS_PER_SEC +
                             nsec * TICKS_PER_SEC / 1000000000ULL;
            until = timer_get_ticks() + (ticks ? ticks : 1);
        }
    }

    signal_state_t *ss = (signal_state_t *)t->signals;
    uint8_t infobuf[SIGNAL_INFO_SIZE];
    memset(infobuf, 0, sizeof(infobuf));

    for (;;) {
        proc_wait_token_t token = {0};
        int selected = 0;
        /* park_lock -> signal_state.lock; no global task lock takes part in
         * the park protocol. */
        uint64_t park_flags = spin_lock_irqsave(&t->park_lock);
        uint64_t signal_flags = spin_lock_irqsave(&ss->lock);
        /* Rust owns the select+consume transaction (lowest matching,
         * thread occurrence preferred, blocked signals included). */
        if (a20_signal_pending_union(ss->pending, t->thread_pending) & mask) {
            a20_signal_queue_state_t st = signal_queue_state_fill(t, ss);
            int has_info = 0;
            selected = a20_signal_take_matching_locked(&st, mask, infobuf,
                                                       sizeof(infobuf),
                                                       &has_info);
            if (selected && !has_info)
                *(int *)infobuf = selected;
        } else if (!poll_only) {
            t->sigwait_mask = mask;
            t->sigwait_active = 1;
        }
        spin_unlock_irqrestore(&ss->lock, signal_flags);
        if (!selected && !poll_only)
            token = proc_park_prepare_locked(PROC_WAIT_INTERRUPTIBLE, until);
        spin_unlock_irqrestore(&t->park_lock, park_flags);

        if (selected) {
            if (info && copy_to_user(info, infobuf, sizeof(infobuf)) < 0)
                return -EFAULT;
            return selected;
        }
        if (poll_only)
            return -EAGAIN;
        if (!token.task) {
            signal_flags = spin_lock_irqsave(&ss->lock);
            t->sigwait_active = 0;
            t->sigwait_mask = 0;
            spin_unlock_irqrestore(&ss->lock, signal_flags);
            return -EAGAIN;
        }

        proc_wake_reason_t reason = proc_park_commit(token);
        proc_park_finish(token);

        signal_flags = spin_lock_irqsave(&ss->lock);
        t->sigwait_active = 0;
        t->sigwait_mask = 0;
        int has_matching =
            (a20_signal_pending_union(ss->pending, t->thread_pending) & mask) != 0;
        spin_unlock_irqrestore(&ss->lock, signal_flags);

        if (reason == PROC_WAKE_TIMEOUT && !has_matching)
            return -EAGAIN;
        if (proc_wake_reason_is_task_interrupt(reason) &&
            !has_matching &&
            signal_task_has_unblocked(t))
            return -EINTR;
        /* A matching queued signal is consumed at the top of the loop. */
    }
}

int64_t sys_rt_sigpending(void *set, size_t sigsetsize) {
    if (!set) return -EFAULT;
    if (sigsetsize != ARCH_SIGSET_SIZE) return -EINVAL;
    task_t *t = proc_current();
    if (!t || !t->signals) return -EINVAL;
    uint64_t pending = signal_task_pending_blocked(t);
    arch_sigset_t user_pending = arch_user_sigset_from_kernel(pending);
    if (copy_to_user(set, &user_pending, sizeof(user_pending)) < 0) return -EFAULT;
    return 0;
}

/* rt_tgsigqueueinfo(2): queue a signal to a specific thread of a tgid. */
int64_t sys_rt_tgsigqueueinfo(int tgid, int tid, int sig, void *uinfo)
{
    if (sig <= 0 || sig >= NSIG)
        return -EINVAL;
    if (!uinfo)
        return -EFAULT;
    task_t *self = proc_current();
    task_t *target = proc_find_get_user(tid);
    if (!target)
        return -ESRCH;
    if (target->tgid != tgid) {
        proc_put(target);
        return -ESRCH;
    }
    int perm = signal_send_permission(self, target);
    proc_put(target);
    if (perm < 0)
        return perm;
    uint8_t info[SIGNAL_INFO_SIZE];
    if (copy_from_user(info, uinfo, sizeof(info)) < 0)
        return -EFAULT;
    *(int *)info = sig;
    return signal_send_info(tid, sig, info, sizeof(info));
}
