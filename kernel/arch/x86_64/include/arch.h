#ifndef _ARCH_X86_64_H
#define _ARCH_X86_64_H

#define ARCH_NAME "x86_64"

#define ARCH_FAST_CURRENT 1
#define ARCH_HAS_VDSO 1
/* CET shadow stack (map_shadow_stack(2)).  Architectures without it keep
 * Linux's arch-correct -ENOSYS from the shared syscall body. */
#define ARCH_HAS_SHADOW_STACK 1

#include "platform.h"
#include "console.h"
#include "cpu.h"
#include "page_table.h"
#include "trap_frame.h"
#include "firmware.h"

uint32_t x86_64_pcid_alloc(void);
void x86_64_pcid_release(uint32_t pcid);

#define ARCH_MM_CONTEXT_ALLOC() x86_64_pcid_alloc()
#define ARCH_MM_CONTEXT_RELEASE(asid) x86_64_pcid_release(asid)
#define ARCH_MM_ADDRESS_SPACE_TOKEN(pgdir, asid) \
    arch_make_cr3_pcid((pgdir), (asid))

/* x86_64 does not save user FP state on syscall entry.  Fork must therefore
 * snapshot the live state while still in the syscall before the child is
 * first scheduled; copying the parent's saved task context could be stale. */
static inline void x86_64_copy_user_fp(task_context_t *ctx) {
    uint8_t *dst = x86_64_task_fpu_ptr(ctx);
#if !defined(CONFIG_DRIVER_MODULE)
    if (__atomic_load_n(&x86_64_xsave_enabled, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 64; i < 72; i++)
            ((uint64_t *)(void *)dst)[i] = 0; /* clear XCOMP_BV & reserved header */
        x86_64_xsave_area(dst, x86_64_xcr0);
        return;
    }
#endif
    __asm__ __volatile__("fxsave64 (%0)" :: "r"(dst) : "memory");
}

#define ARCH_TASK_CONTEXT_COPY_USER_FP(ctx) x86_64_copy_user_fp((ctx))



/* the debug registers are available and cheap enough to trap on. */
#define ARCH_HW_SINGLE_STEP 1

/* Linux and musl use the packed 12-byte epoll_event wire layout. */
#define ARCH_LINUX_EPOLL_EVENT_PACKED 1

#define ARCH_HAS_SWITCH_TLS_SAVE 1
void arch_switch_tls_save(void *prev_task);
void arch_fork_sync_tls(void *parent_task);

#endif
