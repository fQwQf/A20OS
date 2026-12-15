    .section .text
    .globl __switch
    .align 16

__switch:
    /*
     * %rdi = pointer to next task's saved task_context_t.
     *
     * On x86_64 the task_context_t lives at the bottom of the kernel stack.
     * Save the current task's context there instead of using the current RSP,
     * because the area just below the current RSP may be too close to (or
     * overlap with) the trap_context_t at the top of the kernel stack.
     */

    /* Read current task pointer from the per-CPU area (offset 0 = task). */
    movq  %gs:0, %r9

    /* r10 = base of current task's kernel stack (= task_context_t location). */
    movq  8(%r9), %r10          /* task->kstack_base */

    /*
     * Save the return address that was pushed by the call to __switch.
     * We will jump to it directly, so the saved RSP must be the value after
     * a normal ret (i.e. with the return address popped).
     */
    movq  0(%rsp), %rax
    movq  %rax, 0(%r10)         /* ra */

    leaq  8(%rsp), %rax
    movq  %rax, 64(%r10)        /* rsp after returning from __switch */

    /* Save callee-saved registers. */
    movq  %r9, 8(%r10)          /* tp */
    movq  %rbx, 16(%r10)
    movq  %rbp, 24(%r10)
    movq  %r12, 32(%r10)
    movq  %r13, 40(%r10)
    movq  %r14, 48(%r10)
    movq  %r15, 56(%r10)

    /* Save rflags */
    pushfq
    popq  %rax
    movq  %rax, 72(%r10)

    /* Save cr3 */
    movq  %cr3, %rax
    movq  %rax, 80(%r10)

    /* Save kernel stack top for syscall_entry. */
    movq  %r10, %rax
    addq  $0x10000, %rax
    movq  %rax, 88(%r10)

    /* Update current task->kstack to point to the saved context at the bottom. */
    movq  %r10, 0(%r9)

    /* Preserve the outgoing task's FPU/SSE/AVX state (64B-aligned inside
     * task_context_t.fpu_storage starting at offset 128). */
    leaq  191(%r10), %r9
    andq  $-64, %r9
    movabs $x86_64_xsave_enabled, %rax
    cmpb  $0, (%rax)
    je    10f
    movabs $x86_64_xcr0, %rdx
    movl  (%rdx), %eax
    movl  4(%rdx), %edx
    xsave64 (%r9)
    jmp   11f
10:
    fxsave64 (%r9)
11:

    /* Restore next task's context. */
    movq  0(%rdi), %r11         /* ra */
    movq  8(%rdi), %rcx         /* tp */
    movq  16(%rdi), %rbx
    movq  24(%rdi), %rbp
    movq  32(%rdi), %r12
    movq  40(%rdi), %r13
    movq  48(%rdi), %r14
    movq  56(%rdi), %r15
    movq  64(%rdi), %r8         /* rsp */
    movq  72(%rdi), %r10        /* rflags */
    movq  80(%rdi), %rsi        /* cr3 */

    /* Load the incoming task's FPU/SSE/AVX state while %rdi is still the
     * context pointer. */
    leaq  191(%rdi), %r9
    andq  $-64, %r9
    movabs $x86_64_xsave_enabled, %rax
    cmpb  $0, (%rax)
    je    12f
    movabs $x86_64_xcr0, %rdx
    movl  (%rdx), %eax
    movl  4(%rdx), %edx
    xrstor64 (%r9)
    jmp   13f
12:
    fxrstor64 (%r9)
13:

    /* Publish the incoming task pointer and kernel stack top through the
     * per-CPU area.  Kernel GS base stays on the area for the whole kernel
     * residency; these stores replace the former WRMSR.  syscall_entry reads
     * the stack top directly from here, so the entry needs no task-pointer
     * chase before the stack switch.  arch_switch_tls_restore() (the C code
     * right after this returns) puts the incoming task's user FS/GS bases
     * back. */
    leaq  0x10000(%rdi), %rax
    movq  %rax, %gs:8           /* area.kstack_top = incoming stack top */
    movq  %rcx, %gs:0           /* area.task = incoming task */

    /* Check if cr3 changed; suppress TLB flush when switching into a tagged
     * user PCID with hardware PCID enabled. */
    movq  %cr3, %r9
    btrq  $63, %r9
    cmpq  %r9, %rsi
    je    1f
    movabs $x86_64_pcid_enabled, %rax
    cmpb  $0, (%rax)
    je    2f
    testq $0xfff, %rsi
    jz    2f
    btsq  $63, %rsi             /* CR3_NOFLUSH */
2:
    movq  %rsi, %cr3
1:

    /* Switch to next task's stack */
    movq  %r8, %rsp

    /* Restore rflags only after the incoming stack is active. */
    pushq %r10
    popfq

    /* Jump to next task's return address */
    jmp   *%r11
