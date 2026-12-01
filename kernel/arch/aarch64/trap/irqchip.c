#ifdef CONFIG_AARCH64

#include "core/trap.h"
#include "platform.h"
#include "proc/proc.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "core/progress.h"
#include "core/stdio.h"
#include "core/cpu.h"
#include "core/smp.h"
#include "core/panic.h"
#include "arch_mmio.h"
#include "arch_timer_regs.h"
#include "smp_boot.h"

volatile uint64_t aarch64_trap_flags[CONFIG_NR_CPUS];

void aarch64_kexec_ipi(void);
#ifndef CONFIG_AARCH64_GICV3
static uint32_t aarch64_gic_iar[CONFIG_NR_CPUS];
#endif

/* GICv3 bases are runtime platform data: ACPI/FDT describes them on a
 * generic EFI target while embedded boards keep their compiled defaults.
 * Evaluate board macros at call time because some boards compute GICR_BASE
 * from runtime hardware detection. */
static uintptr_t aarch64_gicd_base;

static inline uintptr_t gicd_base(void) {
    return aarch64_gicd_base ? aarch64_gicd_base : (uintptr_t)GICD_BASE;
}

#ifdef CONFIG_AARCH64_GICV3
static uintptr_t aarch64_gicr_base;
static uintptr_t aarch64_gicr_size;

static inline uintptr_t gicr_base(void) {
    return aarch64_gicr_base ? aarch64_gicr_base : (uintptr_t)GICR_BASE;
}

static inline uintptr_t gicr_region_size(void) {
    if (aarch64_gicr_base)
        return aarch64_gicr_size;
#ifdef GICR_SIZE
    return (uintptr_t)GICR_SIZE;
#else
    return 0;
#endif
}

void aarch64_gicv3_set_bases(uintptr_t gicd, uintptr_t gicr, uintptr_t size)
{
    if (gicd)
        aarch64_gicd_base = gicd;
    if (gicr) {
        aarch64_gicr_base = gicr;
        aarch64_gicr_size = size;
    }
}
#endif

static inline volatile uint32_t *gicd_reg32(uint32_t off) {
    return (volatile uint32_t *)(uintptr_t)(gicd_base() + off);
}

#ifndef CONFIG_AARCH64_GICV3
static inline volatile uint32_t *gicc_reg32(uint32_t off) {
    return (volatile uint32_t *)(uintptr_t)(GICC_BASE + off);
}
#endif

static inline volatile uint8_t *gicd_reg8(uint32_t off) {
    return (volatile uint8_t *)(uintptr_t)(gicd_base() + off);
}

#ifdef CONFIG_AARCH64_GICV3
static uintptr_t gicr_bases[CONFIG_NR_CPUS];

static inline volatile uint32_t *gicr_reg32(uint32_t off) {
    return (volatile uint32_t *)(gicr_bases[cpu_current_id()] + off);
}

static uintptr_t gicv3_cpu_redistributor(void) {
    uintptr_t region_base = gicr_base();
    uintptr_t region_size = gicr_region_size();
    if (!region_size)
        return region_base;
    uint64_t mpidr = arch_smp_boot_hw_id();
    uint32_t affinity = (mpidr & 0xffffffU) | ((mpidr >> 8) & 0xff000000U);
    for (uintptr_t offset = 0; offset + 0x20000 <= region_size;) {
        uintptr_t base = region_base + offset;
        uint64_t typer = aarch64_mmio_read64((const void *)(base + 8));
        if ((uint32_t)(typer >> 32) == affinity)
            return base;
        if (typer & (1U << 4)) /* Last */
            break;
#ifdef GICR_STRIDE
        offset += GICR_STRIDE;
#else
        offset += (typer & (1U << 1)) ? 0x40000 : 0x20000;
#endif
    }
    return 0;
}

void aarch64_gicv3_send_reschedule(uint64_t mpidr) {
    unsigned aff0 = mpidr & 0xffU;
    if (aff0 >= 16)
        return;
    uint64_t sgi = ((mpidr & 0xff00000000ULL) << 16) |
                   ((mpidr & 0xff0000U) << 16) | ((mpidr & 0xff00U) << 8) |
                   ((uint64_t)IRQ_S_SOFT << 24) | (1U << aff0);
    __asm__ __volatile__("dsb ishst\n\tmsr icc_sgi1r_el1, %0\n\tisb"
                         :: "r"(sgi) : "memory");
}

static void gic_wait_clear(volatile uint32_t *reg, uint32_t mask) {
    for (unsigned spin = 0; spin < 1000000; spin++) {
        if (!(aarch64_mmio_read32(reg) & mask))
            return;
        arch_cpu_relax();
    }
    panic("GICv3: timeout at %p (mask 0x%x)", (void *)reg, mask);
}
#endif

#define GICD_CTLR           0x000
#define GICD_ISENABLER(n)   (0x100 + (uint32_t)(n) * 4)
#define GICD_IPRIORITYR(n)  (0x400 + (uint32_t)(n))
#define GICD_ITARGETSR(n)   (0x800 + (uint32_t)(n))
#define GIC_RESCHEDULE_SGI  IRQ_S_SOFT

#define GICC_CTLR           0x0000
#define GICC_PMR            0x0004
#define GICC_IAR            0x000C
#define GICC_EOIR           0x0010

#define ESR_EC_UNKNOWN      0x00U
#define ESR_EC_SVC64        0x15U
#define ESR_EC_IABT_LOW     0x20U
#define ESR_EC_IABT_CUR     0x21U
#define ESR_EC_PC_ALIGN     0x22U
#define ESR_EC_DABT_LOW     0x24U
#define ESR_EC_DABT_CUR     0x25U
#define ESR_EC_SP_ALIGN     0x26U
#define ESR_EC_BRK_LOW      0x3CU
#define ESR_ISS_WNR         (1U << 6)
#define ESR_FSC_ALIGN       0x21U

static inline int aarch64_abort_is_page_fault(uint64_t esr) {
    uint64_t fsc = esr & 0x3FUL;
    switch (fsc) {
    case 0x04: case 0x05: case 0x06: case 0x07:
    case 0x09: case 0x0A: case 0x0B:
    case 0x0D: case 0x0E: case 0x0F:
        return 1;
    default:
        return 0;
    }
}

uint64_t aarch64_decode_sync_cause(uint64_t esr) {
    uint64_t ec = (esr >> 26) & 0x3FUL;
    switch (ec) {
    case ESR_EC_SVC64:
        return CAUSE_ECALL_U;
    case ESR_EC_IABT_LOW:
    case ESR_EC_IABT_CUR:
        return aarch64_abort_is_page_fault(esr) ? CAUSE_INSN_PAGE_FAULT : CAUSE_INSN_FAULT;
    case ESR_EC_DABT_LOW:
    case ESR_EC_DABT_CUR:
        if ((esr & 0x3FUL) == ESR_FSC_ALIGN)
            return CAUSE_LOAD_MISALIGNED;
        if (aarch64_abort_is_page_fault(esr))
            return (esr & ESR_ISS_WNR) ? CAUSE_STORE_PAGE_FAULT : CAUSE_LOAD_PAGE_FAULT;
        return (esr & ESR_ISS_WNR) ? CAUSE_STORE_FAULT : CAUSE_LOAD_FAULT;
    case ESR_EC_PC_ALIGN:
        return CAUSE_INSN_FAULT;
    case ESR_EC_SP_ALIGN:
        return CAUSE_STORE_FAULT;
    case ESR_EC_BRK_LOW:
        return CAUSE_BREAKPOINT;
    case ESR_EC_UNKNOWN:
    default:
        return CAUSE_ILLEGAL_INSN;
    }
}

static void gic_enable_irq(uint32_t irq) {
#ifdef CONFIG_AARCH64_GICV3
    volatile uint32_t *base = irq < 32U ? gicr_reg32(0x10000) : gicd_reg32(0);
    aarch64_mmio_write32(base + GICD_ISENABLER(irq / 32U) / 4, 1U << (irq % 32U));
#else
    *gicd_reg32(GICD_ISENABLER(irq / 32U)) = 1U << (irq % 32U);
#endif
}

static void gic_set_priority(uint32_t irq, uint8_t prio) {
#ifdef CONFIG_AARCH64_GICV3
    volatile uint8_t *base = irq < 32U
        ? (volatile uint8_t *)gicr_reg32(0x10000)
        : gicd_reg8(0);
    aarch64_mmio_write8(base + GICD_IPRIORITYR(irq), prio);
#else
    *gicd_reg8(GICD_IPRIORITYR(irq)) = prio;
#endif
}

#ifndef CONFIG_AARCH64_GICV3
static void gic_set_target(uint32_t irq, uint8_t mask) {
    *gicd_reg8(GICD_ITARGETSR(irq)) = mask;
}
#endif

static void gic_eoi(uint32_t irq) {
#ifdef CONFIG_AARCH64_GICV3
    __asm__ __volatile__("msr icc_eoir1_el1, %0" :: "r"((uint64_t)irq) : "memory");
#else
    unsigned cpu = cpu_current_id();
    uint32_t iar = aarch64_gic_iar[cpu];
    *gicc_reg32(GICC_EOIR) = (iar & 0x3FFU) == irq ? iar : irq;
#endif
}

#ifdef CONFIG_AARCH64_GICV3
static void gicv3_init_distributor(void) {
    /* ARE_NS must change while both non-secure groups are disabled. */
    uint32_t ctlr = aarch64_mmio_read32(gicd_reg32(GICD_CTLR)) & ~3U;
    /* Preserve ARE_NS: clearing it is invalid. */
    aarch64_mmio_write32(gicd_reg32(GICD_CTLR), ctlr);
    gic_wait_clear(gicd_reg32(GICD_CTLR), 1U << 31);
    /* Firmware IRQ enables must not survive into unregistered OS devices. */
    unsigned groups = (aarch64_mmio_read32(gicd_reg32(0x004)) & 0x1fU) + 1U;
    for (unsigned group = 1; group < groups; group++)
        aarch64_mmio_write32(gicd_reg32(0x180 + group * 4), 0xffffffffU);
    gic_wait_clear(gicd_reg32(GICD_CTLR), 1U << 31);
    ctlr |= 1U << 4;
    aarch64_mmio_write32(gicd_reg32(GICD_CTLR), ctlr);
    gic_wait_clear(gicd_reg32(GICD_CTLR), 1U << 31);
    aarch64_mmio_write32(gicd_reg32(GICD_CTLR), ctlr | (1U << 1));
    gic_wait_clear(gicd_reg32(GICD_CTLR), 1U << 31);
}

static void gicv3_enable_spi(uint32_t irq) {
    unsigned count = ((aarch64_mmio_read32(gicd_reg32(4)) & 31U) + 1U) * 32U;
    if (irq < 32U || irq >= 1020U || irq >= count)
        return;
    uint64_t mpidr;
    __asm__ __volatile__("mrs %0, mpidr_el1" : "=r"(mpidr));
    volatile uint32_t *group = gicd_reg32(0x80 + (irq / 32U) * 4);
    aarch64_mmio_write32(group, aarch64_mmio_read32(group) | (1U << (irq % 32U)));
    aarch64_mmio_write64(gicd_reg32(0x6000 + irq * 8U),
                         mpidr & 0x000000ff00ffffffULL);
    gic_set_priority(irq, 0x40);
    arch_mb();
    gic_enable_irq(irq);
}

static void gicv3_disable_spi(uint32_t irq) {
    unsigned count = ((aarch64_mmio_read32(gicd_reg32(4)) & 31U) + 1U) * 32U;
    if (irq < 32U || irq >= 1020U || irq >= count)
        return;
    aarch64_mmio_write32(gicd_reg32(0x180 + (irq / 32U) * 4), 1U << (irq % 32U));
    gic_wait_clear(gicd_reg32(GICD_CTLR), 1U << 31);
}

const irqchip_ops_t aarch64_gicv3_ops = {
    .enable_irq = gicv3_enable_spi,
    .disable_irq = gicv3_disable_spi,
    .eoi = gic_eoi,
};
#endif

uint64_t aarch64_gic_ack(void) {
#ifdef CONFIG_AARCH64_GICV3
    uint64_t irq;
    __asm__ __volatile__("mrs %0, icc_iar1_el1" : "=r"(irq));
    return irq & 0xFFFFFFU;
#else
    unsigned cpu = cpu_current_id();
    uint32_t iar = *gicc_reg32(GICC_IAR);
    aarch64_gic_iar[cpu] = iar;
    return iar & 0x3FFU;
#endif
}

static void gic_init(void) {
#ifdef CONFIG_AARCH64_GICV3
    uint64_t value;
    unsigned cpu = cpu_current_id();
    gicr_bases[cpu] = gicv3_cpu_redistributor();
    if (!gicr_bases[cpu]) {
        if (!cpu)
            panic("GICv3: no boot CPU redistributor");
        printf("[GICv3] no redistributor for CPU%u\n", cpu);
        arch_halt();
    }

    /* Enable the system-register CPU interface and Group 1 interrupts. */
    __asm__ __volatile__("mrs %0, icc_sre_el1" : "=r"(value));
    value |= 1U;
    __asm__ __volatile__("msr icc_sre_el1, %0\n\tisb" :: "r"(value) : "memory");

    if (cpu == 0)
        gicv3_init_distributor();

    /* Wake this CPU's redistributor. */
    uint32_t waker = aarch64_mmio_read32(gicr_reg32(0x14));
    aarch64_mmio_write32(gicr_reg32(0x14), waker & ~(1U << 1));
    gic_wait_clear(gicr_reg32(0x14), 1U << 2);

    /* Own only wired interrupts until an ITS driver installs LPI tables. */
    uint32_t redist_ctlr = aarch64_mmio_read32(gicr_reg32(0x000));
    aarch64_mmio_write32(gicr_reg32(0x000), redist_ctlr & ~1U);
    aarch64_mmio_write32(gicr_reg32(0x10000 + 0x180), 0xffffffffU);
    gic_wait_clear(gicr_reg32(0x000), 1U << 3);
    aarch64_mmio_write32(gicr_reg32(0x10000 + 0x380), 0xffffffffU);

    /* The UART SPI is handled as non-secure Group 1. */
#ifndef CONFIG_COOPERATIVE_BOOT
    /* The normal AArch64 boards use the architected timer PPI as Group 1. */
    uint32_t group = aarch64_mmio_read32(gicr_reg32(0x10000 + 0x80));
    aarch64_mmio_write32(gicr_reg32(0x10000 + 0x80), group | (1U << IRQ_S_TIMER) | (1U << GIC_RESCHEDULE_SGI));
    uint32_t config = aarch64_mmio_read32(gicr_reg32(0x10000 + 0xc04));
    aarch64_mmio_write32(gicr_reg32(0x10000 + 0xc04),
                         config & ~(2U << ((IRQ_S_TIMER - 16U) * 2U)));
#endif
    int uart_irq = arch_uart_irq();
    if (cpu == 0 && uart_irq >= 32) {
        unsigned irq = (unsigned)uart_irq;
        gicv3_enable_spi(irq);
    }

#ifndef CONFIG_COOPERATIVE_BOOT
    gic_set_priority(GIC_RESCHEDULE_SGI, 0x20);
    gic_enable_irq(GIC_RESCHEDULE_SGI);
    gic_set_priority(IRQ_S_TIMER, 0x40);
    gic_enable_irq(IRQ_S_TIMER);
#endif

    /* EOI also deactivates: inherited split EOI mode would leave IRQs active. */
    __asm__ __volatile__("mrs %0, icc_ctlr_el1" : "=r"(value));
    value &= ~(1UL << 1);
    __asm__ __volatile__("msr icc_ctlr_el1, %0\n\tisb" :: "r"(value) : "memory");
    value = 0xFF;
    __asm__ __volatile__("msr icc_pmr_el1, %0" :: "r"(value) : "memory");
    value = 0;
    __asm__ __volatile__("msr icc_bpr1_el1, %0" :: "r"(value) : "memory");
    value = 1;
    __asm__ __volatile__("msr icc_igrpen1_el1, %0\n\tisb" :: "r"(value) : "memory");
#else
    unsigned cpu = cpu_current_id();
    if (cpu == 0)
        *gicd_reg32(GICD_CTLR) = 0;
    *gicc_reg32(GICC_CTLR) = 0;

    gic_set_priority(GIC_RESCHEDULE_SGI, 0x20);
    gic_set_priority(IRQ_S_TIMER, 0x40);
    if (cpu == 0) {
        gic_set_priority(UART0_IRQ, 0x40);
        gic_set_target(UART0_IRQ, 0x01);
    }
    gic_enable_irq(GIC_RESCHEDULE_SGI);
    gic_enable_irq(IRQ_S_TIMER);
    if (cpu == 0)
        gic_enable_irq(UART0_IRQ);

    *gicc_reg32(GICC_PMR) = 0xFF;
    *gicc_reg32(GICC_CTLR) = 1;
    if (cpu == 0)
        *gicd_reg32(GICD_CTLR) = 1;
#endif
}

static void handle_timer_irq(int from_user) {
#ifndef CONFIG_COOPERATIVE_BOOT
    /* Sample before timer_set_interval() rewrites the compare register: the
     * CVAL that fired is the deadline this IRQ was late against. */
    uint64_t deadline;
    uint64_t now;
    __asm__ __volatile__("mrs %0, " A64_TIMER_CVAL : "=r"(deadline));
    now = timer_get_ticks();
    timer_irq_latency_sample(deadline, now);
#endif
    timer_irq_tick();
    kernel_progress_timer_tick();
    timer_set_interval(proc_next_timer_interval(timer_get_ticks()));
    gic_eoi(IRQ_S_TIMER);
    proc_sched_tick(from_user);
}

void trap_init(void) {
    arch_write_tvec((uint64_t)aarch64_vector_table);
    aarch64_enable_pan();
    gic_init();
}

void arch_handle_irq(uint64_t irq, int from_user) {
    if (irq >= 1020)
        return;

    if (irq == IRQ_S_TIMER) {
        handle_timer_irq(from_user);
        return;
    }

    if (irq == GIC_RESCHEDULE_SGI) {
        gic_eoi(GIC_RESCHEDULE_SGI);
        aarch64_kexec_ipi();
        proc_sched_handle_reschedule_ipi();
        return;
    }

    driver_irq_dispatch((uint32_t)irq);
}

#endif /* CONFIG_AARCH64 */
