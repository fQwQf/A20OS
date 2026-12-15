#ifndef _ARCH_X86_64_SYSCALL_HOOK_H
#define _ARCH_X86_64_SYSCALL_HOOK_H

#include "abi/linux/syscall_entry.h"
#include "syscall_nr_x86_64.h"

/*
 * x86_64 user programs use Linux syscall numbers/semantics, which differ from
 * the kernel-internal generic ABI.  Map the host syscall number and rewrite
 * any arguments that have an x86-specific layout before generic dispatch.
 */
static inline void arch_syscall_adjust_args(linux_syscall_args_t *args)
{
    if (args->ctx && args->ctx->trapno == 0x80ULL) {
        /* Linux x86_64 IA32 int $0x80 compatibility entry (used by Wine WoW64
         * ntdll for set_thread_area(243) and modify_ldt(123)). */
        uint32_t ia32_nr = (uint32_t)args->ctx->rax;
        args->arg[0] = (uint32_t)args->ctx->rbx;
        args->arg[1] = (uint32_t)args->ctx->rcx;
        args->arg[2] = (uint32_t)args->ctx->rdx;
        args->arg[3] = (uint32_t)args->ctx->rsi;
        args->arg[4] = (uint32_t)args->ctx->rdi;
        args->arg[5] = (uint32_t)args->ctx->rbp;
        switch (ia32_nr) {
        case 123U: /* __NR_ia32_modify_ldt (0x7b) */
            args->nr = SYS_modify_ldt;
            return;
        case 243U: /* __NR_ia32_set_thread_area (0xf3) */
            args->nr = SYS_ia32_set_thread_area;
            return;
        case 244U: /* __NR_ia32_get_thread_area (0xf4) */
            args->nr = SYS_ia32_get_thread_area;
            return;
        default:
            args->nr = (uint32_t)-1;
            return;
        }
    }

    uint32_t host_nr = args->nr;
    uint32_t kernel_nr = x86_syscall_to_kernel_nr(host_nr);

    if (kernel_nr != (uint32_t)-1) {
        args->nr = kernel_nr;
        x86_syscall_rewrite_args(host_nr, args);
    }
}

static inline void arch_adjust_clone_args(linux_syscall_args_t *args)
{
    uint64_t tmp = args->arg[3];
    args->arg[3] = args->arg[4];
    args->arg[4] = tmp;
}

#endif /* _ARCH_X86_64_SYSCALL_HOOK_H */
