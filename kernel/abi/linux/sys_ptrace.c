/*
 * A20OS — Linux ABI ptrace(2) wrapper.
 *
 * LINUX_ABI_BOUNDARY_CONTRACT: this file translates the Linux ptrace
 * request/argument shapes and per-arch struct user_regs_struct layouts into
 * the kernel-internal debugging interface (proc_debug_*, kernel/proc/
 * debug.c).  No ptrace state lives here; the kernel-internal layer owns the
 * trace state machine and is ABI-agnostic (a Native ABI debugger maps onto
 * the same surface).
 */

#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"
#include "proc/debug.h"
#include "abi/linux/ptrace_layout.h"
#include "core/errno.h"
#include "security/audit.h"

/* ptrace request numbers (Linux ABI) */
#define PTRACE_TRACEME      0
#define PTRACE_PEEKTEXT     1
#define PTRACE_PEEKDATA     2
#define PTRACE_PEEKUSER     3
#define PTRACE_POKETEXT     4
#define PTRACE_POKEDATA     5
#define PTRACE_POKEUSER     6
#define PTRACE_CONT         7
#define PTRACE_KILL         8
#define PTRACE_SINGLESTEP   9
#define PTRACE_GETREGS      12
#define PTRACE_SETREGS      13
#define PTRACE_GETFPREGS    14
#define PTRACE_SETFPREGS    15
#define PTRACE_ATTACH       16
#define PTRACE_DETACH       17
#define PTRACE_SYSCALL      24
#define PTRACE_SETOPTIONS   0x4200
#define PTRACE_GETEVENTMSG  0x4201
#define PTRACE_GETSIGINFO   0x4202
#define PTRACE_SETSIGINFO   0x4203
#define PTRACE_GETREGSET    0x4204
#define PTRACE_SETREGSET    0x4205
#define PTRACE_SEIZE        0x4206
#define PTRACE_INTERRUPT    0x4207

#define PTRACE_O_TRACESYSGOOD 0x00000001
#define PTRACE_O_TRACEEXEC    0x00000010
#define PTRACE_O_TRACEEXIT    0x00000040
#define PTRACE_O_EXITKILL     0x00100000

#define NT_PRSTATUS  1
#define NT_FPREGSET  2

/* Per-arch Linux register-file layouts live in kernel/arch/<arch>/platform/
 * arch_hooks.c (linux_arch_* / linux_arch_user_offset); common code only
 * calls those hooks.  Buffer sizes use the worst-case counts so the caller
 * never needs arch branches. */

static int64_t ptrace_user_reg(int pid, void *addr, void *data, int write)
{
    if (!linux_arch_has_peekuser())
        return -EIO;
    unsigned long off = (unsigned long)addr;
    if (off % sizeof(unsigned long) ||
        off / sizeof(unsigned long) >= (unsigned long)linux_arch_regs_count())
        return -EIO;
    proc_debug_regs_t regs;
    int ret = proc_debug_getregs(pid, &regs);
    if (ret) return ret;
    unsigned long buf[LINUX_ARCH_MAX_REGS];
    linux_arch_regs_export(&regs, buf);
    if (!write) return (int64_t)buf[off / sizeof(unsigned long)];
    buf[off / sizeof(unsigned long)] = (unsigned long)data;
    int imp = linux_arch_regs_import(&regs, buf);
    return imp ? imp : proc_debug_setregs(pid, &regs);
}

static int64_t ptrace_xfer_regs(int pid, void *udst, int write, int fp)
{
    proc_debug_regs_t regs;
    if (!fp) {
        unsigned long buf[LINUX_ARCH_MAX_REGS];
        size_t n = (size_t)linux_arch_regs_count() * sizeof(unsigned long);
        if (write) {
            if (copy_from_user(buf, udst, n) < 0) return -EFAULT;
            int ret = proc_debug_getregs(pid, &regs);
            if (ret) return ret;
            ret = linux_arch_regs_import(&regs, buf);
            return ret ? ret : proc_debug_setregs(pid, &regs);
        }
        int ret = proc_debug_getregs(pid, &regs);
        if (ret) return ret;
        linux_arch_regs_export(&regs, buf);
        return copy_to_user(udst, buf, n) < 0 ? -EFAULT : 0;
    }
    unsigned long buf[LINUX_ARCH_MAX_FPREGS];
    size_t n = (size_t)linux_arch_fpregs_count() * sizeof(unsigned long);
    if (write) {
        if (copy_from_user(buf, udst, n) < 0) return -EFAULT;
        int ret = proc_debug_getregs(pid, &regs);
        if (ret) return ret;
        linux_arch_fpregs_import(&regs, buf);
        return proc_debug_setregs(pid, &regs);
    }
    int ret = proc_debug_getregs(pid, &regs);
    if (ret) return ret;
    linux_arch_fpregs_export(&regs, buf);
    return copy_to_user(udst, buf, n) < 0 ? -EFAULT : 0;
}

static int64_t ptrace_regset(int pid, void *addr, void *data, int write)
{
    struct { void *base; size_t len; } iov;
    if (!data || copy_from_user(&iov, data, sizeof(iov)) < 0)
        return -EFAULT;
    int kind = (int)(long)addr;
    if (kind != NT_PRSTATUS && kind != NT_FPREGSET)
        return -EINVAL;
    int fp = (kind == NT_FPREGSET);
    size_t n = (size_t)(fp ? linux_arch_fpregs_count() : linux_arch_regs_count())
               * sizeof(unsigned long);
    if (iov.len < n)
        return -EINVAL;
    int64_t r = ptrace_xfer_regs(pid, iov.base, write, fp);
    if (r || write)
        return r;
    iov.len = n;
    return copy_to_user(data, &iov, sizeof(iov)) < 0 ? -EFAULT : 0;
}

static int64_t ptrace_setoptions(int pid, unsigned long opts)
{
    unsigned long known = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC |
                          PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL;
    if (opts & ~known)
        return -EINVAL;
    unsigned long mapped = 0;
    if (opts & PTRACE_O_TRACESYSGOOD) mapped |= PT_DEBUG_FLAG_SYSGOOD;
    if (opts & PTRACE_O_TRACEEXEC)    mapped |= PT_DEBUG_FLAG_TRACEEXEC;
    if (opts & PTRACE_O_TRACEEXIT)    mapped |= PT_DEBUG_FLAG_TRACEEXIT;
    if (opts & PTRACE_O_EXITKILL)     mapped |= PT_DEBUG_FLAG_EXITKILL;
    return proc_debug_setoptions(pid, mapped);
}

static int64_t ptrace_siginfo(int pid, void *data, int write)
{
    if (!data) return -EIO;
    arch_siginfo_t si;
    if (!write) {
        int ret = proc_debug_getsiginfo(pid, &si, sizeof(si));
        if (ret) return ret;
        return copy_to_user(data, &si, sizeof(si)) < 0 ? -EFAULT : 0;
    }
    if (copy_from_user(&si, data, sizeof(si)) < 0) return -EFAULT;
    return proc_debug_setsiginfo(pid, &si, sizeof(si));
}

static int64_t ptrace_dispatch_regs(int request, int pid, void *addr, void *data)
{
    switch (request) {
    case PTRACE_PEEKUSER:  return ptrace_user_reg(pid, addr, data, 0);
    case PTRACE_POKEUSER:  return ptrace_user_reg(pid, addr, data, 1);
    case PTRACE_GETREGS:   return data ? ptrace_xfer_regs(pid, data, 0, 0) : -EIO;
    case PTRACE_SETREGS:   return data ? ptrace_xfer_regs(pid, data, 1, 0) : -EIO;
    case PTRACE_GETFPREGS: return data ? ptrace_xfer_regs(pid, data, 0, 1) : -EIO;
    case PTRACE_SETFPREGS: return data ? ptrace_xfer_regs(pid, data, 1, 1) : -EIO;
    case PTRACE_SETOPTIONS:return ptrace_setoptions(pid, (unsigned long)data);
    case PTRACE_GETEVENTMSG: {
        if (!data) return -EIO;
        long msg = 0;
        int ret = proc_debug_geteventmsg(pid, &msg);
        return ret ? ret : (copy_to_user(data, &msg, sizeof(msg)) < 0 ? -EFAULT : 0);
    }
    case PTRACE_GETSIGINFO: return ptrace_siginfo(pid, data, 0);
    case PTRACE_SETSIGINFO: return ptrace_siginfo(pid, data, 1);
    case PTRACE_GETREGSET:  return ptrace_regset(pid, addr, data, 0);
    case PTRACE_SETREGSET:  return ptrace_regset(pid, addr, data, 1);
    default:                return -EIO;
    }
}

static int64_t ptrace_impl(int request, int pid, void *addr, void *data)
{
    switch (request) {
    case PTRACE_TRACEME: return proc_debug_traceme();
    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA: {
        long val = 0;
        int ret = proc_debug_peek_word(pid, (uintptr_t)addr, &val);
        return ret ? ret : val;
    }
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA:  return proc_debug_poke_word(pid, (uintptr_t)addr, (long)data);
    case PTRACE_CONT:      return proc_debug_resume(pid, (int)(long)data, PT_DEBUG_RESUME_CONT);
    case PTRACE_SYSCALL:   return proc_debug_resume(pid, (int)(long)data, PT_DEBUG_RESUME_SYSCALL);
    case PTRACE_SINGLESTEP:return proc_debug_singlestep(pid, (int)(long)data);
    case PTRACE_KILL:      return proc_debug_kill(pid);
    case PTRACE_ATTACH:    return proc_debug_attach(pid);
    case PTRACE_SEIZE:     return proc_debug_seize(pid);
    case PTRACE_INTERRUPT: return proc_debug_interrupt(pid);
    case PTRACE_DETACH:    return proc_debug_detach(pid, (int)(long)data);
    default:               return ptrace_dispatch_regs(request, pid, addr, data);
    }
}

/*
 * Audit the operations that change trace state or tracee memory/registers.
 * Read-only PEEK/GET requests are deliberately excluded: a polling debugger
 * would otherwise evict every other security event from the bounded ring.
 */
static int ptrace_request_is_sensitive(int request)
{
    switch (request) {
    case PTRACE_TRACEME:
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA:
    case PTRACE_POKEUSER:
    case PTRACE_ATTACH:
    case PTRACE_SEIZE:
    case PTRACE_INTERRUPT:
    case PTRACE_KILL:
    case PTRACE_DETACH:
    case PTRACE_SETREGS:
    case PTRACE_SETFPREGS:
    case PTRACE_SETOPTIONS:
    case PTRACE_SETSIGINFO:
    case PTRACE_SETREGSET:
        return 1;
    default:
        return 0;
    }
}

int64_t sys_ptrace(int request, int pid, void *addr, void *data)
{
    int64_t r = ptrace_impl(request, pid, addr, data);
    if (ptrace_request_is_sensitive(request)) {
        sec_audit_log(SEC_AUDIT_PTRACE, r < 0 ? (int32_t)r : 0,
                      (uint64_t)(uint32_t)request, (uint64_t)(uint32_t)pid);
    }
    return r;
}
