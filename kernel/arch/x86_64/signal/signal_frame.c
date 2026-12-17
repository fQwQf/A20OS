#include "proc/signal.h"
#include "proc/proc.h"
#include "core/trap.h"
#include "core/string.h"
#include "core/consts.h"
#include "core/errno.h"
#include "mm/mm.h"
#include "mm/vm.h"
#include "sys/usercopy.h"
#include "page_table.h"
#include "platform.h"

/* Fixed per-process user address for the signal return trampoline page. */
#define X86_64_SIGRET_TRAMP_ADDR  0x700000000000ULL

uint64_t arch_signal_tramp_addr(struct mm_struct *mm, uint64_t stack_tramp_addr)
{
    (void)mm;
    (void)stack_tramp_addr;
    return X86_64_SIGRET_TRAMP_ADDR;
}

void arch_signal_build_mcontext(arch_sigcontext_t *sc,
                                const trap_context_t *ctx)
{
    sc->gregs[0]  = ctx->r8;
    sc->gregs[1]  = ctx->r9;
    sc->gregs[2]  = ctx->r10;
    sc->gregs[3]  = ctx->r11;
    sc->gregs[4]  = ctx->r12;
    sc->gregs[5]  = ctx->r13;
    sc->gregs[6]  = ctx->r14;
    sc->gregs[7]  = ctx->r15;
    sc->gregs[8]  = ctx->rdi;
    sc->gregs[9]  = ctx->rsi;
    sc->gregs[10] = ctx->rbp;
    sc->gregs[11] = ctx->rbx;
    sc->gregs[12] = ctx->rdx;
    sc->gregs[13] = ctx->rax;
    sc->gregs[14] = ctx->rcx;
    sc->gregs[15] = ctx->rsp;
    sc->gregs[16] = ctx->rip;
    sc->gregs[17] = ctx->rflags;

    uint16_t fs_sel = 0, gs_sel = 0;
    __asm__ __volatile__("movw %%fs, %0" : "=r"(fs_sel));
    __asm__ __volatile__("movw %%gs, %0" : "=r"(gs_sel));
    if ((fs_sel & 3U) != 3U)
        fs_sel = 0;
    if ((gs_sel & 3U) != 3U)
        gs_sel = 0;
    sc->gregs[18] = (uint64_t)(ctx->cs & 0xffffU) |
                    ((uint64_t)gs_sel << 16) |
                    ((uint64_t)fs_sel << 32) |
                    ((uint64_t)(ctx->ss & 0xffffU) << 48);

    sc->gregs[19] = ctx->error_code;
    sc->gregs[20] = ctx->trapno;
    sc->gregs[21] = 0; /* Populated in arch_signal_prepare_frame from uc_sigmask. */
    sc->gregs[22] = ctx->cr2;
    sc->fpregs = 0;
}

void arch_signal_restore_mcontext(trap_context_t *ctx,
                                  const arch_sigcontext_t *sc)
{
    ctx->r8  = sc->gregs[0];
    ctx->r9  = sc->gregs[1];
    ctx->r10 = sc->gregs[2];
    ctx->r11 = sc->gregs[3];
    ctx->r12 = sc->gregs[4];
    ctx->r13 = sc->gregs[5];
    ctx->r14 = sc->gregs[6];
    ctx->r15 = sc->gregs[7];
    ctx->rdi = sc->gregs[8];
    ctx->rsi = sc->gregs[9];
    ctx->rbp = sc->gregs[10];
    ctx->rbx = sc->gregs[11];
    ctx->rdx = sc->gregs[12];
    ctx->rax = sc->gregs[13];
    ctx->rcx = sc->gregs[14];
    ctx->rsp = sc->gregs[15];
    ctx->rip = sc->gregs[16];
    ctx->rflags = (sc->gregs[17] & X86_64_RFLAGS_USER_MASK) |
                  X86_64_RFLAGS_FIXED_MASK;

    /* Restore CS and SS from REG_CSGSFS so rt_sigreturn returns to 32-bit
     * compatibility mode (CS=0x23) or 64-bit mode (CS=0x33) as saved in
     * ucontext, while validating CPL3 descriptors to prevent kernel #GP on
     * iretq.  Live %fs/%gs are intentionally left untouched (Wine restores
     * %fs in user mode right before rt_sigreturn). */
    const task_t *t = proc_current();
    uint16_t want_cs = (uint16_t)(sc->gregs[18] & 0xFFFFULL);
    uint16_t want_ss = (uint16_t)((sc->gregs[18] >> 48) & 0xFFFFULL);
    if (x86_64_selector_valid_code(t, want_cs))
        ctx->cs = want_cs;
    else
        ctx->cs = X86_64_USER64_CS_SEL;
    if (x86_64_selector_valid_ss(t, want_ss))
        ctx->ss = want_ss;
    else
        ctx->ss = X86_64_USER_DS_SEL;
}

/*
 * x86_64 uses the normal C calling convention: a signal handler returns with
 * RET, which pops the return address from the top-of-stack word.  We place the
 * address of a dedicated, executable trampoline page there (see the delivery
 * path in signal.c, which puts it 8 bytes below the 64-aligned frame so the
 * handler is entered with rsp ≡ 8 (mod 16) per the SysV ABI).  The handler's
 * RET pops that word, leaving rsp pointing at the frame base, and the
 * trampoline invokes rt_sigreturn.
 */
void arch_signal_prepare_frame(arch_sig_rt_frame_t *frame, uint64_t tramp_addr,
                               trap_context_t *ctx)
{
    frame->flag = X86_64_SIGRET_TRAMP_ADDR;
    frame->uc.uc_mcontext.gregs[21] = frame->uc.uc_sigmask.bits[0];

    /* fpregs must be the *user* address of the dedicated 64B-aligned xstate
     * area placed strictly after musl's 936-byte ucontext_t (at offset 960). */
    uint64_t frame_base = tramp_addr - arch_sigframe_tramp_offset();
    frame->uc.uc_mcontext.fpregs = frame_base + arch_sigframe_xstate_offset();

    uint8_t kbuf[X86_64_SIG_XSTATE_MAX] __attribute__((aligned(64)));
    int xsave_on = __atomic_load_n(&x86_64_xsave_enabled, __ATOMIC_ACQUIRE);
    if (xsave_on && x86_64_xsave_size >= 576U &&
        x86_64_xsave_size + 4U <= sizeof(kbuf)) {
        memset(kbuf, 0, sizeof(kbuf));
        x86_64_xsave_area(kbuf, x86_64_xcr0);

        x86_64_fpx_sw_bytes_t sw;
        memset(&sw, 0, sizeof(sw));
        sw.magic1 = X86_64_FP_XSTATE_MAGIC1;
        sw.extended_size = x86_64_xsave_size + 4U;
        sw.xfeatures = x86_64_xcr0;
        sw.xstate_size = x86_64_xsave_size;
        memcpy(kbuf + 464U, &sw, sizeof(sw));

        uint32_t magic2 = X86_64_FP_XSTATE_MAGIC2;
        memcpy(kbuf + x86_64_xsave_size, &magic2, sizeof(magic2));

        memcpy(frame->xstate, kbuf, (size_t)(x86_64_xsave_size + 4U));
    } else {
        memset(kbuf, 0, 512U);
        __asm__ __volatile__("fxsave64 (%0)" :: "r"(kbuf) : "memory");
        memset(kbuf + 464U, 0, 48U);
        memcpy(frame->xstate, kbuf, 512U);
    }

    /* Signal handlers on x86_64 always enter in 64-bit long mode even if the
     * faulting instruction ran in 32-bit compatibility mode (CS=0x23).  The
     * original CS/SS were already recorded in frame->uc.uc_mcontext.gregs[18]. */
    ctx->cs = X86_64_USER64_CS_SEL;
    ctx->ss = X86_64_USER_DS_SEL;

    /* Enter signal handler with TF, DF, and AC cleared while preserving the
     * faulting RFLAGS in ucontext. */
    ctx->rflags &= ~((1UL << 8) | (1UL << 10) | (1UL << 18));

    /* Reset live x87/SSE/AVX state for clean handler entry so pending
     * unmasked #MF/#XM exceptions do not re-trap inside the handler. */
    if (xsave_on) {
        memset(kbuf, 0, sizeof(kbuf));
        *(uint16_t *)(void *)(kbuf + 0) = 0x037FU;
        *(uint32_t *)(void *)(kbuf + 24) = 0x1F80U;
        x86_64_xrstor_area(kbuf, x86_64_xcr0);
    } else {
        uint32_t clean_mxcsr = 0x1F80U;
        __asm__ __volatile__("fninit; ldmxcsr %0" :: "m"(clean_mxcsr) : "memory");
    }
}

int arch_signal_restore_rt_frame(trap_context_t *ctx,
                                 arch_sig_rt_frame_t *frame)
{
    const arch_sigcontext_t *sc = &frame->uc.uc_mcontext;

    /* Validate canonical user RIP and RSP before mutating task/trap state. */
    if (sc->gregs[16] >= USER_VA_LIMIT || sc->gregs[15] >= USER_VA_LIMIT)
        return -EFAULT;

    uint8_t kbuf[X86_64_SIG_XSTATE_MAX] __attribute__((aligned(64)));
    memset(kbuf, 0, sizeof(kbuf));
    int xsave_on = __atomic_load_n(&x86_64_xsave_enabled, __ATOMIC_ACQUIRE);
    int reset_fpu = 0;
    int use_xsave = 0;

    if (sc->fpregs == 0) {
        reset_fpu = 1;
    } else {
        uint64_t fpregs = sc->fpregs;
        if (fpregs & 15ULL)
            return -EINVAL;
        if (fpregs >= USER_VA_LIMIT || fpregs > USER_VA_LIMIT - 512ULL)
            return -EFAULT;

        if (copy_from_user(kbuf, (const void *)(uintptr_t)fpregs, 512U) < 0)
            return -EFAULT;

        uint32_t mxcsr = 0;
        memcpy(&mxcsr, kbuf + 24, sizeof(mxcsr));
        if ((mxcsr & ~x86_64_mxcsr_mask) != 0)
            return -EINVAL;

        x86_64_fpx_sw_bytes_t sw;
        memcpy(&sw, kbuf + 464U, sizeof(sw));
        if (sw.magic1 == X86_64_FP_XSTATE_MAGIC1) {
            if (!xsave_on)
                return -EINVAL;
            if (fpregs & 63ULL)
                return -EINVAL;
            if (sw.xstate_size < 576U || sw.xstate_size > x86_64_xsave_size)
                return -EINVAL;
            if (sw.extended_size < sw.xstate_size + 4U ||
                sw.extended_size > sizeof(kbuf))
                return -EINVAL;
            if ((sw.xfeatures & ~x86_64_xcr0) != 0)
                return -EINVAL;
            if (fpregs > USER_VA_LIMIT - (uint64_t)sw.extended_size)
                return -EFAULT;

            size_t ext_bytes = (size_t)(sw.xstate_size + 4U - 512U);
            if (copy_from_user(kbuf + 512U,
                               (const void *)(uintptr_t)(fpregs + 512ULL),
                               ext_bytes) < 0)
                return -EFAULT;

            uint32_t magic2 = 0;
            memcpy(&magic2, kbuf + sw.xstate_size, sizeof(magic2));
            if (magic2 != X86_64_FP_XSTATE_MAGIC2)
                return -EFAULT;

            uint64_t xstate_bv = 0;
            uint64_t xcomp_bv = 0;
            memcpy(&xstate_bv, kbuf + 512U, sizeof(xstate_bv));
            memcpy(&xcomp_bv, kbuf + 520U, sizeof(xcomp_bv));
            if ((xstate_bv & ~x86_64_xcr0) != 0 || xcomp_bv != 0)
                return -EINVAL;
            if ((xstate_bv & 0x4ULL) != 0 &&
                (sw.xstate_size < x86_64_xsave_size || sw.xstate_size < 832U))
                return -EINVAL;
            for (size_t i = 528U; i < 576U; i++) {
                if (kbuf[i] != 0)
                    return -EINVAL;
            }
            memset(kbuf + sw.xstate_size, 0, sizeof(magic2));
            use_xsave = 1;
        } else if (xsave_on) {
            /* Legacy 512B FXSAVE frame on an XSAVE CPU: kbuf[512..] is already
             * zeroed, so xstate_bv = x87|SSE cleanly clears YMM_H. */
            uint64_t legacy_bv = 0x3ULL;
            memcpy(kbuf + 512U, &legacy_bv, sizeof(legacy_bv));
            use_xsave = 1;
        }
    }

    arch_signal_restore_mcontext(ctx, sc);
    arch_signal_restore_frame_extra(ctx, &frame->arch_extra);

    if (reset_fpu) {
        memset(kbuf, 0, sizeof(kbuf));
        *(uint16_t *)(void *)(kbuf + 0) = 0x037FU;
        *(uint32_t *)(void *)(kbuf + 24) = 0x1F80U;
        if (xsave_on)
            x86_64_xrstor_area(kbuf, x86_64_xcr0);
        else
            __asm__ __volatile__("fxrstor64 (%0)" :: "r"(kbuf) : "memory");
    } else if (use_xsave) {
        x86_64_xrstor_area(kbuf, x86_64_xcr0);
    } else {
        __asm__ __volatile__("fxrstor64 (%0)" :: "r"(kbuf) : "memory");
    }
    return 0;
}

/*
 * The SysV ABI requires a function -- and a signal handler -- to be entered
 * with rsp ≡ 8 (mod 16), as if reached through a call that pushed an 8-byte
 * return address onto a 16-aligned stack.  The signal frame base is kept
 * 16-aligned so the embedded fxsave64 area stays aligned, so the handler is
 * entered 8 bytes below it.  Without this, SSE-using handlers (musl/HotSpot
 * prologues doing `movaps [rsp+X], xmmN`) take a #GP on a misaligned stack.
 */
uint64_t arch_signal_handler_sp(uint64_t frame_sp)
{
    return frame_sp - 8;
}

/* SysV AMD64 reserves the 128 bytes below RSP for interrupted leaf
 * functions.  A signal frame must leave those bytes untouched.  When the
 * generic delivery path switches to a fresh altstack it uses that stack's
 * top instead, so no red zone is subtracted there. */
uint64_t arch_signal_stack_top(uint64_t sp)
{
    return sp >= 128 ? sp - 128 : 0;
}

/*
 * Map a dedicated RX page for the signal return trampoline into the new
 * process address space.  It is freed automatically with the mm because we
 * expose it as a normal anonymous executable VMA.
 */
void arch_setup_signal_trampoline(struct mm_struct *mm)
{
    mm_struct_t *m = (mm_struct_t *)mm;
    if (!m || !m->pgdir)
        return;

    uint64_t addr = X86_64_SIGRET_TRAMP_ADDR;
    uint64_t r = mm_mmap(m, addr, PAGE_SIZE,
                         PROT_READ | PROT_EXEC,
                         MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS);
    if (mm_addr_is_error((vaddr_t)r))
        return;

    void *page = frame_alloc();
    if (!page)
        return;
    memset(page, 0, PAGE_SIZE);

    /* The handler's RET already leaves rsp pointing at the signal frame base,
     * so the trampoline only needs to invoke rt_sigreturn. */
    uint8_t *p = (uint8_t *)page;
    p[0] = 0xB8;         /* mov imm32,%eax */
    p[1] = 15;           /* rt_sigreturn */
    p[2] = 0;
    p[3] = 0;
    p[4] = 0;
    p[5] = 0x0F;         /* syscall */
    p[6] = 0x05;

#ifdef CONFIG_NOMMU
    /*
     * With page tables the code sits in its own frame, published at addr by
     * pt_map().  Under NOMMU pt_map() is a no-op and mm_mmap() returns
     * freshly allocated memory, so that frame is an address nothing ever
     * reaches -- while the RET pops addr, per arch_signal_prepare_frame()
     * above, which hardcodes X86_64_SIGRET_TRAMP_ADDR.  The first signal a
     * process takes would therefore execute whatever happens to sit at addr.
     * Copy the trampoline there instead: under NOMMU the mapping IS the
     * destination.  This also drops a leaked buddy page per process.
     */
    memcpy((void *)(uintptr_t)addr, page, 16);
#else
    paddr_t pa = va_to_pa(page);
    pt_map(m->pgdir, addr, pa,
           PTE_V | PTE_R | PTE_X | PTE_U | PTE_A | PTE_D);
#endif
}
