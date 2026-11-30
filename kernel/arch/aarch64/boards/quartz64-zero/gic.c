#include "core/arch.h"
#include "core/panic.h"
#include "gicv3_device.h"

/* Select by GICR_TYPER affinity, never assume firmware frame ordering. */
uint64_t quartz64_zero_gicr_base(void) {
    static uint64_t selected;
    if (!selected)
        selected = aarch64_gicv3_find_redistributor(PAGE_OFFSET + 0xfd460000UL,
                                                   0x80000);
    if (!selected)
        panic("Quartz64-Zero: boot CPU has no GIC redistributor");
    return selected;
}
