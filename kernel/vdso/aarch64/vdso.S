/*
 * A20OS vDSO for aarch64 — user-space clock_gettime/gettimeofday/getcpu.
 *
 * Linked at vaddr 0 with file offsets == virtual offsets so that the raw
 * binary doubles as the in-memory image; musl computes the load bias from
 * PT_LOAD itself.  The absolute vvar address comes from the same shared
 * layout header used by the kernel mapper.
 *
 * Split elapsed cycles into seconds and residual cycles before converting to
 * nanoseconds, with the same rounding as the syscall at any uptime. EL0 reads the
 * virtual counter (cntvct_el0) used by arch_wallclock_ticks() for the anchor.
 */
#include "mm/vdso_layout.h"

    .equ VVAR_SEQ,   0
    .equ VVAR_FREQ, 48
    .equ VVAR_BOOT,  16
    .equ VVAR_RTCYC, 24
    .equ VVAR_RTSEC, 32
    .equ VVAR_RTNS,  40

    .equ __NR_clock_gettime, 113
    .equ __NR_gettimeofday,  169

    .text

/* x11 = frequency, x12:x13 = base time, x14 = base cycles.
 * Return seconds in x2 and nanoseconds in x3. CNTFRQ_EL0 is 32-bit. */
    .macro sample_time
    isb
    mrs     x15, cntvct_el0
    sub     x15, x15, x14
    udiv    x2, x15, x11
    msub    x16, x2, x11, x15
    movz    x17, #0xca00
    movk    x17, #0x3b9a, lsl #16
    mul     x16, x16, x17
    udiv    x3, x16, x11
    add     x3, x3, x13
    add     x2, x2, x12
    subs    x16, x3, x17
    csel    x3, x16, x3, hs
    cinc    x2, x2, hs
    .endm

/* int __vdso_clock_gettime(clockid_t w0, struct timespec *x1) */
    .globl __vdso_clock_gettime
    .type  __vdso_clock_gettime,%function
    .globl __kernel_clock_gettime
    .type  __kernel_clock_gettime,%function
__kernel_clock_gettime:
__vdso_clock_gettime:
    cmp     w0, #1
    b.hi    .Lcg_syscall
    movz    x9, #((A20_VVAR_VA >> 0) & 0xffff)
    movk    x9, #((A20_VVAR_VA >> 16) & 0xffff), lsl #16
    movk    x9, #((A20_VVAR_VA >> 32) & 0xffff), lsl #32
    movk    x9, #((A20_VVAR_VA >> 48) & 0xffff), lsl #48
.Lcg_retry:
    ldr     w10, [x9, #VVAR_SEQ]
    tbnz    w10, #0, .Lcg_retry
    dmb     ishld
    ldr     x11, [x9, #VVAR_FREQ]
    cbz     w0, .Lcg_real
    mov     x12, #0
    mov     x13, #0
    ldr     x14, [x9, #VVAR_BOOT]
    b       .Lcg_calc
.Lcg_real:
    ldr     x14, [x9, #VVAR_RTCYC]
    ldr     x12, [x9, #VVAR_RTSEC]
    ldr     x13, [x9, #VVAR_RTNS]
.Lcg_calc:
    sample_time
    dmb     ishld
    ldr     w4, [x9, #VVAR_SEQ]
    cmp     w4, w10
    b.ne    .Lcg_retry
    str     x2, [x1, #0]
    str     x3, [x1, #8]
    mov     w0, #0
    ret
.Lcg_syscall:
    mov     x8, #__NR_clock_gettime
    svc     #0
    ret

/* int __vdso_gettimeofday(struct timeval *x0, struct timezone *x1) */
    .globl __vdso_gettimeofday
    .type  __vdso_gettimeofday,%function
    .globl __kernel_gettimeofday
    .type  __kernel_gettimeofday,%function
__kernel_gettimeofday:
__vdso_gettimeofday:
    cbz     x0, .Lgt_tz
    movz    x9, #((A20_VVAR_VA >> 0) & 0xffff)
    movk    x9, #((A20_VVAR_VA >> 16) & 0xffff), lsl #16
    movk    x9, #((A20_VVAR_VA >> 32) & 0xffff), lsl #32
    movk    x9, #((A20_VVAR_VA >> 48) & 0xffff), lsl #48
.Lgt_retry:
    ldr     w10, [x9, #VVAR_SEQ]
    tbnz    w10, #0, .Lgt_retry
    dmb     ishld
    ldr     x11, [x9, #VVAR_FREQ]
    ldr     x14, [x9, #VVAR_RTCYC]
    ldr     x12, [x9, #VVAR_RTSEC]
    ldr     x13, [x9, #VVAR_RTNS]
    sample_time
    mov     x4, #1000
    udiv    x3, x3, x4
    dmb     ishld
    ldr     w5, [x9, #VVAR_SEQ]
    cmp     w5, w10
    b.ne    .Lgt_retry
    str     x2, [x0, #0]
    str     x3, [x0, #8]
.Lgt_tz:
    cbz     x1, .Lgt_done
    str     wzr, [x1, #0]
    str     wzr, [x1, #4]
.Lgt_done:
    mov     w0, #0
    ret

/* int __vdso_getcpu(unsigned *x0, unsigned *x1, void *x2)
 *
 * Refuses with -ENOSYS rather than reporting a CPU.  -ENOSYS is the one
 * value musl's wrapper understands as "not available": src/sched/
 * sched_getcpu.c turns any other non-zero result into a hard error, but
 * falls through to the getcpu syscall on -ENOSYS, and that syscall returns
 * the true cpu_current_id() (kernel/abi/linux/sys_sched.c).  So the caller
 * gets the truth, and the fast path costs one wasted trap instead of a lie.
 *
 * Nothing readable from EL0 holds the id.  The kernel takes it from
 * MPIDR_EL1[7:0] (kernel/arch/aarch64/include/cpu.h) and MPIDR_EL1 is not
 * accessible at EL0; the register this vDSO *can* read, TPIDR_EL0, is the
 * user TLS pointer, not a per-CPU base.  A20OS keeps no per-CPU area
 * pointer for it to index either — per-CPU state is a plain array indexed by
 * the id — and the vvar page the vDSO may read is one global page shared by
 * every CPU (kernel/mm/vdso.c), which cannot hold a per-CPU value.  *x0 and
 * *x1 are therefore left untouched: a plausible wrong CPU 0 is worse than no
 * answer at all (docs/zh/security/hardening.md).
 * See kernel/include/mm/vdso.h. */
    .globl __vdso_getcpu
    .type  __vdso_getcpu,%function
__vdso_getcpu:
    mov     w0, #-38
    ret
