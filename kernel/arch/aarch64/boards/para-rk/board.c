/* SPDX-License-Identifier: Apache-2.0
 *
 * Para Rockchip Direct-FIT Board (RK3572 Para Card / Para Box & RK3588 Para Book Lite).
 *
 * Boots directly from 16 MB QSPI NOR `a20os_parainstaller_fit` via U-Boot v2025.10
 * `booti` with Retained-Handoff clocks/PHYs, PSCI SMC SMP, GICv3, and `para`
 * machine_profile device enumeration.
 */
#include "boot/context.h"
#include "core/arch.h"
#include "core/panic.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/timer.h"
#include "drivers/core/driver_core.h"
#include "drivers/platform/machine_profile.h"
#include "firmware.h"
#include "gicv3_device.h"

extern void aarch64_gicv3_send_reschedule(uint64_t mpidr);
extern void aarch64_boot_clean_page_tables(void);

uint64_t para_rk_gicr_base(void)
{
    static uint64_t base;
    if (!base)
        base = aarch64_gicv3_find_redistributor(PAGE_OFFSET + 0xfe680000UL,
                                                0x200000UL);
    if (!base)
        panic("Para-RK: boot CPU has no GICv3 redistributor");
    return base;
}

int arch_irq_line_is_level(uint32_t irq)
{
    return irq == UART0_IRQ;
}

static unsigned para_rk_smp_discover(smp_cpu_desc_t *cpus, unsigned capacity,
                                     uint64_t boot_mpidr)
{
    return machine_profile_smp_discover(cpus, capacity, boot_mpidr);
}

static int para_rk_smp_start(const smp_cpu_desc_t *cpu, uintptr_t entry_pa,
                             uintptr_t logical_id)
{
    if (logical_id == 1)
        aarch64_boot_clean_page_tables();
    return (int)firmware_cpu_on(cpu->hw_id, entry_pa, logical_id);
}

static void para_rk_smp_send_ipi(const smp_cpu_desc_t *cpu, smp_ipi_reason_t reason)
{
    (void)reason;
    aarch64_gicv3_send_reschedule(cpu->hw_id);
}

static int para_rk_remote_tlb_flush(uint32_t mask, uint64_t addr, uint64_t size)
{
    (void)addr;
    (void)size;
    if (mask)
        __asm__ __volatile__("dsb ishst\n\ttlbi vmalle1is\n\tdsb ish\n\tisb"
                             ::: "memory");
    return 0;
}

static const smp_platform_ops_t para_rk_smp_ops = {
    .discover         = para_rk_smp_discover,
    .start            = para_rk_smp_start,
    .send_ipi         = para_rk_smp_send_ipi,
    .remote_tlb_flush = para_rk_remote_tlb_flush,
};

static void para_rk_early_init(void)
{
    const boot_context_t *boot = boot_context_get();
    const fw_node_t *root = &boot->hardware_root;
    if (arch_smp_boot_hw_id() != 0)
        panic("Para-RK: firmware must boot hardware CPU0");
    if (!fw_node_valid(root))
        panic("Para-RK: missing FDT hardware root");

    int valid_soc = (root->ops->match_id(root, "rockchip,rk3572") == 1) ||
                    (root->ops->match_id(root, "rockchip,rk3588") == 1) ||
                    (root->ops->match_id(root, "para,card-rk3572") == 1) ||
                    (root->ops->match_id(root, "para,box-rk3572") == 1) ||
                    (root->ops->match_id(root, "para,book-lite-rk3588") == 1);
    if (!valid_soc)
        panic("Para-RK: FDT compatible must match Para RK3572/RK3588 hardware");

    extern char _end[];
    uint64_t image_end = (uintptr_t)_end - PAGE_OFFSET;
    uint64_t available = 0;
    size_t ranges = arch_ram_range_count();
    for (size_t i = 0; i < ranges; i++) {
        paddr_t start, end;
        if (arch_firmware_ram_range(i, &start, &end))
            panic("Para-RK: invalid firmware RAM range");
        if (end > image_end)
            available += end - (start > image_end ? start : image_end);
    }
    uint64_t counter_hz = aarch64_timer_freq();
    if (available < 16UL * 1024UL * 1024UL || !counter_hz)
        panic("Para-RK: insufficient usable RAM or missing architectural counter");

    (void)machine_profile_select();
    machine_profile_early_init();
    printf("[Para-RK] RAM ranges=%lu usable=%llu MiB counter=%lu Hz\n",
           (unsigned long)ranges,
           (unsigned long long)(available >> 20),
           (unsigned long)counter_hz);
}

const char *arch_bootargs_get(void)
{
    return boot_context_get()->command_line;
}

static const timer_ops_t para_rk_timer = {
    .read_ticks    = timer_get_ticks,
    .ticks_per_sec = aarch64_timer_freq,
};

static const board_config_t para_rk_board = {
    .name              = "para-rk",
    .ram_base          = PHYS_MEMORY_BASE,
    .ram_end           = PHYS_MEMORY_END,
    .irqchip           = &aarch64_gicv3_ops,
    .timer             = &para_rk_timer,
    .smp               = &para_rk_smp_ops,
    .early_init        = para_rk_early_init,
    .configure_devices = machine_profile_enumerate_devices,
    .prepare_scheduler = machine_profile_prepare_scheduler,
    .poweroff          = firmware_shutdown,
    .reboot            = firmware_reboot,
    .defer_network_init = 1,
};

const board_config_t *const current_board = &para_rk_board;
