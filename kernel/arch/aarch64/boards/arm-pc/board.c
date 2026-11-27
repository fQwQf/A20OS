#include "machine.h"
#include "drivers/core/driver_core.h"
#include "boot/context.h"
#include "core/arch.h"
#include "core/bootargs.h"
#include "core/klog.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/timer.h"
#include "firmware.h"
#include "smp_boot.h"

static const timer_ops_t arm_pc_timer = {
    .read_ticks = timer_get_ticks,
    .ticks_per_sec = aarch64_timer_freq,
};

const char *arch_bootargs_get(void) {
    return boot_context_get()->command_line;
}

int arch_cpuinfo_fields(char *buf, size_t size)
{
    uint64_t midr;
    __asm__ __volatile__("mrs %0, midr_el1" : "=r"(midr));
    unsigned implementer = (midr >> 24) & 0xffU;
    unsigned part = (midr >> 4) & 0xfffU;
    const char *model = implementer == 0x51 && part == 1 ? "Qualcomm Oryon" : "AArch64";
    return snprintf(buf, size, "model name\t: %s\nCPU architecture: 8\n"
                    "CPU implementer\t: 0x%02x\nCPU part\t: 0x%03x\n",
                    model, implementer, part);
}

static int arm_pc_smp_start(const smp_cpu_desc_t *cpu, uintptr_t entry_pa,
                             uintptr_t logical_id)
{
    if (logical_id == 1)
        aarch64_boot_clean_page_tables();
    return (int)firmware_cpu_on(cpu->hw_id, entry_pa, logical_id);
}

static void arm_pc_send_ipi(const smp_cpu_desc_t *cpu, smp_ipi_reason_t reason)
{
    (void)reason;
    aarch64_gicv3_send_reschedule(cpu->hw_id);
}

static int arm_pc_remote_tlb_flush(uint32_t mask, uint64_t addr, uint64_t size)
{
    (void)addr;
    (void)size;
    if (mask)
        __asm__ __volatile__("dsb ishst\n\ttlbi vmalle1is\n\tdsb ish\n\tisb" ::: "memory");
    return 0;
}

static const smp_platform_ops_t arm_pc_smp = {
    .discover = arm_pc_machine_smp_discover,
    .start = arm_pc_smp_start,
    .send_ipi = arm_pc_send_ipi,
    .remote_tlb_flush = arm_pc_remote_tlb_flush,
};

extern const irqchip_ops_t aarch64_gicv3_ops;
static const board_config_t arm_pc = {
    .name = "arm-pc",
    .ram_base = PHYS_MEMORY_BASE,
    .ram_end = PHYS_MEMORY_END,
    .irqchip = &aarch64_gicv3_ops,
    .timer = &arm_pc_timer,
    .smp = &arm_pc_smp,
    .early_init = arm_pc_machine_early_init,
    .poweroff = firmware_shutdown,
    .reboot = firmware_reboot,
    .enumerate_devices = arm_pc_machine_enumerate_devices,
    .prepare_scheduler = arm_pc_machine_prepare_scheduler,
};

const board_config_t *const current_board = &arm_pc;
