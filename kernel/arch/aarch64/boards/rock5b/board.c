#include "boot/context.h"
#include "core/arch.h"
#include "core/panic.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/timer.h"
#include "drivers/core/driver_core.h"
#include "firmware.h"
#include "gicv3_device.h"

uint64_t rock5b_gicr_base(void) {
    static uint64_t base;
    if (!base)
        base = aarch64_gicv3_find_redistributor(PAGE_OFFSET + 0xfe680000UL,
                                               0x100000);
    if (!base)
        panic("ROCK 5B: boot CPU has no GIC redistributor");
    return base;
}

int arch_irq_line_is_level(uint32_t irq) {
    return irq == UART0_IRQ;
}

static void rock5b_early_init(void) {
    const boot_context_t *boot = boot_context_get();
    const fw_node_t *root = &boot->hardware_root;
    if (arch_smp_boot_hw_id() != 0)
        panic("ROCK 5B: firmware must boot hardware CPU0");
    if (!fw_node_valid(root) || root->ops->match_id(root, "radxa,rock-5b") != 1 ||
        root->ops->match_id(root, "rockchip,rk3588") != 1)
        panic("ROCK 5B: missing or mismatched firmware tree");

    /* The common AArch64 reader clips RAM to the mapped window and subtracts
     * firmware reservations and the DTB itself before passing ranges to PFA. */
    extern char _end[];
    uint64_t image_end = (uintptr_t)_end - PAGE_OFFSET;
    uint64_t available = 0;
    size_t ranges = arch_ram_range_count();
    for (size_t i = 0; i < ranges; i++) {
        paddr_t start, end;
        if (arch_firmware_ram_range(i, &start, &end))
            panic("ROCK 5B: invalid firmware RAM range");
        if (end > image_end)
            available += end - (start > image_end ? start : image_end);
    }
    uint64_t counter_hz = aarch64_timer_freq();
    if (available < 16 * 1024 * 1024 || !counter_hz)
        panic("ROCK 5B: insufficient usable RAM or missing counter frequency");
    printf("[ROCK 5B] allocator RAM=%lu ranges counter=%lu Hz (single CPU)\n",
           (unsigned long)ranges, (unsigned long)counter_hz);
}

const char *arch_bootargs_get(void) {
    return boot_context_get()->command_line;
}

static const timer_ops_t rock5b_timer = {
    .read_ticks = timer_get_ticks,
    .ticks_per_sec = aarch64_timer_freq,
};

static const board_config_t rock5b_board = {
    .name = "rock5b",
    .ram_base = PHYS_MEMORY_BASE,
    .ram_end = PHYS_MEMORY_END,
    .irqchip = &aarch64_gicv3_ops,
    .timer = &rock5b_timer,
    .early_init = rock5b_early_init,
    .poweroff = firmware_shutdown,
    .reboot = firmware_reboot,
    .defer_network_init = 1,
};

const board_config_t *const current_board = &rock5b_board;
