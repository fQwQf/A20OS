#ifdef CONFIG_RISCV64

#include "core/trap.h"
#include "core/cpu.h"
#include "proc/proc.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/irqchip/plic.h"
#include "core/progress.h"

static void plic_init_hart(void) {
    int hart = (int)arch_cpu_hart_id(cpu_current_id());
    /* SENABLE is a per-context array of 32-bit words (offset 0x2080 +
     * hart * 0x100) covering 32 interrupts each, so interrupt N lives in word
     * N/32 at bit N%32.  Indexing it as a single word -- 1U << UART0_IRQ --
     * shifts past the width of the word for any interrupt number above 31,
     * which is undefined behaviour in C and here it silently enabled nothing.
     * Every in-tree board got away with it because the only source any of them
     * wired to this hart was UART0_IRQ 10; the SophGo boards route UART0 at
     * IRQ 44, where the old expression is a shift count of 44 on a 32-bit
     * type.  Wipe the block, then set exactly the console's bit: every other
     * bit must stay 0, because a 1 would enable whatever other source the
     * board happens to wire to this context. */
    volatile uint32_t *senable = (volatile uint32_t *)PLIC_SENABLE(hart);
    for (unsigned i = 0; i < PLIC_ENABLE_WORDS; i++)
        senable[i] = 0;
    senable[UART0_IRQ / 32] = (1U << (UART0_IRQ % 32));
    /* Priority threshold before the gateway above, so the two never disagree
     * about a source in the window between the stores. */
    /* SPRIORITY is the per-context preemption threshold: a pending source is
     * delivered when its global priority is >= this value.  Zero is the most
     * permissive threshold there is -- it admits every source that has a
     * priority at all -- and it still does not deliver a source whose
     * PLIC_PRIORITY is 0, because a zero priority is defined to mean "never
     * deliver" regardless of the threshold. */
    *(volatile uint32_t *)PLIC_SPRIORITY(hart) = 0;
}

static uint32_t arch_plic_claim(void) {
    int hart = (int)arch_cpu_hart_id(cpu_current_id());
    /* Reading the claim register is what picks the highest-priority pending
     * source for this context and simultaneously moves it to the in-service
     * state, so the ID returned here is the one the PLIC will not hand out
     * again until it is completed.  A read of 0 means "nothing pending": ID 0 is
     * reserved, can never be claimed, and must not be dispatched. */
    return *(volatile uint32_t *)PLIC_SCLAIM(hart);
}

static void arch_plic_complete(uint32_t irq) {
    int hart = (int)arch_cpu_hart_id(cpu_current_id());
    /* The same register completes a claim: writing the ID back takes the source
     * out of the in-service state, which is the only thing that lets the PLIC
     * raise this context again for that source.  A forgotten completion is not a
     * lost interrupt but a permanently stuck one, so it is issued even when
     * irq is 0 -- writing 0 is a no-op, not an error. */
    *(volatile uint32_t *)PLIC_SCLAIM(hart) = irq;
}

/* Bootarg-driven regression for the kernel trap frame's caller-saved t0 slot.
 * The assembly probe holds a sentinel across a real timer interrupt. */
#if defined(CONFIG_BOOT_SELFTEST) || !defined(A20_KERNEL_BUILD)
volatile unsigned int riscv64_trap_t0_test_active;
volatile unsigned int riscv64_trap_t0_test_seen;
static unsigned int riscv64_trap_t0_test_cpu;
extern uint64_t arch_timer_frequency(void);
extern int riscv64_trap_t0_test_asm(uint64_t timeout_ticks);
#endif

static void handle_timer_irq(int from_user) {
#if defined(CONFIG_BOOT_SELFTEST) || !defined(A20_KERNEL_BUILD)
    if (__atomic_load_n(&riscv64_trap_t0_test_active, __ATOMIC_RELAXED) &&
        arch_current_cpu_id() == riscv64_trap_t0_test_cpu)
        __atomic_store_n(&riscv64_trap_t0_test_seen, 1, __ATOMIC_RELEASE);
#endif
    timer_irq_tick();
    kernel_progress_timer_tick();
    uint64_t now = timer_get_ticks();
    timer_set_interval(proc_next_timer_interval(now));
    proc_sched_tick(from_user);
}

#if defined(CONFIG_BOOT_SELFTEST) || !defined(A20_KERNEL_BUILD)
int riscv64_trap_t0_selftest(void)
{
    riscv64_trap_t0_test_cpu = arch_current_cpu_id();
    __atomic_store_n(&riscv64_trap_t0_test_seen, 0, __ATOMIC_RELAXED);
    int result = riscv64_trap_t0_test_asm(arch_timer_frequency() / 10);
    int seen = __atomic_load_n(&riscv64_trap_t0_test_seen, __ATOMIC_ACQUIRE);
    return result == 0 && seen;
}
#endif

void trap_init(void) {
    arch_write_tvec((uint64_t)__trap_from_kernel);
    arch_write_sscratch(0);
    /* The priority array starts at offset 0 with one 32-bit word per interrupt
     * ID, so UART0_IRQ's word is base + ID * 4.  PLIC_PRIORITY is global rather
     * than per-context, which is why re-running this from a secondary hart (see
     * smp_secondary_init) is harmless.  The value must be non-zero: a source
     * whose priority is 0 is never delivered no matter what this hart's
     * thresholds are, and 1 is the lowest priority that can still reach a
     * context programmed with SPRIORITY = 0. */
    *(volatile uint32_t *)(PLIC_PRIORITY + UART0_IRQ * 4) = 1;
    /* plic_init_hart() derives the context from this CPU's own hart ID, so
     * calling trap_init() again from smp_secondary_init() programs that
     * secondary's own gateway and threshold: the PLIC selects the context by the
     * access address, with no hardware state to set up first. */
    plic_init_hart();
    /* sie bit 9 (SEIE) is the supervisor-wide gateway for the PLIC and bit 1
     * (SSIE) the software-interrupt gate, which is the only way the IPI branch
     * in arch_handle_irq() below can ever be entered.  OR-ed in rather than
     * assigned so the timer bit that earlier boot code may have set survives. */
    arch_write_sie(arch_read_sie() | SIE_SEIE | SIE_SSIE);
}

void arch_handle_irq(uint64_t irq, int from_user) {
    /* scause 5 is the supervisor timer interrupt raised straight from the
     * CLINT (ACLINT on the 32-bit port).  It is not a PLIC source, so it needs
     * neither a claim nor a completion. */
    if (irq == IRQ_S_TIMER) {
        handle_timer_irq(from_user);
        return;
    }

    /* scause 9 is the supervisor external interrupt, the single S-level entry
     * point for the whole PLIC.  One claim per trap is deliberate: a second
     * pending source stays pending and re-enters here after this trap returns,
     * so there is nothing to drain in a loop, and looping instead would hold off
     * the timer for as long as the sources keep arriving. */
    if (irq == IRQ_S_EXT) {
        uint32_t irq_id = arch_plic_claim();
        if (irq_id != 0) {
            static int ext_dbg_once;
            if (!ext_dbg_once) { ext_dbg_once = 1;
                klog_event(KLOG_INFO, "IRQDBG", "first S-ext claim irq_id=%u\n", irq_id); }
            driver_irq_dispatch(irq_id);
        } else {
            static int ext_spurious_once;
            if (!ext_spurious_once) { ext_spurious_once = 1;
                klog_event(KLOG_INFO, "IRQDBG", "S-ext trap with claim=0\n"); }
        }
        arch_plic_complete(irq_id);
        return;
    }

    if (irq == IRQ_S_SOFT) {
        /* sip bit 1 (SSIP) is write-1-to-clear and this store touches only the
         * current hart's register, so the hart consumes its own pending software
         * interrupt and no other hart's IPI is lost. */
        arch_write_sip(arch_read_sip() & ~SIE_SSIE);
#ifdef CONFIG_SMP
        extern void rv64_ipi_tlb_flush_handler(void);
        extern void riscv64_kexec_ipi(void);
        riscv64_kexec_ipi();
        rv64_ipi_tlb_flush_handler();
        /* The persistent need_resched flag is consumed at a safe return point. */
        proc_sched_handle_reschedule_ipi();
#else
        timer_set_interval(proc_next_timer_interval(timer_get_ticks()));
        proc_sched_request_current();
#endif
    }
}

#ifdef CONFIG_SMP
/* Weak default so a RISC-V board that does not implement generation-based TLB
 * shootdowns (or does not enable SMP) still links; such a board must not set
 * smp_platform_ops.remote_tlb_flush unless its handler publishes acks. */
__attribute__((weak))
void rv64_ipi_tlb_flush_handler(void)
{
    __asm__ __volatile__("sfence.vma" ::: "memory");
}
#endif /* CONFIG_SMP */

#endif /* CONFIG_RISCV64 */
