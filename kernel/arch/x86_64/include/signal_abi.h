#ifndef _ARCH_X86_64_SIGNAL_ABI_H
#define _ARCH_X86_64_SIGNAL_ABI_H

#include "core/types.h"
#include "trap_frame.h"

#define ARCH_SIGSET_SIZE sizeof(arch_sigset_t)

typedef struct {
    int si_signo;
    int si_errno;
    int si_code;
    int _pad; /* Linux aligns the payload union to a machine word. */
    int _sifields[28];
} __attribute__((aligned(16))) arch_siginfo_t;

_Static_assert(sizeof(arch_siginfo_t) == 128, "Linux siginfo size");
_Static_assert(__builtin_offsetof(arch_siginfo_t, _sifields) == 16,
               "Linux siginfo payload alignment");

typedef struct arch_sigaltstack {
    void   *ss_sp;
    int     ss_flags;
    size_t  ss_size;
} arch_sigaltstack_t;

typedef arch_sigaltstack_t arch_stack_t;

typedef struct {
    uint64_t bits[1];
} arch_sigset_t;

typedef struct {
    uintptr_t handler;
    uint64_t  flags;
    /* musl's struct k_sigaction carries sa_restorer between the flags and the
     * mask on every architecture whose signal.h defines SA_RESTORER, which
     * this one does.  Delivery always returns through the in-frame trampoline
     * arch_signal_prepare_trampoline() builds, so the user's restorer is never
     * invoked -- but the slot still has to be reserved, or sa_mask is read out
     * of it. */
    uintptr_t restorer;
    uint64_t  mask;
} arch_user_sigaction_t;

typedef struct arch_ucontext {
    uint64_t          uc_flags;
    uintptr_t         uc_link;
    arch_stack_t      uc_stack;
    arch_sigcontext_t uc_mcontext;
    arch_sigset_t     uc_sigmask;
    uint64_t          __fpregs_mem[64];
} __attribute__((aligned(16))) arch_ucontext_t;

_Static_assert(__builtin_offsetof(arch_ucontext_t, uc_mcontext) == 40,
               "uc_mcontext must sit at the Linux offset (musl ucontext_t)");
_Static_assert(sizeof(arch_ucontext_t) == 816,
               "ucontext must match the Linux/musl ucontext_t size");

#define ARCH_SIGFRAME_ALIGN      64ULL
#define X86_64_FP_XSTATE_MAGIC1  0x46505853U
#define X86_64_FP_XSTATE_MAGIC2  0x46505845U

typedef struct {
    uint32_t magic1;
    uint32_t extended_size;
    uint64_t xfeatures;
    uint32_t xstate_size;
    uint32_t padding[7];
} x86_64_fpx_sw_bytes_t;

_Static_assert(sizeof(x86_64_fpx_sw_bytes_t) == 48,
               "FXSAVE sw_bytes must be 48 bytes");

typedef struct {
    uint64_t        flag;
    uint64_t        _pad0;          /* places uc at +16 */
    arch_ucontext_t uc;             /* +16..+832; musl ucontext_t spans +16..+952 */
    uint8_t         _musl_uc_pad[128]; /* +832..+960: clearance for 128B uc_sigmask & 936B ucontext_t */
    uint8_t         xstate[X86_64_SIG_XSTATE_MAX]; /* +960..+1824 (960 = 15 * 64) */
    arch_siginfo_t  info;
    uint64_t        arch_extra;
    uint32_t        tramp[2];
} __attribute__((aligned(16))) arch_sig_rt_frame_t;

_Static_assert(__builtin_offsetof(arch_sig_rt_frame_t, xstate) >=
               __builtin_offsetof(arch_sig_rt_frame_t, uc) + 936U,
               "xstate must not overlap musl ucontext_t");
_Static_assert((__builtin_offsetof(arch_sig_rt_frame_t, xstate) & 63U) == 0,
               "xstate must be 64-byte aligned");
_Static_assert(sizeof(arch_sig_rt_frame_t) <= 2000U,
               "sigframe must fit in MINSIGSTKSZ with 64B alignment");
_Static_assert(X86_64_SIG_XSTATE_MAX >= 836U,
               "xstate buffer must hold AVX XSAVE + MAGIC2");

static inline size_t arch_sigframe_flag_offset(void) { return __builtin_offsetof(arch_sig_rt_frame_t, flag); }
static inline size_t arch_sigframe_uc_offset(void) { return __builtin_offsetof(arch_sig_rt_frame_t, uc); }
static inline size_t arch_sigframe_info_offset(void) { return __builtin_offsetof(arch_sig_rt_frame_t, info); }
static inline size_t arch_sigframe_tramp_offset(void) { return __builtin_offsetof(arch_sig_rt_frame_t, tramp); }
static inline size_t arch_sigframe_xstate_offset(void) { return __builtin_offsetof(arch_sig_rt_frame_t, xstate); }
static inline size_t arch_sigframe_fpstate_offset(void) { return arch_sigframe_xstate_offset(); }
static inline uint64_t arch_sigframe_flag_get(const arch_sig_rt_frame_t *frame) { return frame->flag; }
static inline void arch_sigframe_flag_set(arch_sig_rt_frame_t *frame, uint64_t val) { frame->flag = val; }
static inline size_t arch_sigframe_size(void) { return sizeof(arch_sig_rt_frame_t); }
static inline arch_sigset_t *arch_ucontext_sigmask_ptr(arch_ucontext_t *uc) { return &uc->uc_sigmask; }
static inline const arch_sigset_t *arch_ucontext_sigmask_const_ptr(const arch_ucontext_t *uc) { return &uc->uc_sigmask; }
static inline void arch_ucontext_sigmask_set(arch_ucontext_t *uc, uint64_t mask) { uc->uc_sigmask.bits[0] = mask >> 1; }
static inline void arch_sigaction_set_handler(arch_user_sigaction_t *act, uintptr_t handler) { act->handler = handler; }
static inline void arch_sigaction_set_flags(arch_user_sigaction_t *act, uint64_t flags) { act->flags = flags; }
static inline void arch_sigaction_set_mask(arch_user_sigaction_t *act, uint64_t mask) { act->mask = mask >> 1; }
static inline uintptr_t arch_sigaction_get_handler(const arch_user_sigaction_t *act) { return act->handler; }
static inline uint64_t arch_sigaction_get_flags(const arch_user_sigaction_t *act) { return act->flags; }
static inline uint64_t arch_sigaction_get_mask(const arch_user_sigaction_t *act) { return act->mask << 1; }
static inline arch_sigset_t arch_user_sigset_from_kernel(uint64_t mask) { arch_sigset_t set = { .bits = { mask >> 1 } }; return set; }
static inline uint64_t arch_user_sigset_to_kernel(const arch_sigset_t *mask) { return mask->bits[0] << 1; }
static inline arch_siginfo_t *arch_sigframe_info_ptr(arch_sig_rt_frame_t *frame) { return &frame->info; }
static inline arch_ucontext_t *arch_sigframe_ucontext_ptr(arch_sig_rt_frame_t *frame) { return &frame->uc; }
static inline uint32_t *arch_sigframe_tramp_ptr(arch_sig_rt_frame_t *frame) { return frame->tramp; }
static inline uint64_t *arch_sigframe_extra_ptr(arch_sig_rt_frame_t *frame) { return &frame->arch_extra; }

#endif /* _ARCH_X86_64_SIGNAL_ABI_H */
