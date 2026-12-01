#include "core/arch.h"
#include "core/smp.h"
#include "gicv3_device.h"

#ifdef CONFIG_AARCH64_GICV3

/* GICR_TYPER contains the MPIDR affinities without the reserved byte.
 * aarch64_gicv3_ops lives in kernel/arch/aarch64/trap/irqchip.c so runtime
 * ACPI MADT bases and SPI/PPI setup are shared by every GICv3 board. */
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

#endif
