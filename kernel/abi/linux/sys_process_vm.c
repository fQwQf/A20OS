#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"
#include "abi/linux/pidfd.h"

#include "mm/process_vm.h"
#include "proc/proc.h"

/*
 * process_vm_readv(2)/process_vm_writev(2) and process_madvise(2).
 *
 * process_vm_* copy iovec lists between the caller and a target task using
 * the target's page table directly (kernel/mm/process_vm.c).  process_madvise
 * applies an madvise hint to a target task's address range.
 */

struct linux_iovec {
    void *iov_base;
    size_t iov_len;
};

#define PROCESS_VM_MAX_IOV 32

/* Stack-sized iovec storage; Linux caps iovcnt at UIO_MAXIOV (1024) but the
 * syscall layer limits it to a value safe for a kernel stack buffer. */
#define PROCESS_VM_IOV_STACK 32

static int process_vm_check_target(task_t *self, task_t *target)
{
    if (!target)
        return -ESRCH;
    if (target->state == PROC_ZOMBIE)
        return -ESRCH;
    /* A process always has access to its own memory. */
    if (self && self != target &&
        !proc_has_cap(self, CAP_SYS_PTRACE) &&
        !proc_task_may_access(self, target))
        return -EPERM;
    if (!target->mm)
        return -EPERM;
    return 0;
}

#ifdef CONFIG_PROCESS_VM_RUST
int a20_process_vm_target_get(int pid, task_t **target_out)
{
    if (!target_out)
        return -EINVAL;
    *target_out = NULL;
    task_t *self = proc_current();
    task_t *target = proc_find_get_user(pid);
    int error = process_vm_check_target(self, target);
    if (error < 0) {
        if (target) proc_put(target);
        return error;
    }
    *target_out = target;
    return 0;
}

void a20_process_vm_target_put(task_t *target) { proc_put(target); }
long a20_process_vm_copy_from_user(void *dst, const void *src, size_t len)
{
    return copy_from_user(dst, src, len);
}
long a20_process_vm_copy_to_user(void *dst, const void *src, size_t len)
{
    return copy_to_user(dst, src, len);
}
void *a20_process_vm_scratch_buffer(size_t len) { return proc_scratch_buffer(len); }
#endif

#ifndef CONFIG_PROCESS_VM_RUST
static int64_t process_vm_io_common(int pid, const void *riov,
                                    unsigned long riovcnt,
                                    const void *wiov, unsigned long wiovcnt,
                                    unsigned long flags, int to_target)
{
    (void)flags;
    if (riovcnt > PROCESS_VM_MAX_IOV || wiovcnt > PROCESS_VM_MAX_IOV)
        return -EINVAL;

    /* Copy iovec arrays into stack buffers (the scratch buffer is reused by
     * the per-chunk copy below, so it must not hold the arrays). */
    struct linux_iovec rlocal[PROCESS_VM_IOV_STACK];
    struct linux_iovec wlocal[PROCESS_VM_IOV_STACK];
    if (riovcnt) {
        if (copy_from_user(rlocal, riov,
                           riovcnt * sizeof(struct linux_iovec)) < 0)
            return -EFAULT;
    }
    if (wiovcnt) {
        if (copy_from_user(wlocal, wiov,
                           wiovcnt * sizeof(struct linux_iovec)) < 0)
            return -EFAULT;
    }

    task_t *self = proc_current();
    task_t *target = proc_find_get_user(pid);
    int perr = process_vm_check_target(self, target);
    if (perr < 0) {
        if (target) proc_put(target);
        return perr;
    }

    long total = 0;
    unsigned long ri = 0, wi = 0;
    size_t roff = 0, woff = 0;
    while (ri < riovcnt && wi < wiovcnt) {
        size_t rlen = rlocal[ri].iov_len - roff;
        size_t wlen = wlocal[wi].iov_len - woff;
        if (rlen == 0 && wlen == 0) { ri++; wi++; roff = woff = 0; continue; }
        if (rlen == 0) { ri++; roff = 0; continue; }
        if (wlen == 0) { wi++; woff = 0; continue; }

        size_t n = rlen < wlen ? rlen : wlen;
        /* Chunked copy through a small kernel scratch buffer. */
        size_t done = 0;
        while (done < n) {
            size_t chunk = n - done;
            if (chunk > 65536)
                chunk = 65536;
            char *kbuf = proc_scratch_buffer(chunk);
            if (!kbuf) {
                if (target) proc_put(target);
                return total + (long)done > 0 ? total + (long)done : -ENOMEM;
            }
            long r;
            if (to_target) {
                /* Copy caller user buffer -> kernel, then kernel -> target. */
                if (copy_from_user(kbuf,
                                   (const char *)wlocal[wi].iov_base + woff + done,
                                   chunk) < 0) {
                    if (target) proc_put(target);
                    return total + (long)done > 0 ? total + (long)done : -EFAULT;
                }
                r = process_vm_write_kernel(
                    target, (char *)rlocal[ri].iov_base + roff + done,
                    kbuf, chunk);
            } else {
                /* Copy target -> kernel, then kernel -> caller user buffer. */
                r = process_vm_read_kernel(
                    target, (const char *)rlocal[ri].iov_base + roff + done,
                    kbuf, chunk);
                if (r > 0 && copy_to_user(
                        (char *)wlocal[wi].iov_base + woff + done,
                        kbuf, (size_t)r) < 0) {
                    if (target) proc_put(target);
                    return total + (long)done > 0 ? total + (long)done : -EFAULT;
                }
            }
            if (r <= 0) {
                if (target) proc_put(target);
                return total + (long)done > 0 ? total + (long)done
                                               : (r < 0 ? r : -EFAULT);
            }
            done += (size_t)r;
        }
        total += (long)n;
        roff += n; woff += n;
        if (roff == rlocal[ri].iov_len) { ri++; roff = 0; }
        if (woff == wlocal[wi].iov_len) { wi++; woff = 0; }
    }
    if (target) proc_put(target);
    return total;
}
#endif

int64_t sys_process_vm_readv(int pid, const void *lvec, unsigned long liovcnt,
                             const void *rvec, unsigned long riovcnt,
                             unsigned long flags)
{
#ifdef CONFIG_PROCESS_VM_RUST
    extern long a20_sys_process_vm_readv_rust(int, const void *, size_t,
                                               const void *, size_t, size_t);
    return a20_sys_process_vm_readv_rust(pid, lvec, liovcnt, rvec, riovcnt, flags);
#else
    /* Linux: lvec = local (caller) buffers, rvec = remote (target) buffers.
     * We copy from the remote to the local. */
    return process_vm_io_common(pid, rvec, riovcnt, lvec, liovcnt, flags, 0);
#endif
}

int64_t sys_process_vm_writev(int pid, const void *lvec, unsigned long liovcnt,
                              const void *rvec, unsigned long riovcnt,
                              unsigned long flags)
{
#ifdef CONFIG_PROCESS_VM_RUST
    extern long a20_sys_process_vm_writev_rust(int, const void *, size_t,
                                                const void *, size_t, size_t);
    return a20_sys_process_vm_writev_rust(pid, lvec, liovcnt, rvec, riovcnt, flags);
#else
    return process_vm_io_common(pid, rvec, riovcnt, lvec, liovcnt, flags, 1);
#endif
}

int64_t sys_process_madvise(int pidfd, const void *iov, unsigned long iovcnt,
                            int advice, unsigned long flags)
{
    if (flags != 0)
        return -EINVAL;
    if (iovcnt > PROCESS_VM_MAX_IOV)
        return -EINVAL;

    struct linux_iovec local[PROCESS_VM_IOV_STACK];
    if (iovcnt > 0) {
        if (!iov ||
            copy_from_user(local, iov,
                           iovcnt * sizeof(struct linux_iovec)) < 0)
            return -EFAULT;
    }

    task_t *self = proc_current();
    task_t *target = linux_pidfd_get_task_ref(pidfd);
    if (!target)
        return -EBADF;
    int perr = process_vm_check_target(self, target);
    if (perr < 0) {
        proc_put(target);
        return perr;
    }
    mm_struct_t *mm = proc_task_get_mm(target);
    if (!mm) {
        proc_put(target);
        return -ESRCH;
    }

    int64_t total = 0;
    for (unsigned long i = 0; i < iovcnt; i++) {
        int64_t r = linux_madvise_mm(target, mm,
                                     (uint64_t)(uintptr_t)local[i].iov_base,
                                     local[i].iov_len, advice);
        if (r < 0) {
            mm_destroy(mm);
            proc_put(target);
            return total > 0 ? total : r;
        }
        if (local[i].iov_len > (size_t)INT64_MAX - (size_t)total)
            total = INT64_MAX;
        else
            total += (int64_t)local[i].iov_len;
    }
    mm_destroy(mm);
    proc_put(target);
    return total;
}

int64_t sys_process_mrelease(int pidfd, unsigned flags)
{
    if (flags != 0)
        return -EINVAL;
    if (pidfd < 0)
        return -EINVAL;
    /* Validate that the descriptor really is a pidfd before reporting the
     * capability as absent, so a wrong fd is still diagnosed as -EBADF. */
    task_t *target = linux_pidfd_get_task_ref(pidfd);
    if (!target)
        return -EBADF;
    proc_put(target);

    /* process_mrelease(2) releases the memory of a zombie whose mm the pidfd
     * is keeping alive.  A20OS has no such state to release: a pidfd here
     * pins a task reference, but task_t has no detached mm and the address
     * space is already reclaimed when the task exits. There is nothing to
     * detach; success would promise a memory release that never happened. */
    return -ENOSYS;
}
