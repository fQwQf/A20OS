    .altmacro
    .section .text
    .align 16

    .macro isr_no_err vec
    .globl isr_stub_\vec
isr_stub_\vec:
    pushq $0
    pushq $\vec
    jmp   isr_common
    .endm

    .macro isr_err vec
    .globl isr_stub_\vec
isr_stub_\vec:
    pushq $\vec
    jmp   isr_common
    .endm

isr_common:
    /* Allocate trap_context_t (240B) plus one ABI-alignment slot (8B).
     * The CPU frame and vec/error pair leave RSP 8 mod 16; C callees require
     * it 16-byte aligned before call (248 + 56 = 304 = 19 * 16). */
    subq  $248, %rsp

    /* Save general-purpose registers into trap_context_t */
    movq  %rax, 0(%rsp)
    movq  %rbx, 8(%rsp)
    movq  %rcx, 16(%rsp)
    movq  %rdx, 24(%rsp)
    movq  %rsi, 32(%rsp)
    movq  %rdi, 40(%rsp)
    movq  %rbp, 48(%rsp)
    /* rsp is filled later from CPU-pushed frame */
    movq  %r8,  64(%rsp)
    movq  %r9,  72(%rsp)
    movq  %r10, 80(%rsp)
    movq  %r11, 88(%rsp)
    movq  %r12, 96(%rsp)
    movq  %r13, 104(%rsp)
    movq  %r14, 112(%rsp)
    movq  %r15, 120(%rsp)

    /*
     * In 64-bit mode, IDT entries push SS/RSP/RFLAGS/CS/RIP even when the
     * interrupt stays at the same CPL.  Error-code vectors plus the ISR
     * stubs leave vec/error/RIP/CS/RFLAGS/RSP/SS at the same offsets for
     * user and kernel entries.
     */

    /* Copy CPU-pushed values into trap_context_t */
    movq  264(%rsp), %rax
    movq  %rax, 128(%rsp)       /* ctx->rip */

    movq  280(%rsp), %rax
    movq  %rax, 136(%rsp)       /* ctx->rflags */

    movq  272(%rsp), %rax
    movq  %rax, 144(%rsp)       /* ctx->cs */

    movq  296(%rsp), %rax
    movq  %rax, 152(%rsp)       /* ctx->ss: always pushed in long mode */
    movq  288(%rsp), %rax
    movq  %rax, 56(%rsp)        /* ctx->rsp */

    /* Preserve raw vector, hardware error code, and zero pad. */
    movq  248(%rsp), %rax
    movq  %rax, 208(%rsp)       /* ctx->trapno */
    movq  256(%rsp), %rax
    movq  %rax, 216(%rsp)       /* ctx->error_code */
    movq  $0, 232(%rsp)         /* ctx->_pad_trap */

    /* Detect actual GS state rather than interrupted CPL: an NMI can land
     * in the entry/exit SWAPGS window while CS still says kernel. Kernel
     * per-CPU area addresses are upper canonical; arch_prctl only accepts
     * lower user bases. The alignment slot records whether this entry
     * swapped GS. */
    movq  $0, 240(%rsp)
    movl  $0xC0000101, %ecx
    rdmsr
    testl %edx, %edx
    js    .Lisr_kernel_gs
    swapgs
    lfence
    movq  $1, 240(%rsp)
.Lisr_kernel_gs:
    /* The kernel GS base now addresses the per-CPU area in both branches
     * (offset 0 = task pointer, see struct x86_64_cpu_area). */
    movq  %gs:0, %rax
    movq  %rax, 160(%rsp)       /* ctx->kernel_tp = task pointer */

    /* User GS/FS bases need no saving: MSR_FS_BASE still holds the user TLS
     * (kernel code never rewrites it) and MSR_KERNEL_GS_BASE holds the user
     * GS base parked at user-mode time.  SWAPGS bookkeeping above plus the
     * final SWAPGS before IRET preserve both without any MSR access here. */

    /* Read CR2 strictly on #PF (vec 14); clear kscratch0 and cr2 to 0 on
     * #GP, #SS, and all other traps so stale CR2 never leaks. */
    xorl  %eax, %eax
    cmpq  $14, 248(%rsp)
    jne   .Lisr_cr2_done
    movq  %cr2, %rax
.Lisr_cr2_done:
    movq  %rax, 168(%rsp)       /* ctx->kscratch0 */
    movq  %rax, 224(%rsp)       /* ctx->cr2 */

    /* Save the per-task kernel stack top for future CPL3 -> CPL0 traps. */
    movq  $0, 176(%rsp)
    movq  144(%rsp), %rax       /* ctx->cs */
    testq $3, %rax
    jz    3f
    leaq  304(%rsp), %rax
    movq  %rax, 176(%rsp)       /* ctx->kernel_stack_top */
3:

    /* A kernel IRQ may interrupt the now-preemptible syscall handler.  Save
     * its outer syscall state in fields unused by kernel-mode trap frames. */
    movq  144(%rsp), %rax
    testq $3, %rax
    jnz   5f
    leaq  176(%rsp), %rdi
    leaq  192(%rsp), %rsi
    leaq  200(%rsp), %rdx
    call  x86_64_save_trap_state
5:

    /* Save CPU-local trap variables. */
    movq  248(%rsp), %rax       /* vec */
    cmpq  $0x80, %rax
    je    .Ltrap_cause_ready    /* int $0x80 syscall */
    cmpq  $3, %rax
    je    .Ltrap_cause_ready    /* #BP (int3) -> CAUSE_BREAKPOINT (3) */
    cmpq  $6, %rax
    jne   .Ltrap_not_invalid_opcode
    movq  $2, %rax              /* #UD -> CAUSE_ILLEGAL_INSN */
    jmp   .Ltrap_cause_ready
.Ltrap_not_invalid_opcode:
    cmpq  $12, %rax
    jne   .Ltrap_not_stack_fault
    movq  $5, %rax              /* #SS -> CAUSE_LOAD_FAULT */
    jmp   .Ltrap_cause_ready
.Ltrap_not_stack_fault:
    cmpq  $13, %rax
    jne   .Ltrap_not_general_protection
    movq  $1, %rax              /* #GP -> CAUSE_INSN_FAULT */
    jmp   .Ltrap_cause_ready
.Ltrap_not_general_protection:
    cmpq  $14, %rax
    jne   .Ltrap_not_page_fault
    movq  256(%rsp), %rcx       /* CPU-pushed #PF error code */
    movq  $13, %rax             /* read -> CAUSE_LOAD_PAGE_FAULT */
    testq $0x10, %rcx           /* instruction fetch */
    jz    .Ltrap_page_fault_not_exec
    movq  $12, %rax             /* CAUSE_INSN_PAGE_FAULT */
    jmp   .Ltrap_cause_ready
.Ltrap_page_fault_not_exec:
    testq $0x2, %rcx            /* write access */
    jz    .Ltrap_cause_ready
    movq  $14, %rax             /* CAUSE_STORE_PAGE_FAULT */
    jmp   .Ltrap_cause_ready
.Ltrap_not_page_fault:
    cmpq  $32, %rax
    jae   .Ltrap_irq_cause
    addq  $0x100, %rax          /* 0x100 + vec (#DE, #DB, #MF, #AC, #XM, etc.) */
    jmp   .Ltrap_cause_ready
.Ltrap_irq_cause:
    btsq  $63, %rax             /* Set CAUSE_INTR_MASK for IRQs */
.Ltrap_cause_ready:
    movq  %rax, %rdi
    movq  128(%rsp), %rsi       /* ctx->rip */
    movq  168(%rsp), %rdx       /* ctx->kscratch0 (CR2) */
    call  x86_64_set_trap_state

    /* Dispatch by the interrupted privilege level.  User-mode page faults
     * and other exceptions must go through trap_handler so demand paging,
     * COW, and signal delivery work. */
    movq  144(%rsp), %rax
    testq $3, %rax
    jz    kernel_trap

    /* User-mode interrupt */
    movq  %rsp, %rdi
    call  trap_handler
    jmp   __return_to_user

kernel_trap:
    movq  %rsp, %rdi
    call  kernel_trap_handler

    /* Restore an interrupted syscall's cause/epc/tval before its C handler
     * resumes and reads the CPU-local trap state. */
    movq  176(%rsp), %rdi
    movq  192(%rsp), %rsi
    movq  200(%rsp), %rdx
    call  x86_64_restore_trap_state

    /* No FS-base restore: kernel execution never rewrites MSR_FS_BASE (the
     * stack-protected canary is an absolute-addressed global now), so the
     * user TLS survives every kernel trap untouched.  The former restore
     * here also covered an IRQ landing between __return_to_user's FS write
     * and iretq, which no longer exists. */

    /* Restore the common CPU-pushed frame in case C modified it. */
    movq  128(%rsp), %rax
    movq  %rax, 264(%rsp)       /* RIP */

    movq  136(%rsp), %rax
    movq  %rax, 280(%rsp)       /* RFLAGS */

    movq  144(%rsp), %rax
    movq  %rax, 272(%rsp)       /* CS */

    /* Long mode pushes RSP and SS for every IDT entry.  Restore both saved
     * slots for user and kernel traps after the C handler returns. */
    movq  152(%rsp), %rax
    movq  %rax, 296(%rsp)       /* SS */
    movq  56(%rsp), %rax
    movq  %rax, 288(%rsp)       /* old RSP */

    /* Undo a window NMI's SWAPGS; no C code runs after this point. */
    cmpq  $0, 240(%rsp)
    je    .Lkernel_gs_restored
    swapgs
.Lkernel_gs_restored:
    /* Restore general-purpose registers */
    movq  0(%rsp), %rax
    movq  8(%rsp), %rbx
    movq  16(%rsp), %rcx
    movq  24(%rsp), %rdx
    movq  32(%rsp), %rsi
    movq  40(%rsp), %rdi
    movq  48(%rsp), %rbp
    movq  64(%rsp), %r8
    movq  72(%rsp), %r9
    movq  80(%rsp), %r10
    movq  88(%rsp), %r11
    movq  96(%rsp), %r12
    movq  104(%rsp), %r13
    movq  112(%rsp), %r14
    movq  120(%rsp), %r15

    /* Free trap_context_t and its ABI-alignment slot. */
    addq  $248, %rsp

    /* Skip vec and error_code (or 0 and vec) from ISR stub */
    addq  $16, %rsp

    iretq

    /*
     * syscall/sysret fast system call entry.
     *
     * The user library (musl x86_64 Linux ABI) issues the "syscall"
     * instruction, but the kernel only had an IDT entry for "int $0x80".
     * MSR_STAR/LSTAR/SFMASK and EFER.SCE are enabled in trap_init.
     *
     * On entry:
     *   rax = syscall number
     *   rdi/rsi/rdx/r10/r8/r9 = arguments
     *   rcx = user RIP
     *   r11 = user RFLAGS
     *   rsp = user RSP
     *
     * We construct a trap_context_t in the pre-allocated slot at the top of
     * the kernel stack and call trap_handler, then return via
     * __return_to_user (which uses iretq) so we do not need sysret.
     */
    .align 16
    .globl x86_64_syscall_entry
x86_64_syscall_entry:
    cli
    swapgs
    lfence
    /* Park the two registers that the stack switch itself would lose.  The
     * per-CPU GS area (offset 0 = task, 8 = kernel stack top) needs no
     * register for its own addressing. */
    movq  %rsp, %gs:16          /* user rsp */
    movq  %r11, %gs:24          /* user rflags */
    movq  %gs:8, %rsp           /* kernel stack top (published by __switch) */
    subq  $240, %rsp
    /* Build trap_context_t in place.  Offsets are the struct ABI shared with
     * isr_common and __return_to_user. */
    movq  %rax, 0(%rsp)         /* syscall number */
    movq  %rbx, 8(%rsp)
    movq  %rcx, 16(%rsp)        /* user RIP */
    movq  %rdx, 24(%rsp)        /* arg2 */
    movq  %rsi, 32(%rsp)        /* arg1 */
    movq  %rdi, 40(%rsp)        /* arg0 */
    movq  %rbp, 48(%rsp)
    movq  %gs:16, %rax
    movq  %rax, 56(%rsp)        /* user RSP */
    movq  %r8, 64(%rsp)         /* arg4 */
    movq  %r9, 72(%rsp)         /* arg6 */
    movq  %r10, 80(%rsp)        /* arg3 */
    movq  %r11, 88(%rsp)        /* user RFLAGS */
    movq  %r12, 96(%rsp)
    movq  %r13, 104(%rsp)
    movq  %r14, 112(%rsp)
    movq  %r15, 120(%rsp)
    movq  %rcx, 128(%rsp)       /* return RIP */
    movq  %r11, 136(%rsp)       /* return RFLAGS */
    movq  $0x33, 144(%rsp)      /* user CS64 (__USER_CS) */
    movq  $0x2B, 152(%rsp)      /* user DS/SS (__USER_DS) */
    movq  %gs:0, %r9            /* task pointer */
    movq  %r9, 160(%rsp)        /* kernel_tp */
    movq  0(%r9), %r14          /* saved task_context_t (task->kstack);
                                 * user r14 was already saved at 112 above */
    movq  $0, 168(%rsp)         /* kscratch0 */
    leaq  240(%rsp), %rax
    movq  %rax, 176(%rsp)       /* kernel stack top */
    movq  $0, 184(%rsp)         /* user_fs_base: kernel never read it */
    movq  %r14, 192(%rsp)       /* original task->kstack */
    movq  $0, 200(%rsp)         /* user_gs_base: published via SWAPGS */
    movq  $0, 208(%rsp)         /* trapno */
    movq  $0, 216(%rsp)         /* error_code */
    movq  $0, 224(%rsp)         /* cr2 */
    movq  $0, 232(%rsp)         /* _pad_trap */
    /* Publish the syscall trap state inline: the C trap machinery reads it
     * back through the same per-CPU fields. */
    movq  $0x80, %gs:32         /* cause */
    movq  %rcx, %gs:40          /* epc = user RIP */
    movq  $0, %gs:48            /* tval */

    /* Keep IRQs masked until the common handler snapshots the CPU-local
     * cause.  It enables preemption at arch_syscall_dispatch_enter().  An
     * earlier STI permits migration between CPU-id lookup and cause load,
     * making an ordinary syscall appear to be another CPU's page fault. */
    movq  %rsp, %rdi
    call  trap_handler
    jmp   __return_to_user

    .globl __return_to_user
__return_to_user:
    /* Do not accept a maskable IRQ while publishing user state below.  Most
     * syscall exits arrive here with IF already clear, but a fresh task first
     * enters through proc_task_first_entry with IF restored from its initial
     * task_context_t, and that context has IF set.  In particular, an IRQ
     * after writing the user's FS base would otherwise switch FS back to the
     * kernel canary stub and return past the write.  iretq restores the
     * user's saved IF from ctx->rflags. */
    cli

    /*
     * task->kstack is maintained by __switch and syscall_entry, so we do not
     * need to read or write %gs:0 here.  Avoiding %gs: prevents faults when
     * the GS segment selector is not usable.
     */

    /* Keep TSS.rsp0 pointed at this task's kernel stack top. */
    movq  176(%rsp), %rdi       /* ctx->kernel_stack_top */
    testq %rdi, %rdi
    jz    1f
    call  x86_64_set_tss_rsp0
1:

    /* No GS-base writes here: MSR_GS_BASE has held the per-CPU area since
     * kernel entry, and the final SWAPGS below publishes the user GS base
     * that MSR_KERNEL_GS_BASE has parked since entry (arch_prctl and the
     * switch-in restore keep it current).  MSR_FS_BASE still holds the
     * user's TLS because kernel code never rewrote it. */

    /* Restore general-purpose registers except rax/r11. */
    movq  8(%rsp), %rbx
    movq  16(%rsp), %rcx
    movq  24(%rsp), %rdx
    movq  32(%rsp), %rsi
    movq  40(%rsp), %rdi
    movq  48(%rsp), %rbp
    movq  64(%rsp), %r8
    movq  72(%rsp), %r9
    movq  80(%rsp), %r10
    movq  96(%rsp), %r12
    movq  104(%rsp), %r13
    movq  112(%rsp), %r14
    movq  120(%rsp), %r15

    /*
     * Build the iret frame in-place at the bottom of trap_context_t.
     * This avoids writing below the trap frame and clobbering the
     * saved task_context_t that lives just underneath it.
     */
    movq  0(%rsp), %rax          /* original rax */
    movq  %rax, 0(%rsp)
    movq  88(%rsp), %rax         /* original r11 */
    movq  %rax, 8(%rsp)
    movq  128(%rsp), %rax
    movq  %rax, 16(%rsp)         /* RIP */
    movq  144(%rsp), %rax
    movq  %rax, 24(%rsp)         /* CS */
    movq  136(%rsp), %rax
    movq  %rax, 32(%rsp)         /* RFLAGS */
    movq  56(%rsp), %rax
    movq  %rax, 40(%rsp)         /* user RSP */
    movq  152(%rsp), %rax
    movq  %rax, 48(%rsp)         /* SS */

    /* Restore rax/r11, point the stack at the iret frame, and return. */
    movq  0(%rsp), %rax
    movq  8(%rsp), %r11
    leaq  16(%rsp), %rsp
    swapgs
    iretq

    .globl user_trap_return
user_trap_return:
    jmp   __return_to_user

    .globl arch_return_to_user
arch_return_to_user:
    movq  %rdi, %rsp
    jmp   __return_to_user

    .globl __trap_from_user
__trap_from_user:
    jmp   isr_common

    .globl __trap_from_kernel
__trap_from_kernel:
    jmp   isr_common

    .align 16
    isr_no_err 0
    isr_no_err 1
    isr_no_err 2
    isr_no_err 3
    isr_no_err 4
    isr_no_err 5
    isr_no_err 6
    isr_no_err 7
    isr_err 8
    isr_no_err 9
    isr_err 10
    isr_err 11
    isr_err 12
    isr_err 13
    isr_err 14
    isr_no_err 15
    isr_no_err 16
    isr_err 17
    isr_no_err 18
    isr_no_err 19
    isr_no_err 20
    isr_no_err 21
    isr_no_err 22
    isr_no_err 23
    isr_no_err 24
    isr_no_err 25
    isr_no_err 26
    isr_no_err 27
    isr_no_err 28
    isr_no_err 29
    isr_no_err 30
    isr_no_err 31

    .set i, 32
    .rept 224
        isr_no_err %i
        .set i, i+1
    .endr

    .section .data
    .align 8
    .globl isr_stub_table
isr_stub_table:
    .macro isr_table_entry vec
        .quad isr_stub_\vec
    .endm
    .set i, 0
    .rept 256
        isr_table_entry %i
        .set i, i+1
    .endr
