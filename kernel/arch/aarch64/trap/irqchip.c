#ifdef CONFIG_AARCH64

#include "core/trap.h"
#include "platform.h"
#include "proc/proc.h"
#include "mm/mm.h"
#include "mm/vm.h"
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
#define ESR_EC_SYS64        0x18U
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

#define AA64_READ_SYSREG(reg) ({                          \
    uint64_t _v;                                          \
    __asm__ __volatile__("mrs %0, " #reg : "=r"(_v));     \
    _v;                                                   \
})

typedef struct aarch64_safe_id_regs {
    uint64_t pfr0;
    uint64_t pfr1;
    uint64_t isar0;
    uint64_t isar1;
    uint64_t mmfr2;
    uint64_t ctr;
} aarch64_safe_id_regs_t;

static spinlock_t g_aa64_id_lock = SPINLOCK_INIT;
static uint64_t g_aa64_cpu_midr[CONFIG_NR_CPUS];
static uint8_t  g_aa64_cpu_midr_valid[CONFIG_NR_CPUS];
static aarch64_safe_id_regs_t g_aa64_safe_regs;
static uint64_t g_aa64_hwcap_common;
static uint8_t  g_aa64_hwcap_ready;

static uint64_t aa64_u4_min_fields(uint64_t a, uint64_t b, uint64_t field_mask)
{
    uint64_t out = 0;
    for (unsigned shift = 0; shift < 64; shift += 4) {
        if (!((field_mask >> shift) & 0xfUL))
            continue;
        uint64_t fa = (a >> shift) & 0xfUL;
        uint64_t fb = (b >> shift) & 0xfUL;
        out |= (fa < fb ? fa : fb) << shift;
    }
    return out;
}

static uint64_t aa64_s4_min_field(uint64_t a, uint64_t b, unsigned shift)
{
    int8_t sa = (int8_t)(((a >> shift) & 0xfUL) << 4) >> 4;
    int8_t sb = (int8_t)(((b >> shift) & 0xfUL) << 4) >> 4;
    uint64_t m = (uint64_t)(uint8_t)(sa < sb ? sa : sb) & 0xfUL;
    return m << shift;
}

/* Mask raw EL1 ID registers down to userspace-visible architectural extensions
 * that A20OS actually supports and context-switches across EL0 tasks (zeroing
 * unsupported SVE/SME/MTE/BTI/PAC/EL1-internal fields). */
static void aarch64_sanitize_raw_id_regs(uint64_t raw_pfr0, uint64_t raw_pfr1,
                                         uint64_t raw_isar0, uint64_t raw_isar1,
                                         uint64_t raw_mmfr2, uint64_t raw_ctr,
                                         aarch64_safe_id_regs_t *out)
{
    (void)raw_pfr1;
    /* ID_AA64PFR0_EL1: FP[19:16], AdvSIMD[23:20], DIT[51:48], CSV2[59:56], CSV3[63:60].
     * SVE[35:32] is zeroed because the kernel does not save/restore Z/P regs. */
    out->pfr0 = raw_pfr0 & 0xff0f000000ff0000UL;
    /* ID_AA64PFR1_EL1: zero BT/SSBS/MTE/SME until kernel enables & context-switches them. */
    out->pfr1 = 0UL;
    /* ID_AA64ISAR0_EL1: AES, SHA1, SHA2, CRC32, ATOMIC, RDM, SHA3, SM3, SM4, DP, FHM, TS. */
    out->isar0 = raw_isar0 & 0x00fffffff0fffff0UL;
    /* ID_AA64ISAR1_EL1: DPB, JSCVT, FCMA, LRCPC, FRINTTS, SB, SPECRES, BF16, DGH, I8MM;
     * zero PAC fields (APA/API/GPA/GPI) because PAC keys are not context-switched. */
    out->isar1 = raw_isar1 & 0x00ffffff00fff00fUL;
    /* ID_AA64MMFR2_EL1: AT[35:32] (FEAT_LSE2 / HWCAP_USCAT) only. */
    out->mmfr2 = raw_mmfr2 & 0x0000000f00000000UL;
    /* CTR_EL0: preserve RES1 bit 31 and userspace cache-line/coherency fields. */
    out->ctr = (raw_ctr & 0x3fffffffUL) | (1UL << 31);
}

static void aarch64_merge_safe_id_regs(aarch64_safe_id_regs_t *acc,
                                       const aarch64_safe_id_regs_t *cpu_regs)
{
    /* PFR0: FP[19:16] and AdvSIMD[23:20] are signed 4-bit fields (0xF = absent);
     * DIT/CSV2/CSV3 are unsigned feature-level fields. */
    uint64_t pfr0 = aa64_s4_min_field(acc->pfr0, cpu_regs->pfr0, 16) |
                    aa64_s4_min_field(acc->pfr0, cpu_regs->pfr0, 20) |
                    aa64_u4_min_fields(acc->pfr0, cpu_regs->pfr0, 0xff0f000000000000UL);
    acc->pfr0 = pfr0;
    acc->pfr1 = 0UL;
    acc->isar0 = aa64_u4_min_fields(acc->isar0, cpu_regs->isar0, 0x00fffffff0fffff0UL);
    acc->isar1 = aa64_u4_min_fields(acc->isar1, cpu_regs->isar1, 0x00ffffff00fff00fUL);
    acc->mmfr2 = aa64_u4_min_fields(acc->mmfr2, cpu_regs->mmfr2, 0x0000000f00000000UL);

    /* CTR_EL0: minimum IminLine/DminLine/ERG/CWG, AND IDC/DIC, conservative L1Ip. */
    uint64_t a = acc->ctr;
    uint64_t b = cpu_regs->ctr;
    uint64_t imin = ((a & 0xfUL) < (b & 0xfUL)) ? (a & 0xfUL) : (b & 0xfUL);
    uint64_t dmin = (((a >> 16) & 0xfUL) < ((b >> 16) & 0xfUL))
                        ? ((a >> 16) & 0xfUL) : ((b >> 16) & 0xfUL);
    uint64_t erg = (((a >> 20) & 0xfUL) < ((b >> 20) & 0xfUL))
                       ? ((a >> 20) & 0xfUL) : ((b >> 20) & 0xfUL);
    uint64_t cwg = (((a >> 24) & 0xfUL) < ((b >> 24) & 0xfUL))
                       ? ((a >> 24) & 0xfUL) : ((b >> 24) & 0xfUL);
    uint64_t l1ip_a = (a >> 14) & 0x3UL;
    uint64_t l1ip_b = (b >> 14) & 0x3UL;
    uint64_t l1ip = (l1ip_a == l1ip_b) ? l1ip_a : 0x2UL; /* VIPT fallback */
    uint64_t idc_dic = (a & b) & (0x3UL << 28);
    acc->ctr = (1UL << 31) | idc_dic | (cwg << 24) | (erg << 20) |
               (dmin << 16) | (l1ip << 14) | imin;
}

static uint64_t aarch64_hwcap_from_safe_regs(const aarch64_safe_id_regs_t *r)
{
    uint64_t pfr0  = r->pfr0;
    uint64_t isar0 = r->isar0;
    uint64_t isar1 = r->isar1;
    uint64_t mmfr2 = r->mmfr2;
    /* Linux AArch64 AT_HWCAP bits (asm/hwcap.h). Derived strictly from the
     * sanitized system-wide ID registers so AT_HWCAP and emulated EL0 MRS
     * registers always agree across heterogeneous CPUs. */
    uint64_t cap = (1UL << 11); /* HWCAP_CPUID */
    int8_t fp_s = (int8_t)(((pfr0 >> 16) & 0xfUL) << 4) >> 4;
    int8_t asimd_s = (int8_t)(((pfr0 >> 20) & 0xfUL) << 4) >> 4;
    if (fp_s >= 0) cap |= (1UL << 0);     /* HWCAP_FP */
    if (asimd_s >= 0) cap |= (1UL << 1);  /* HWCAP_ASIMD */
    if (fp_s >= 1) cap |= (1UL << 9);     /* HWCAP_FPHP */
    if (asimd_s >= 1) cap |= (1UL << 10); /* HWCAP_ASIMDHP */
    if (((isar0 >> 4)  & 0xfUL) >= 1UL) cap |= (1UL << 3);  /* AES */
    if (((isar0 >> 4)  & 0xfUL) >= 2UL) cap |= (1UL << 4);  /* PMULL */
    if (((isar0 >> 8)  & 0xfUL) >= 1UL) cap |= (1UL << 5);  /* SHA1 */
    if (((isar0 >> 12) & 0xfUL) >= 1UL) cap |= (1UL << 6);  /* SHA2 */
    if (((isar0 >> 16) & 0xfUL) >= 1UL) cap |= (1UL << 7);  /* CRC32 */
    if (((isar0 >> 20) & 0xfUL) >= 2UL) cap |= (1UL << 8);  /* ATOMICS */
    if (((isar0 >> 28) & 0xfUL) >= 1UL) cap |= (1UL << 12); /* ASIMDRDM */
    if (((isar1 >> 12) & 0xfUL) >= 1UL) cap |= (1UL << 13); /* JSCVT */
    if (((isar1 >> 16) & 0xfUL) >= 1UL) cap |= (1UL << 14); /* FCMA */
    if (((isar1 >> 20) & 0xfUL) >= 1UL) cap |= (1UL << 15); /* LRCPC */
    if (((isar1 >> 0)  & 0xfUL) >= 1UL) cap |= (1UL << 16); /* DCPOP */
    if (((isar0 >> 32) & 0xfUL) >= 1UL) cap |= (1UL << 17); /* SHA3 */
    if (((isar0 >> 36) & 0xfUL) >= 1UL) cap |= (1UL << 18); /* SM3 */
    if (((isar0 >> 40) & 0xfUL) >= 1UL) cap |= (1UL << 19); /* SM4 */
    if (((isar0 >> 44) & 0xfUL) >= 1UL) cap |= (1UL << 20); /* ASIMDDP */
    if (((isar0 >> 12) & 0xfUL) >= 2UL) cap |= (1UL << 21); /* SHA512 */
    if (((isar0 >> 48) & 0xfUL) >= 1UL) cap |= (1UL << 23); /* ASIMDFHM */
    if (((mmfr2 >> 32) & 0xfUL) >= 1UL) cap |= (1UL << 25); /* USCAT */
    if (((isar1 >> 20) & 0xfUL) >= 2UL) cap |= (1UL << 26); /* ILRCPC */
    if (((isar0 >> 52) & 0xfUL) >= 1UL) cap |= (1UL << 27); /* FLAGM */
    return cap;
}

static void aarch64_read_local_safe_id_regs(aarch64_safe_id_regs_t *out)
{
    aarch64_sanitize_raw_id_regs(
        AA64_READ_SYSREG(id_aa64pfr0_el1),
        AA64_READ_SYSREG(id_aa64pfr1_el1),
        AA64_READ_SYSREG(id_aa64isar0_el1),
        AA64_READ_SYSREG(id_aa64isar1_el1),
        AA64_READ_SYSREG(s3_0_c0_c7_2),
        AA64_READ_SYSREG(ctr_el0),
        out);
}

static void aarch64_record_cpu_id_local(unsigned cpu) {
    if (cpu < CONFIG_NR_CPUS) {
        g_aa64_cpu_midr[cpu] = AA64_READ_SYSREG(midr_el1);
        __atomic_store_n(&g_aa64_cpu_midr_valid[cpu], 1, __ATOMIC_RELEASE);
    }
    aarch64_safe_id_regs_t local;
    aarch64_read_local_safe_id_regs(&local);
    uint64_t irq = spin_lock_irqsave(&g_aa64_id_lock);
    if (!g_aa64_hwcap_ready) {
        g_aa64_safe_regs = local;
        g_aa64_hwcap_common = aarch64_hwcap_from_safe_regs(&g_aa64_safe_regs);
        __atomic_store_n(&g_aa64_hwcap_ready, 1, __ATOMIC_RELEASE);
    } else {
        /* Intersect features field-by-field across online CPUs so heterogeneous
         * big.LITTLE systems advertise identical capabilities via both AT_HWCAP
         * and emulated EL0 MRS ID registers. */
        aarch64_merge_safe_id_regs(&g_aa64_safe_regs, &local);
        __atomic_store_n(&g_aa64_hwcap_common,
                         aarch64_hwcap_from_safe_regs(&g_aa64_safe_regs),
                         __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_aa64_id_lock, irq);
}

static void gic_init(void) {
    aarch64_record_cpu_id_local(cpu_current_id());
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

int arch_sysfs_cpu_midr(unsigned cpu, uint64_t *out) {
    if (!out || cpu >= CONFIG_NR_CPUS)
        return -1;
    if (__atomic_load_n(&g_aa64_cpu_midr_valid[cpu], __ATOMIC_ACQUIRE)) {
        *out = g_aa64_cpu_midr[cpu];
        return 0;
    }
    if (cpu == cpu_current_id()) {
        aarch64_record_cpu_id_local(cpu);
        *out = g_aa64_cpu_midr[cpu];
        return 0;
    }
    return -1;
}

uint64_t aarch64_elf_hwcap(void) {
    if (__atomic_load_n(&g_aa64_hwcap_ready, __ATOMIC_ACQUIRE))
        return __atomic_load_n(&g_aa64_hwcap_common, __ATOMIC_ACQUIRE);
    aarch64_safe_id_regs_t local;
    aarch64_read_local_safe_id_regs(&local);
    return aarch64_hwcap_from_safe_regs(&local);
}

int arch_handle_user_exception(trap_context_t *ctx, reg_t code,
                               vaddr_t sepc, vaddr_t stval) {
    if (!ctx)
        return 0;

    uint64_t esr = arch_read_esr();
    uint64_t ec = (esr >> 26) & 0x3FUL;

    /* ARMv8 alignment faults (Data Abort FSC=0x21, PC/SP alignment) map to
     * Linux SIGBUS with BUS_ADRALN rather than SIGSEGV. FEX-Emu relies on
     * SIGBUS/STATUS_DATATYPE_MISALIGNMENT to emulate unaligned x86 atomics
     * (e.g. stlrh/ldaxr) on ARMv8.0 CPUs without FEAT_LSE2. */
    if ((code == CAUSE_LOAD_FAULT || code == CAUSE_STORE_FAULT ||
         code == CAUSE_INSN_FAULT) &&
        (((ec == ESR_EC_DABT_LOW) && ((esr & 0x3FUL) == ESR_FSC_ALIGN)) ||
         ec == ESR_EC_PC_ALIGN || ec == ESR_EC_SP_ALIGN)) {
        return trap_deliver_user_sync_signal(ctx, SIGBUS, stval, BUS_ADRALN);
    }

    if (code != CAUSE_ILLEGAL_INSN)
        return 0;

    if (ec != ESR_EC_UNKNOWN && ec != ESR_EC_SYS64)
        return 0;

    task_t *cur = proc_current();
    uint32_t insn = 0;
    if (!cur || !cur->mm || !cur->mm->pgdir ||
        !mm_fetch_user_insn32(cur->mm->pgdir, sepc, &insn))
        return 0;

    /* ARMv8 MRS Xt, S<op0>_<op1>_C<CRn>_C<CRm>_<op2>:
     * bits [31:20] = 0xd53, bits [19:5] = o0:op1:CRn:CRm:op2, bits [4:0] = Rt. */
    if ((insn & 0xfff00000U) != 0xd5300000U)
        return 0;

    uint32_t reg_id = (insn >> 5) & 0x7fffU;
    uint32_t rt     = insn & 0x1fU;
    uint32_t o0     = (reg_id >> 14) & 0x1U;
    uint32_t op1    = (reg_id >> 11) & 0x7U;
    uint32_t crn    = (reg_id >> 7)  & 0xFU;
    uint32_t crm    = (reg_id >> 3)  & 0xFU;
    if (o0 != 1U)
        return 0;
    uint64_t val = 0;

    aarch64_safe_id_regs_t safe;
    if (__atomic_load_n(&g_aa64_hwcap_ready, __ATOMIC_ACQUIRE)) {
        uint64_t irq = spin_lock_irqsave(&g_aa64_id_lock);
        safe = g_aa64_safe_regs;
        spin_unlock_irqrestore(&g_aa64_id_lock, irq);
    } else {
        aarch64_read_local_safe_id_regs(&safe);
    }

    switch (reg_id) {
    /* MIDR_EL1 remains per-CPU; architectural feature registers return the
     * sanitized system-wide intersection matching AT_HWCAP. */
    case 0x4000: val = AA64_READ_SYSREG(midr_el1); break;
    case 0x4006: val = 0UL; break; /* REVIDR_EL1: RAZ per Linux cpufeature */
    case 0x4020: val = safe.pfr0; break;
    case 0x4021: val = safe.pfr1; break;
    case 0x4024: val = 0UL; break; /* ID_AA64ZFR0_EL1 (SVE disabled) */
    case 0x4025: val = 0UL; break; /* ID_AA64SMFR0_EL1 (SME disabled) */
    case 0x4028: val = 0UL; break; /* ID_AA64DFR0_EL1 */
    case 0x4029: val = 0UL; break; /* ID_AA64DFR1_EL1 */
    case 0x402c: val = 0UL; break; /* ID_AA64AFR0_EL1 */
    case 0x402d: val = 0UL; break; /* ID_AA64AFR1_EL1 */
    case 0x4030: val = safe.isar0; break;
    case 0x4031: val = safe.isar1; break;
    case 0x4032: val = 0UL; break; /* ID_AA64ISAR2_EL1 */
    case 0x4038: val = 0UL; break; /* ID_AA64MMFR0_EL1 */
    case 0x4039: val = 0UL; break; /* ID_AA64MMFR1_EL1 */
    case 0x403a: val = safe.mmfr2; break;
    case 0x5801: val = safe.ctr; break;
    default:
        /* Architectural ARM64 EL1 ID register space (op0=3, op1=0, CRn=0, CRm=4..7)
         * reads as zero when unimplemented, matching Linux cpufeature.c. */
        if (op1 == 0U && crn == 0U && crm >= 4U && crm <= 7U) {
            val = 0UL;
            break;
        }
        return 0;
    }

    if (rt < 31U)
        ctx->x[rt] = val;
    ctx->elr += 4UL;
    return 1;
}

#endif /* CONFIG_AARCH64 */
