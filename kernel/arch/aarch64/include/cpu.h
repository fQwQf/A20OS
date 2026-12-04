#ifndef _ARCH_AARCH64_CPU_H
#define _ARCH_AARCH64_CPU_H

#include "core/types.h"
#include "platform.h"

#define AARCH64_TRAP_FLAG_IRQ (1UL << 0)

extern volatile uint64_t aarch64_trap_flags[CONFIG_NR_CPUS];

uint64_t aarch64_gic_ack(void);
uint64_t aarch64_decode_sync_cause(uint64_t esr);

static inline uint64_t arch_read_esr(void) {
    uint64_t v;
    __asm__ __volatile__("mrs %0, esr_el1" : "=r"(v));
    return v;
}

static inline void arch_mb(void) {
    __asm__ __volatile__("dmb ish" ::: "memory");
}
static inline void arch_rmb(void) {
    __asm__ __volatile__("dmb ishld" ::: "memory");
}
static inline void arch_wmb(void) {
    __asm__ __volatile__("dmb ishst" ::: "memory");
}
static inline void arch_wfi(void) {
    __asm__ __volatile__("wfi");
}
static inline void arch_cpu_relax(void) {
    __asm__ __volatile__("yield");
}

static inline uint64_t arch_read_ctr(void) {
    uint64_t ctr;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    return ctr;
}

static inline size_t arch_dcache_line_size(void) {
    return (size_t)4U << ((arch_read_ctr() >> 16) & 0xfU);
}

static inline size_t arch_icache_line_size(void) {
    return (size_t)4U << (arch_read_ctr() & 0xfU);
}

static inline void arch_fence_i(void) {
    __asm__ __volatile__("dsb ish\n\t"
#if CONFIG_NR_CPUS > 1
                         "ic ialluis\n\t"
#else
                         "ic iallu\n\t"
#endif
                         "dsb ish\n\t"
                         "isb" ::
                             : "memory");
}

static inline void arch_flush_icache_range(const void *addr, size_t size) {
    size_t dline = arch_dcache_line_size();
    size_t iline = arch_icache_line_size();
    uintptr_t start = (uintptr_t)addr & ~((uintptr_t)dline - 1);
    uintptr_t end =
        ((uintptr_t)addr + size + dline - 1) & ~((uintptr_t)dline - 1);
    for (uintptr_t p = start; p < end; p += dline)
        __asm__ __volatile__("dc civac, %0" ::"r"(p) : "memory");
    __asm__ __volatile__("dsb sy" ::: "memory");

    /*
     * The loader writes through PAGE_OFFSET but EL0 executes through a
     * different virtual alias.  Invalidating by the writer VA alone is not
     * sufficient on all VIPT implementations (including VirtualBox ARM
     * hosts), so discard the complete I-cache after the data has reached
     * PoC. On SMP the maintenance must also reach a CPU running the alias.
     */
    (void)iline;
    arch_fence_i();
}

static inline unsigned arch_current_cpu_id(void) {
    uint64_t logical;
    /* CPU-local and intentionally absent from task_context_t: a migrated
     * thread must observe the destination CPU, independent of DT ordering. */
    __asm__ __volatile__("mrs %0, tpidrro_el0" : "=r"(logical));
    return (unsigned)logical;
}

static inline void arch_local_irq_disable(void) {
    __asm__ __volatile__("msr daifset, #2" ::: "memory");
}
static inline void arch_local_irq_enable(void) {
    __asm__ __volatile__("msr daifclr, #2" ::: "memory");
}
static inline int arch_irqs_enabled(void) {
    uint64_t daif;
    __asm__ __volatile__("mrs %0, daif" : "=r"(daif));
    return (daif & (1UL << 7)) == 0;
}

/* Enable SCTLR_EL1.PAN (privileged access never) when the CPU implements
 * ARMv8.1 PAN (ID_AA64MMFR1_EL1.PAN, bits [23:20], nonzero).  All kernel
 * access to user memory goes through the direct map after explicit PTE
 * permission checks (kernel/mm/mm.c), so no PAN-toggle windows are needed:
 * a stray EL1 access to a user page indicates a bug and must fault loudly.
 * QEMU's cortex-a57 (v8.0) reports PAN=0 and this is a no-op there. */
static inline void aarch64_enable_pan(void) {
    uint64_t mmfr1;
    __asm__ __volatile__("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    if (((mmfr1 >> 20) & 0xf) == 0)
        return;
    uint64_t sctlr;
    __asm__ __volatile__("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= 1UL << 22; /* PAN */
    __asm__ __volatile__("msr sctlr_el1, %0" ::"r"(sctlr) : "memory");
    __asm__ __volatile__("isb" ::: "memory");
}

#define ARCH_HAS_LOCAL_TLB_FLUSH 1

static inline void arch_tlb_flush_local(void) {
#ifndef CONFIG_NOMMU
    __asm__ __volatile__("dsb nshst\n\t"
                         "tlbi vmalle1\n\t"
                         "dsb nsh\n\t"
                         "isb" ::
                             : "memory");
#endif
}

static inline void arch_tlb_flush(void) {
#ifndef CONFIG_NOMMU
    __asm__ __volatile__("dsb ishst\n\t"
                         "tlbi vmalle1is\n\t"
                         "dsb ish\n\t"
                         "isb" ::
                             : "memory");
#endif
}

/* VAAE1IS invalidates one EL0/EL1 VA for every ASID and broadcasts the
 * operation across the inner-shareable domain. Its operand stores VA[55:12]
 * in Xt[43:0] (upper operand fields are RES0 here), not the byte VA. Keep
 * accepting byte addresses at this interface and encode the architectural
 * operand here. The 12-bit shift is fixed by the TLBI encoding; with larger
 * granules the address is already aligned so the extra low operand bits are
 * zero. */
static inline void arch_tlb_flush_page_local(uint64_t addr) {
    uint64_t operand;
#ifdef CONFIG_AARCH64_TLBI_DIAG_RAW_OPERAND
    /* Paired diagnostic control only; never enable in a release build. */
    operand = addr;
#else
    operand = (addr >> 12) & 0x00000FFFFFFFFFFFULL;
#endif
    __asm__ __volatile__("dsb ishst\n\t"
                         "tlbi vaae1is, %0\n\t"
                         "dsb ish\n\t"
                         "isb" ::"r"(operand)
                         : "memory");
}
static inline void arch_tlb_flush_page(uint64_t addr) {
    arch_tlb_flush_page_local(addr);
}

static inline void arch_set_task_pointer(void *task) {
    __asm__ __volatile__("msr tpidr_el1, %0" ::"r"(task));
}

static inline void *arch_get_task_pointer(void) {
    void *tp;
    __asm__ __volatile__("mrs %0, tpidr_el1" : "=r"(tp));
    return tp;
}

static inline uint64_t arch_read_ra(void) {
    uint64_t ra;
    __asm__ __volatile__("mov %0, x30" : "=r"(ra));
    return ra;
}

static inline uint64_t arch_read_cause(void) {
    unsigned cpu = arch_current_cpu_id();
    if (cpu >= CONFIG_NR_CPUS)
        cpu = 0;
    if (aarch64_trap_flags[cpu] & AARCH64_TRAP_FLAG_IRQ)
        return CAUSE_INTR_MASK | aarch64_gic_ack();
    return aarch64_decode_sync_cause(arch_read_esr());
}

static inline uint64_t arch_read_epc(void) {
    uint64_t v;
    __asm__ __volatile__("mrs %0, elr_el1" : "=r"(v));
    return v;
}

static inline uint64_t arch_read_tval(void) {
    uint64_t v;
    __asm__ __volatile__("mrs %0, far_el1" : "=r"(v));
    return v;
}

static inline void arch_write_epc(uint64_t v) {
    __asm__ __volatile__("msr elr_el1, %0" ::"r"(v));
}

static inline void arch_write_tvec(uint64_t v) {
    __asm__ __volatile__("msr vbar_el1, %0\n\t"
                         "isb" ::"r"(v)
                         : "memory");
}

static inline uint64_t arch_read_satp(void) {
#ifdef CONFIG_NOMMU
    return 0;
#else
    uint64_t v;
    __asm__ __volatile__("mrs %0, ttbr0_el1" : "=r"(v));
    return v;
#endif
}

static inline void arch_write_satp(uint64_t v) {
#ifdef CONFIG_NOMMU
    (void)v;
#else
    __asm__ __volatile__("msr ttbr0_el1, %0\n\t"
                         "isb" ::"r"(v)
                         : "memory");
#endif
}
static inline uint64_t arch_read_addr_space_token(void) {
    return arch_read_satp();
}
static inline void arch_write_addr_space_token(uint64_t v) {
    arch_write_satp(v);
}

static inline uint64_t arch_read_sstatus(void) {
    uint64_t v;
    __asm__ __volatile__("mrs %0, daif" : "=r"(v));
    return v;
}

static inline void arch_write_sstatus(uint64_t v) {
    __asm__ __volatile__("msr daif, %0" ::"r"(v));
}

static inline uint64_t arch_read_sie(void) {
    return arch_irqs_enabled() ? 1 : 0;
}
static inline void arch_write_sie(uint64_t v) {
    if (v)
        arch_local_irq_enable();
    else
        arch_local_irq_disable();
}
static inline uint64_t arch_read_sip(void) {
    return 0;
}
static inline void arch_write_sip(uint64_t v) {
    (void)v;
}
static inline uint64_t arch_read_sscratch(void) {
    return 0;
}
static inline void arch_write_sscratch(uint64_t v) {
    (void)v;
}

static inline void __attribute__((noreturn)) arch_halt(void) {
    arch_local_irq_disable();
    while (1)
        __asm__ __volatile__("wfi");
}

static inline int arch_is_kernel_address(const void *ptr) {
#ifdef CONFIG_NOMMU
    /* Expressed as an offset from the window base rather than as two
     * comparisons: the RK3328's DRAM starts at physical 0, and
     * `ptr >= PHYS_MEMORY_BASE` is then `ptr >= 0`, which is always true and
     * trips -Werror=type-limits.  Subtracting the base is vacuously fine when
     * the base is 0 and still a correct containment test when it is not. */
    return (uintptr_t)ptr - PHYS_MEMORY_BASE <
           PHYS_MEMORY_END - PHYS_MEMORY_BASE;
#else
    return (uintptr_t)ptr >= PAGE_OFFSET;
#endif
}

static inline void arch_dma_sync_for_device(const void *addr, size_t size) {
    size_t line = arch_dcache_line_size();
    uintptr_t start = (uintptr_t)addr & ~((uintptr_t)line - 1);
    uintptr_t end =
        ((uintptr_t)addr + size + line - 1) & ~((uintptr_t)line - 1);
    for (uintptr_t p = start; p < end; p += line)
        __asm__ __volatile__("dc civac, %0" ::"r"(p) : "memory");
    __asm__ __volatile__("dsb sy" ::: "memory");
}

static inline void arch_dma_sync_for_cpu(const void *addr, size_t size) {
    size_t line = arch_dcache_line_size();
    uintptr_t start = (uintptr_t)addr & ~((uintptr_t)line - 1);
    uintptr_t end =
        ((uintptr_t)addr + size + line - 1) & ~((uintptr_t)line - 1);
    __asm__ __volatile__("dsb sy" ::: "memory");
    for (uintptr_t p = start; p < end; p += line)
        __asm__ __volatile__("dc ivac, %0" ::"r"(p) : "memory");
    __asm__ __volatile__("dsb sy" ::: "memory");
}

struct backtrace_frame {
    uint64_t pc;
};

static inline int arch_unwind_frames(uint64_t fp,
                                     struct backtrace_frame *frames,
                                     int max_frames) {
    int n = 0;
    for (int i = 0; i < max_frames && fp; i++) {
        uint64_t *frame = (uint64_t *)fp;
        if (!arch_is_kernel_address(frame))
            break;
        uint64_t next_fp = frame[0];
        uint64_t lr = frame[1];
        if (!lr)
            break;
        frames[n++].pc = lr;
        if (!next_fp || next_fp <= fp)
            break;
        fp = next_fp;
    }
    return n;
}

#endif
