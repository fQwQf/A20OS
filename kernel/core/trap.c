#include "cluster/ssi.h"
#include "core/trap.h"
#include "proc/proc.h"
#include "proc/signal.h"
#include "proc/coredump.h"
#include "sys/syscall.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "mm/mm.h"
#include "mm/frame.h"
#include "mm/fault.h"
#include "mm/vm.h"
#include "fs/vfs.h"
#include "core/stdio.h"
#include "core/panic.h"
#include "core/cpu.h"
#include "core/defs.h"
#include "core/consts.h"
#include "core/klog.h"
#include "core/kallsyms.h"
#include "core/preempt.h"
#include "core/perf.h"
#ifdef CONFIG_TRAP_STORM_TEST
#include "uapi/a20/trap_storm.h"
#endif

__attribute__((weak)) int arch_hyp_guest_trap(trap_context_t *ctx)
{
    (void)ctx;
    return 0;
}

__attribute__((weak)) int arch_fixup_kernel_mmio(trap_context_t *ctx)
{
    (void)ctx;
    return 0;
}

__attribute__((weak)) void arch_user_breakpoint(trap_context_t *ctx)
{
    (void)ctx;
}

__attribute__((weak)) int arch_handle_user_exception(trap_context_t *ctx,
                                                     reg_t code,
                                                     vaddr_t sepc,
                                                     vaddr_t stval)
{
    (void)ctx;
    (void)code;
    (void)sepc;
    (void)stval;
    return 0;
}

__attribute__((weak)) void arch_dump_trap_ring(void) {}
__attribute__((weak)) void arch_dump_trap_extra_context(const trap_context_t *ctx)
{
    (void)ctx;
}

static int fetch_user_insn(task_t *task, vaddr_t va, uint32_t *insn_out) {
    if (!task || !task->mm || !task->mm->pgdir || !insn_out)
        return 0;
    return mm_fetch_user_insn32(task->mm->pgdir, va, insn_out);
}

static int ktrap_diag_count = 0;

static void print_fatal_trap(const char *reason, reg_t cause, vaddr_t pc, vaddr_t addr) {
    panic_console_printf("\nKERNEL TRAP: %s cpu=%u scause=0x%lx sepc=0x%lx stval=0x%lx\n",
                         reason, cpu_current_id(), (unsigned long)cause,
                         (unsigned long)pc, (unsigned long)addr);
}

static void dump_trap_context(trap_context_t *ctx) {
    kerr("  regs: ra=0x%lx sp=0x%lx tp=0x%lx status=0x%lx\n",
         (unsigned long)TRAP_CTX_RA(ctx),
         (unsigned long)TRAP_CTX_SP(ctx),
         (unsigned long)TRAP_CTX_TP(ctx),
         (unsigned long)TRAP_CTX_STATUS(ctx));
    kerr("  regs: a0=0x%lx a1=0x%lx a2=0x%lx a3=0x%lx\n",
         (unsigned long)TRAP_CTX_ARG0(ctx),
         (unsigned long)TRAP_CTX_ARG1(ctx),
         (unsigned long)TRAP_CTX_ARG2(ctx),
         (unsigned long)TRAP_CTX_ARG3(ctx));
    kerr("  regs: a4=0x%lx a5=0x%lx a7=0x%lx\n",
         (unsigned long)TRAP_CTX_ARG4(ctx),
         (unsigned long)TRAP_CTX_ARG5(ctx),
         (unsigned long)TRAP_CTX_SYSCALL_NUM(ctx));
    arch_dump_trap_extra_context(ctx);
}

static void dump_kernel_backtrace(trap_context_t *ctx, vaddr_t pc, int max_frames) {
    kerr("  backtrace:\n");
    kerr("    [%d] pc=", 0);
    kallsyms_print(pc);
    kerr("\n");
    struct backtrace_frame frames[16];
    int n = arch_unwind_frames(TRAP_CTX_FP(ctx), frames, max_frames > 16 ? 16 : max_frames);
    for (int i = 0; i < n; i++) {
        kerr("    [%d] pc=", i + 1);
        kallsyms_print(frames[i].pc);
        kerr("\n");
    }
}

static void dump_fault_pte(task_t *task, vaddr_t va) {
    if (!task || !task->mm || !task->mm->pgdir)
        return;

    uintptr_t pte_slot = 0;
    pte_t pte_value = 0;
    mm_debug_pte_value(task->mm->pgdir, va, &pte_slot, &pte_value);
    kerr("  pte=%p value=0x%lx\n", (void *)pte_slot, pte_value);
    mm_leaf_info_t leaf;
    if (mm_query_leaf(task->mm->pgdir, va, &leaf)) {
        paddr_t page_pa = leaf.pa & ~(paddr_t)(PAGE_SIZE - 1);
        pfn_t pfn = phys_to_pfn(page_pa);
        if (pfn_valid(pfn)) {
            uint16_t refs;
            uint8_t frame_flags;
            uint8_t order;
            uint64_t frame_lock_flags = spin_lock_irqsave(&pfa.lock);
            refs = pfa.meta[pfn].refcount;
            frame_flags = pfa.meta[pfn].flags;
            order = pfa.meta[pfn].order;
            spin_unlock_irqrestore(&pfa.lock, frame_lock_flags);

            const uint32_t *words = (const uint32_t *)pfn_to_virt(pfn);
            kerr("  leaf: base=0x%lx pa=0x%lx pfn=%lu flags=0x%lx "
                 "frame_flags=0x%x refs=%u order=%u\n",
                 (unsigned long)leaf.base, (unsigned long)leaf.pa,
                 (unsigned long)pfn, (unsigned long)leaf.flags,
                 frame_flags, refs, order);
            kerr("  page_words: %08x %08x %08x %08x\n",
                 words[0], words[1], words[2], words[3]);
            const uint64_t *at_va = (const uint64_t *)
                ((const char *)pfn_to_virt(pfn) + (va & (PAGE_SIZE - 1)));
            if ((va & (PAGE_SIZE - 1)) <= PAGE_SIZE - 4 * sizeof(uint64_t))
                kerr("  va_words: %016lx %016lx %016lx %016lx\n",
                     (unsigned long)at_va[0], (unsigned long)at_va[1],
                     (unsigned long)at_va[2], (unsigned long)at_va[3]);
        }
    }
    kerr("  mm: brk=0x%lx start_brk=0x%lx stack=[0x%lx,0x%lx)\n",
         (unsigned long)task->mm->brk, (unsigned long)task->mm->start_brk,
         (unsigned long)task->mm->stack_bottom, (unsigned long)task->mm->stack_top);
    mm_seg_t *vma = mm_seg_find(task->mm, va & ~(PAGE_SIZE - 1));
    if (vma) {
        kerr("  vma=[0x%lx,0x%lx) flags=0x%lx pte_flags=0x%lx file=%lu off=0x%lx\n",
             vma->start, vma->end, vma->vm_flags, vma->pte_flags,
             (unsigned long)((vma->vm_flags & VM_FILE) && vma->file ? vma->file->identity : 0),
             vma->backing_offset);
        if ((vma->vm_flags & VM_FILE) && vma->file) {
            vfile_t *vf = vma->file;
            vfile_get(vf);
            if (vf) {
                kerr("  vma_file=%s\n", vf->path);
                vfs_put_file(vf);
            }
        }
    } else {
        kerr("  vma=<none> (mmap=%p, total_vm=%lu)\n",
             task->mm->mmap, (unsigned long)task->mm->total_vm);
        int nvma = 0;
        for (mm_seg_t *v = task->mm->mmap; v && nvma < 10; v = v->next, nvma++)
            kerr("    [%d] [0x%lx,0x%lx)\n", nvma,
                 (unsigned long)v->start, (unsigned long)v->end);
    }
    /* Physical-frame overlap diagnosis: dump the frame of the faulting VA
     * (and the stack frame) next to every VM_VMO mapping's frames.  If a
     * user stack frame collides with a VMO frame, ring writes are corrupting
     * the stack. */
    {
        mm_leaf_info_t leaf;
        if (mm_query_leaf(task->mm->pgdir, va & ~(PAGE_SIZE - 1), &leaf) == 0) {
            kerr("  [PFN] fault va=0x%lx -> pa=0x%lx pfn=%lu\n",
                 (unsigned long)(va & ~(PAGE_SIZE - 1)),
                 (unsigned long)leaf.pa,
                 (unsigned long)(leaf.pa >> 12));
            if (leaf.pa) {
                uint32_t *content = (uint32_t *)(leaf.pa + PAGE_OFFSET);
                kerr("  [CONTENT] va=0x%lx first=0x%08x\n",
                     (unsigned long)(va & ~(PAGE_SIZE - 1)),
                     (unsigned int)*content);
            }
        }
        for (mm_seg_t *v = task->mm->mmap; v; v = v->next) {
            if (!(v->vm_flags & VM_VMO) || !v->vmo)
                continue;
            if (mm_query_leaf(task->mm->pgdir, v->start, &leaf) == 0)
                kerr("  [PFN] vmo va=0x%lx -> pa=0x%lx pfn=%lu\n",
                     (unsigned long)v->start, (unsigned long)leaf.pa,
                     (unsigned long)(leaf.pa >> 12));
        }
    }

    /*
     * When the faulting address is not executable the way the CPU thinks it
     * should be, print a leaf that demonstrably *is* executable in the same
     * address space.  A single leaf tells you what the software believes; the
     * only way to tell a wrong flag apart from a working one is to hold the two
     * side by side and diff them.  On aarch64 this is what showed that the
     * sigreturn trampoline differed from working text in AP alone (01 vs 11) --
     * the WXN-forced "writable, therefore execute-never" pairing, which no
     * software-side reading of the PTE can reveal on its own.
     *
     * Only printed when it is diagnostic: the leaf lacks PTE_X, or the covering
     * VMA does not grant VM_EXEC.
     */
    {
        mm_leaf_info_t vleaf;
        int have_leaf = mm_query_leaf(task->mm->pgdir,
                                      va & ~(paddr_t)(PAGE_SIZE - 1), &vleaf);
        spin_lock(&task->mm->lock);
        mm_seg_t *vma = mm_seg_find(task->mm, va & ~(paddr_t)(PAGE_SIZE - 1));
        int suspect = (!have_leaf || !(vleaf.flags & PTE_X)) ||
                      (!vma || !(vma->vm_flags & VM_EXEC));
        if (suspect) {
            for (mm_seg_t *v = task->mm->mmap; v; v = v->next) {
                if (!(v->vm_flags & VM_EXEC))
                    continue;
                uintptr_t rslot = 0;
                pte_t rval = 0;
                mm_debug_pte_value(task->mm->pgdir, v->start, &rslot, &rval);
                kerr("  [REF-EXEC] va=0x%lx pte_flags=0x%lx pte=%p value=0x%lx\n",
                     (unsigned long)v->start, (unsigned long)v->pte_flags,
                     (void *)rslot, (unsigned long)rval);
                break;
            }
        }
        spin_unlock(&task->mm->lock);
    }
}

static int deliver_user_sync_signal_code(trap_context_t *ctx, int sig,
                                         int fatal_code, uintptr_t addr,
                                         int explicit_code, int use_explicit) {
    task_t *cur = proc_current();
    if (!cur || !cur->signals || !cur->pgdir) {
        printf("FATAL: pid=%d signal=%d (no signal state) pc=0x%lx\n",
               cur ? cur->pid : -1, sig,
               (unsigned long)TRAP_CTX_EPC(ctx));
        proc_exit_group(fatal_code);
    }

    if (!signal_task_user_handler_available(cur, sig)) {
        printf("FATAL: pid=%d signal=%d abi=%d pc=0x%lx sp=0x%lx comm=%s path=%s\n",
               cur->pid, sig, cur->abi_mode,
               (unsigned long)TRAP_CTX_EPC(ctx),
               (unsigned long)TRAP_CTX_SP(ctx),
               cur->name, cur->exec_path);
        /* CORE_DUMP_HOOK: for signals whose default action dumps core, emit
         * the ELF core file while the mm/registers are live and report the
         * WCOREDUMP exit status, mirroring the async fatal-signal path. */
        if (signal_dumps_core(sig)) {
            int dumped = coredump_on_fatal_signal(sig, ctx);
            fatal_code = signal_fatal_exit_code_dumped(sig, dumped);
        }
        proc_exit_group(fatal_code);
    }

    /* A CPU exception belongs to the faulting thread. Publishing it to the
     * process queue lets a sibling consume it with an unrelated context. */
    int code = explicit_code;
    if (!use_explicit) {
        code = sig == SIGBUS ? 2 : 1; /* BUS_ADRERR for failed file-backed I/O. */
        if (sig == SIGSEGV && cur->mm) {
            uint64_t flags = spin_lock_irqsave(&cur->mm->lock);
            if (mm_seg_find(cur->mm, addr))
                code = 2; /* SEGV_ACCERR: a mapping exists but denies this access. */
            spin_unlock_irqrestore(&cur->mm->lock, flags);
        }
    }
    if (signal_send_thread_fault(cur->pid, sig, addr, code) < 0)
        proc_exit_group(fatal_code);
    signal_deliver_user(ctx);
    return 1;
}

static int deliver_user_sync_signal(trap_context_t *ctx, int sig, int fatal_code, uintptr_t addr) {
    return deliver_user_sync_signal_code(ctx, sig, fatal_code, addr, 0, 0);
}

int trap_deliver_user_sync_signal(trap_context_t *ctx, int sig,
                                  uintptr_t addr, int si_code) {
    return deliver_user_sync_signal_code(ctx, sig, -sig, addr, si_code, 1);
}

static int user_sync_signal_is_handled(task_t *task, int sig) {
    if (!task || !task->signals || !task->pgdir)
        return 0;

    return signal_task_user_handler_available(task, sig);
}

/*
 * Called from __trap_from_kernel when the interrupted kernel stack pointer
 * is corrupted.  Classifies the corruption (out-of-range or freed-page),
 * dumps task context, and panics.  Runs on a dedicated emergency stack;
 * never returns.
 */
void trap_sp_corrupted_report(unsigned long bad_sp, unsigned long sstatus,
                              unsigned long sepc, unsigned long stval)
{
    panic_console_printf("\nKERNEL TRAP: corrupted kernel sp detected cpu=%u "
                         "bad_sp=0x%lx sstatus=0x%lx sepc=0x%lx stval=0x%lx\n",
                         cpu_current_id(), bad_sp, sstatus, sepc, stval);
    task_t *cur = proc_current();

    kerr("[TRAP] corrupted kernel sp detected");
    kerr("[TRAP]   bad_sp=0x%lx sstatus=0x%lx sepc=0x%lx stval=0x%lx",
         bad_sp, sstatus, sepc, stval);

    if (bad_sp >= g_pfa_direct_map_end) {
        kerr("[TRAP]   sp beyond direct map end 0x%llx — unmapped region",
             (unsigned long long)g_pfa_direct_map_end);
    } else if (g_pfa_freemap) {
        pfn_t pfn = phys_to_pfn((paddr_t)bad_sp - PAGE_OFFSET);
        if (pfn == PFN_NONE) {
            kerr("[TRAP]   sp maps to unmanaged physical address 0x%llx",
                 (unsigned long long)(bad_sp - PAGE_OFFSET));
        } else {
            int on_freemap = (g_pfa_freemap[pfn >> 3] >> (pfn & 7)) & 1;
            if (on_freemap)
                kerr("[TRAP]   pfn %u sits on buddy free list — "
                     "use-after-free of stack page", pfn);
            else
                kerr("[TRAP]   pfn %u valid, not on free list", pfn);
        }
    }

    if (cur) {
        kerr("[TRAP]   current: pid=%d tgid=%d ppid=%d "
             "kstack_base=%p kstack=0x%lx state=%d",
             cur->pid, cur->tgid, cur->ppid,
             cur->kstack_base, (unsigned long)cur->kstack, cur->state);
    } else {
        kerr("[TRAP]   current: NULL");
    }

    kerr("[TRAP] refusing to save registers through a corrupted stack");
    pfa_hist_dump();
    panic("trap: corrupted kernel stack pointer");
}

static void user_trap_handler(trap_context_t *ctx) {
    ARCH_TRAP_FAST_RETURN_DISARM(ctx);
    reg_t scause = arch_read_cause();
    /* arch_read_cause() re-reads the cause register; on LoongArch a pending
     * interrupt bit can clear between the dispatch site's read and this one,
     * and the arch declares that value harmless. */
    if (ARCH_TRAP_CAUSE_IS_SPURIOUS(scause))
        return;
    task_t *current = proc_current();
    if (current && current->pgdir)
        current->trap_ctx = ctx;

    if (scause & CAUSE_INTR_MASK) {
#ifndef ARCH_TRAP_PRESERVES_ADDR_SPACE_TOKEN
        TRAP_CTX_KScratch0(ctx) = arch_read_addr_space_token();
#endif
        arch_handle_irq(scause & CAUSE_CODE_MASK, 1);
        if (current && current->pid >= 4)
            ktrace_trap("[TRAP] irq done: pid=%d sig_deliver...\n", current->pid);
        if (proc_current() != current)
            return;
        proc_check_exit_pending();
    } else {
        reg_t code = scause & CAUSE_CODE_MASK;
        task_t *cur = current;
        if (code == CAUSE_ECALL_U) {
            if (cur) cur->fault_storm_count = 0;
#ifndef ARCH_TRAP_PRESERVES_ADDR_SPACE_TOKEN
            TRAP_CTX_KScratch0(ctx) = arch_read_addr_space_token();
#endif
            ARCH_TRAP_FAST_RETURN_ARM(ctx);
            arch_advance_syscall_epc(ctx);
            arch_syscall_dispatch_enter();
            syscall_dispatch(ctx);
            arch_syscall_dispatch_leave();
            proc_check_exit_pending();
            return;
        }
        /* stval has no syscall or interrupt semantics.  sepc is already in
         * the saved frame.  Delay both until a synchronous non-ecall trap so
         * successful syscalls avoid two emulated CSR reads under QEMU TCG. */
        vaddr_t stval = arch_read_tval();
        vaddr_t sepc = TRAP_CTX_EPC(ctx);
        int page_fault = code == CAUSE_LOAD_PAGE_FAULT ||
                         code == CAUSE_STORE_PAGE_FAULT ||
                         code == CAUSE_INSN_PAGE_FAULT ||
                         code == CAUSE_PAGE_MODIFICATION;
        if (cur && page_fault) {
            uint64_t now = timer_get_ticks();
            /* A successful fix must let this instruction make progress.
             * Age the streak so legitimate accessed-bit refaults over a long
             * lifetime cannot be mistaken for one tight retry loop. */
            if (!cur->fault_storm_count || cur->fault_storm_pc != sepc ||
                cur->fault_storm_va != stval || cur->fault_storm_cause != code ||
                now - cur->fault_storm_start > TICKS_PER_SEC) {
                cur->fault_storm_pc = sepc;
                cur->fault_storm_va = stval;
                cur->fault_storm_cause = code;
                cur->fault_storm_start = now;
                cur->fault_storm_count = 1;
            } else if (++cur->fault_storm_count >= 4096) {
                a20_perf_count(A20_PERF_TRAP_STORMS);
                kerr("[TRAP-STORM] pid=%d pc=0x%lx va=0x%lx cause=%lu count=%u\n",
                     cur->pid, (unsigned long)sepc, (unsigned long)stval,
                     (unsigned long)code, cur->fault_storm_count);
                arch_dump_trap_ring();
                dump_trap_context(ctx);
                dump_fault_pte(cur, stval);
                dump_fault_pte(cur, sepc);
                /* Do not deliver a catchable signal that can restart the same
                 * broken retry path. Other tasks must retain the CPU. */
                proc_exit_group(-SIGKILL);
            }
        } else if (cur) {
            cur->fault_storm_count = 0;
        }
#ifdef CONFIG_TRAP_STORM_TEST
        /* Test injection: report a fault at the designated address as repaired
         * without changing its mapping, so the instruction refaults with no
         * signal and no syscall in between.  That is the shape the detector
         * above exists to catch, and it cannot be produced from userspace --
         * every signal-delivery round trip is an rt_sigreturn ecall, which
         * resets the streak.  Compiled in only for the TRAP_STORM_TEST build. */
        if (cur && page_fault && stval == A20_TRAP_STORM_TEST_VA)
            return;
#endif
#ifndef ARCH_TRAP_PRESERVES_ADDR_SPACE_TOKEN
        TRAP_CTX_KScratch0(ctx) = arch_read_addr_space_token();
#endif
        if (code == CAUSE_LOAD_PAGE_FAULT || code == CAUSE_STORE_PAGE_FAULT || code == CAUSE_INSN_PAGE_FAULT) {
            enum mm_fault_access access =
                code == CAUSE_STORE_PAGE_FAULT ? MM_FAULT_ACCESS_WRITE :
                code == CAUSE_INSN_PAGE_FAULT ? MM_FAULT_ACCESS_EXEC :
                                                MM_FAULT_ACCESS_READ;
            /* The MM dispatcher distinguishes missing mappings from
             * present leaves. Resolve COW or dirty-bit faults only after
             * finding a present leaf that needs write repair. */
            int fault = handle_demand_fault_access(cur, stval, access);
            if (fault == 0) {
                signal_deliver_user(ctx);
                return;
            }
            /*
             * Demand paging may drop mm->lock for file I/O. Another thread can
             * complete the same mapping between our first present-PTE check
             * and a failed/redundant demand-fault attempt.
             */
            if (handle_present_page_fault(cur, stval, access) == 0) {
                signal_deliver_user(ctx);
                return;
            }
            /*
             * A failing demand fault may itself have queued this task's death:
             * a memory-limit charge failure fires the OOM kill before the
             * fault path reports -ENOMEM.  A pending fatal signal must take
             * precedence over a synthesized SIGSEGV so an OOM victim dies
             * from its kill, mirroring Linux's fatal-signal-pending handling
             * of VM_FAULT_OOM.
             */
            if (signal_task_has_fatal(cur)) {
                signal_deliver_user(ctx);
                return;
            }
            if (fault == -EIO && deliver_user_sync_signal(ctx, SIGBUS, -SIGBUS, stval))
                return;
            if (user_sync_signal_is_handled(cur, SIGSEGV)) {
                if (deliver_user_sync_signal(ctx, SIGSEGV, -SIGSEGV, stval))
                    return;
            }
            printf("SIGSEGV: pid=%d code=%lu sepc=0x%lx stval=0x%lx abi=%d\n",
                  cur ? cur->pid : -1, (unsigned long)code,
                  (unsigned long)sepc, (unsigned long)stval,
                   cur ? (int)cur->abi_mode : -1);
            if (arch_is_kernel_address((void *)stval))
                printf("SIGSEGV: !!! user fault on KERNEL address stval=0x%lx (kernel page leak)\n",
                       (unsigned long)stval);
            arch_dump_trap_ring();
            /* A repaired fault never needs to walk the instruction mapping. */
            uint32_t user_insn;
            if (fetch_user_insn(cur, sepc, &user_insn))
                kerr("  insn@sepc=0x%08x\n", user_insn);
            dump_trap_context(ctx);
            kerr("  [FAULT-VA] stval=0x%lx\n", (unsigned long)stval);
            dump_fault_pte(cur, stval);
            kerr("  [FAULT-PC] sepc=0x%lx\n", (unsigned long)sepc);
            dump_fault_pte(cur, sepc);
            if (TRAP_CTX_ARG0(ctx) != stval) {
                kerr("  [FAULT-A0] a0=0x%lx\n",
                     (unsigned long)TRAP_CTX_ARG0(ctx));
                dump_fault_pte(cur, TRAP_CTX_ARG0(ctx));
            }
            if (TRAP_CTX_SP(ctx) != stval) {
                kerr("  [FAULT-SP] sp=0x%lx\n",
                     (unsigned long)TRAP_CTX_SP(ctx));
                dump_fault_pte(cur, TRAP_CTX_SP(ctx));
            }
            if (TRAP_CTX_FP(ctx) && TRAP_CTX_FP(ctx) != stval) {
                kerr("  [FAULT-FP] fp=0x%lx\n",
                     (unsigned long)TRAP_CTX_FP(ctx));
                dump_fault_pte(cur, TRAP_CTX_FP(ctx));
            }
            if (deliver_user_sync_signal(ctx, SIGSEGV, -SIGSEGV, stval))
                return;
            proc_exit_group(-SIGSEGV);
        } else if (code == CAUSE_PAGE_MODIFICATION) {
            /*
             * LoongArch PME: hardware write to a V=1, D=0 page.
             * Two cases:
             *   1. COW page: PTE_COW set, W/D cleared intentionally → allocate copy.
             *   2. Clean tracking: page is writable but D was 0 (e.g. after
             *      fork/exec page-table copy). Set D=1 and retry.
             */
            task_t *cur = proc_current();
            if (handle_cow_fault(cur, stval) == 0) {
                return;
            }
            /* Case 2: just set D=1 in the existing PTE if it's writable */
            if (cur && cur->mm && mm_mark_leaf_dirty_if_writable(cur->mm->pgdir, stval) == 0)
                return;
            /*
             * User programs may deliberately probe write protection and handle
             * SIGSEGV, e.g. lmbench's protection-fault benchmark.  Do not dump
             * every expected user fault to the serial console; default/unhandled
             * signals are still reported by deliver_user_sync_signal().
             */
            if (deliver_user_sync_signal(ctx, SIGSEGV, -SIGSEGV, stval))
                return;
            proc_exit_group(-SIGSEGV);
        } else if (arch_is_user_page_permission_fault(code)) {
            /* LoongArch reports access-permission failures separately from
             * invalid-page faults.  They are user protection violations and
             * must be delivered as SIGSEGV rather than treated as an unknown
             * kernel exception. */
            if (deliver_user_sync_signal(ctx, SIGSEGV, -SIGSEGV, stval))
                return;
            proc_exit_group(-SIGSEGV);
        } else if (code == CAUSE_INSN_FAULT || code == CAUSE_LOAD_FAULT || code == CAUSE_STORE_FAULT) {
            if (arch_handle_user_exception(ctx, code, sepc, stval))
                return;
            printf("ADE/ALE: pid=%d sepc=0x%lx stval=0x%lx code=%lu\n",
                  cur ? cur->pid : -1, (unsigned long)sepc, (unsigned long)stval, (unsigned long)code);
            uint32_t user_insn;
            if (fetch_user_insn(cur, sepc, &user_insn))
                kerr("  insn@sepc=0x%08x\n", user_insn);
            dump_fault_pte(cur, sepc);
            dump_trap_context(ctx);
            if (deliver_user_sync_signal(ctx, SIGSEGV, -SIGSEGV, stval))
                return;
            proc_exit_group(-SIGSEGV);
        } else if (code == CAUSE_ILLEGAL_INSN) {
            if (arch_handle_user_exception(ctx, code, sepc, stval))
                return;
            uint32_t user_insn;
            int have_user_insn = fetch_user_insn(cur, sepc, &user_insn);
            printf("SIGILL: pid=%d sepc=0x%lx stval=0x%lx",
                  cur ? cur->pid : -1, (unsigned long)sepc, (unsigned long)stval);
#ifdef CONFIG_TRAP_ESR_DIAG
            printf(" esr=0x%lx ec=0x%lx", (unsigned long)arch_read_esr(),
                   (unsigned long)((arch_read_esr() >> 26) & 0x3fUL));
#endif
            if (have_user_insn)
                printf(" insn=0x%08x", user_insn);
            printf("\n");
            dump_fault_pte(cur, sepc);
            if (deliver_user_sync_signal(ctx, SIGILL, -SIGILL, sepc))
                return;
            kerr("User Illegal Instruction: pid=%d sepc=0x%lx stval=0x%lx\n",
                 cur ? cur->pid : -1, sepc, stval);
            if (cur && cur->mm) {
                mm_leaf_info_t leaf;
                extern void frame_trace_dump_pfn(pfn_t pfn);
                if (mm_query_leaf(cur->mm->pgdir, sepc & ~(PAGE_SIZE - 1),
                                  &leaf) == 0 && leaf.pa) {
                    uint32_t *content = (uint32_t *)(leaf.pa + PAGE_OFFSET);
                    kerr("  [CONTENT] sepc=0x%lx pa=0x%lx first=0x%08x\n",
                         (unsigned long)sepc, (unsigned long)leaf.pa,
                         (unsigned int)*content);
                    frame_trace_dump_pfn((pfn_t)(leaf.pa >> 12));
                }
            }
            if (have_user_insn)
                kerr("  insn@sepc=0x%08x\n", user_insn);
            dump_trap_context(ctx);
            proc_exit_group(-SIGILL);
        } else if (code == CAUSE_BREAKPOINT) {
            printf("SIGTRAP: pid=%d sepc=0x%lx stval=0x%lx\n",
                  cur ? cur->pid : -1, (unsigned long)sepc, (unsigned long)stval);
            arch_user_breakpoint(ctx);
            if (deliver_user_sync_signal(ctx, SIGTRAP, -SIGTRAP, sepc))
                return;
            proc_exit_group(-SIGTRAP);
        } else {
            if (arch_handle_user_exception(ctx, code, sepc, stval))
                return;
            kerr("TRAP EXCEPTION: scause=0x%lx code=%lu sepc=0x%lx stval=0x%lx\n",
                   scause, code, sepc, stval);
            proc_exit_group(-1);
        }
    }
    proc_check_exit_pending();
    {
        task_t *t = proc_current();
        if (t && t->mm)
            signal_deliver_user(ctx);
    }
    proc_check_exit_pending();
}

void trap_handler(trap_context_t *ctx)
{
    if (!cluster_ssi_intercept(ctx))
        user_trap_handler(ctx);
    /*
     * All user trap exits share this safe point. A reschedule IPI or a timer
     * interrupt may have arrived while the task was in a long syscall; the
     * persistent request is consumed here, never in the IPI handler.
     */
    if (arch_syscall_resched_allowed())
        (void)proc_sched_safe_point();
    cluster_ssi_before_user(ctx);
}

void kernel_trap_handler(trap_context_t *ctx) {
    reg_t scause = arch_read_cause();
    /* See user_trap_handler: this second cause read can race the interrupt
     * source's deassertion and observe a value the arch declares harmless. */
    if (ARCH_TRAP_CAUSE_IS_SPURIOUS(scause))
        return;

    /* Architecture guest-trap hooks run before host trap-frame bookkeeping. */
    if (arch_hyp_guest_trap(ctx))
        return;
    if (!(scause & CAUSE_INTR_MASK) && arch_fixup_kernel_mmio(ctx))
        return;

    TRAP_CTX_KScratch0(ctx) = arch_read_addr_space_token();
    vaddr_t sepc = arch_read_epc();
    vaddr_t stval = arch_read_tval();

    if (scause & CAUSE_INTR_MASK) {
        hardirq_enter();
        arch_handle_irq(scause & CAUSE_CODE_MASK, 0);
        hardirq_exit();
#if defined(CONFIG_KERNEL_PREEMPT) && !defined(ARCH_IRQ_WAS_ENABLED_IN_TRAP)
#error "CONFIG_KERNEL_PREEMPT is on but this arch does not define ARCH_IRQ_WAS_ENABLED_IN_TRAP; there is no weak default, because one that returns 0 would make the config a silent lie"
#endif
        /*
         * The one point where a kernel-mode task may lose the CPU.  Only the
         * interrupt branch gets it: a synchronous exception is still on the
         * faulting code's own stack and has no safe resumption point of its
         * own.  The interrupt branch does, because the task's kstack still
         * holds [interrupted kernel frame][CPU frame][trap_context] under the
         * C frames of this handler, so a switch-out here resumes later by
         * unwinding straight back through the interrupt epilogue -- no new
         * assembly, no separate resume trampoline.
         */
        if (ARCH_IRQ_WAS_ENABLED_IN_TRAP(ctx))
            kernel_preempt_at_irq_return();
        return;
    } else {
        reg_t code = scause & CAUSE_CODE_MASK;
        task_t *cur = proc_current();

        if (code == CAUSE_ECALL_U) {
            arch_advance_syscall_epc(ctx);
        } else if (code == CAUSE_LOAD_PAGE_FAULT ||
                   code == CAUSE_STORE_PAGE_FAULT ||
                   code == CAUSE_INSN_PAGE_FAULT ||
                   code == CAUSE_PAGE_MODIFICATION) {
            bool user_address = cur && cur->mm && stval < USER_VA_LIMIT;
            if (user_address) {
                if (code == CAUSE_STORE_PAGE_FAULT || code == CAUSE_PAGE_MODIFICATION) {
                    if (handle_cow_fault(cur, stval) == 0) {
                        return;
                    }
                }
                enum mm_fault_access access =
                    (code == CAUSE_STORE_PAGE_FAULT ||
                     code == CAUSE_PAGE_MODIFICATION) ? MM_FAULT_ACCESS_WRITE :
                    code == CAUSE_INSN_PAGE_FAULT ? MM_FAULT_ACCESS_EXEC :
                                                   MM_FAULT_ACCESS_READ;
                if (handle_present_page_fault(cur, stval, access) == 0) {
                    return;
                }
                if (handle_demand_fault_access(cur, stval, access) == 0) {
                    return;
                }
                if (handle_present_page_fault(cur, stval, access) == 0) {
                    return;
                }
            }
            if (!user_address)
                print_fatal_trap("Unhandled kernel page fault", scause, sepc, stval);

            kerr("\n========== KERNEL PAGE FAULT ==========\n");
            kerr("Kernel failed to access user address. code=%lu\n", code);
            kerr("pid=%d sepc(ERA)=0x%lx stval(BADV)=0x%lx\n", cur ? cur->pid : -1, sepc, stval);
            dump_trap_context(ctx);
            dump_kernel_backtrace(ctx, sepc, 16);

            if (user_address) {
                proc_exit_group(-SIGSEGV);
            }
            panic("Unhandled kernel page fault");

        } else if (code == CAUSE_INSN_FAULT || code == CAUSE_LOAD_FAULT || code == CAUSE_STORE_FAULT) {
            print_fatal_trap("Kernel Address Error", scause, sepc, stval);
            kerr("\n========== KERNEL OOPS ==========\n");
            kerr("Kernel Address Error: code=%lu\n", code);
            kerr("Faulting PC (ERA): 0x%lx\n", sepc);
            kerr("Fault Address (BADV): 0x%lx\n", stval);
#ifdef CONFIG_TRAP_ESR_DIAG
            uint64_t esr = arch_read_esr();
            kerr("AArch64 ESR_EL1=0x%lx (EC=0x%lx ISS=0x%lx)\n",
                 esr, (esr >> 26) & 0x3fUL, esr & 0x1ffffffUL);
#endif
            kerr("Current Task: pid=%d name=%s\n", cur ? cur->pid : -1, cur ? cur->name : "?");
            dump_trap_context(ctx);
            dump_kernel_backtrace(ctx, sepc, 16);
            kerr("=================================\n");
            panic("Kernel Address Error");

        } else if (code == CAUSE_ILLEGAL_INSN) {
            print_fatal_trap("Kernel Illegal Instruction", scause, sepc, stval);
            kerr("\n========== KERNEL OOPS ==========\n");
            kerr("Kernel Illegal Instruction at sepc=0x%lx\n", sepc);
#ifdef CONFIG_TRAP_ESR_DIAG
            kerr("AArch64 ESR_EL1=0x%lx (EC=0x%lx ISS=0x%lx), FAR_EL1=0x%lx\n",
                 arch_read_esr(), (arch_read_esr() >> 26) & 0x3fUL,
                 arch_read_esr() & 0x1ffffffUL, stval);
#endif
            dump_trap_context(ctx);
            panic("Kernel Illegal Instruction");
        } else {
            print_fatal_trap("Unhandled kernel trap", scause, sepc, stval);
            if (ktrap_diag_count < 5) {
                ktrap_diag_count++;
                kerr("KERNEL TRAP: scause=0x%lx sepc=0x%lx stval=0x%lx code=%lu\n",
                       scause, sepc, stval, code);
                kerr("[KTRAP] pid=%d name=%s ra=0x%lx a0=0x%lx\n",
                        cur ? cur->pid : -1, cur ? cur->name : "?",
                        TRAP_CTX_RA(ctx), TRAP_CTX_ARG0(ctx));
            }
            panic("Unhandled kernel trap");
        }
    }
}
