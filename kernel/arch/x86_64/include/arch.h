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
#define ARCH_TASK_CONTEXT_COPY_USER_FP(ctx) \
    __asm__ __volatile__("fxsave64 (%0)" \
                         : : "r"((ctx)->fpu) : "memory")



/* the debug registers are available and cheap enough to trap on. */
#define ARCH_HW_SINGLE_STEP 1

/* Linux and musl use the packed 12-byte epoll_event wire layout. */
#define ARCH_LINUX_EPOLL_EVENT_PACKED 1

#endif
