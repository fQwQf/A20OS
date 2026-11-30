#include "core/arch.h"
#include "core/smp.h"
#include "gicv3_device.h"

#ifdef CONFIG_AARCH64_GICV3

/* GICR_TYPER contains the MPIDR affinities without the reserved byte. */
uint64_t aarch64_gicv3_find_redistributor(uint64_t base, uint64_t size) {
    uint64_t mpidr = arch_smp_boot_hw_id();
    uint32_t affinity = (uint32_t)(mpidr & 0xffffffU) |
                        (uint32_t)((mpidr >> 8) & 0xff000000U);
    for (uint64_t offset = 0; offset + 0x20000 <= size;) {
        uint64_t frame = base + offset;
        uint64_t typer = *(volatile uint64_t *)(uintptr_t)(frame + 8);
        if ((uint32_t)(typer >> 32) == affinity)
            return frame;
        if (typer & (1U << 4)) /* Last redistributor in this region. */
            break;
        offset += typer & 2U ? 0x40000 : 0x20000;
    }
    return 0;
}

static void set_irq(uint32_t irq, unsigned offset) {
    uintptr_t base = irq < 32U ? GICR_BASE + 0x10000 : GICD_BASE;
    *(volatile uint32_t *)(base + offset + irq / 32U * 4) = 1U << (irq % 32U);
    arch_mb();
}

static void enable(uint32_t irq) {
    set_irq(irq, 0x100);
}

static void disable(uint32_t irq) {
    set_irq(irq, 0x180);
}

static void eoi(uint32_t irq) {
    __asm__ __volatile__("msr icc_eoir1_el1, %0" :: "r"((uint64_t)irq) : "memory");
}

/* Trap entry owns initialization and IAR acknowledgement. */
const irqchip_ops_t aarch64_gicv3_ops = {
    .enable_irq = enable,
    .disable_irq = disable,
    .eoi = eoi,
};

#endif
