/*
 * Generic AArch64 EFI platform.
 *
 * This board names no machine: memory comes from the UEFI handoff, GICv3
 * and PCIe ECAM come from ACPI (MADT/MCFG), and CPU bring-up uses PSCI.
 * A machine_profile selects optional machine layout/devices; machine-specific
 * clocks/peripherals belong to ordinary platform drivers.
 */
#include "core/arch.h"
#include "platform.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/platform/machine_profile.h"
#include "core/bootargs.h"
#include "core/klog.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/timer.h"
#include "boot/context.h"
#include "firmware.h"
#include "firmware/acpi.h"
#include "firmware/device.h"
#include "firmware/node.h"

extern const irqchip_ops_t aarch64_gicv3_ops;
extern void aarch64_gicv3_set_bases(uintptr_t gicd, uintptr_t gicr,
                                    uintptr_t size);
extern void aarch64_gicv3_send_reschedule(uint64_t mpidr);
extern void aarch64_boot_clean_page_tables(void);


static uint64_t efi_timer_read_ticks(void) { return timer_get_ticks(); }
static uint64_t efi_timer_ticks_per_sec(void) { return aarch64_timer_freq(); }
static const timer_ops_t efi_timer_ops = {
    .read_ticks = efi_timer_read_ticks,
    .ticks_per_sec = efi_timer_ticks_per_sec,
};

static int acpi_gicv3_bases(uintptr_t *gicd, uintptr_t *gicr, uintptr_t *size)
{
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return -1;
    acpi_table_t table;
    if (acpi_table_find(acpi, "APIC", 0, &table) != ACPI_OK)
        return -1;
    uint64_t gd = 0, gr = 0, gr_size = 0;
    for (size_t off = 44; off + 2 <= table.length;) {
        uint8_t type = table.data[off];
        uint8_t length = table.data[off + 1];
        if (length < 2 || off + length > table.length)
            break;
        if (type == 0x0C && length >= 24) {
            acpi_table_read(&table, off + 8, 8, &gd);
        } else if (type == 0x0E && length >= 16) {
            uint64_t base = 0, range = 0;
            acpi_table_read(&table, off + 4, 8, &base);
            acpi_table_read(&table, off + 12, 4, &range);
            gr = base;
            gr_size = range;
        }
        off += length;
    }
    acpi_table_release(acpi, &table);
    if (!gd || !gr)
        return -1;
    *gicd = (uintptr_t)(gd + PAGE_OFFSET);
    *gicr = (uintptr_t)(gr + PAGE_OFFSET);
    *size = (uintptr_t)gr_size;
    return 0;
}

static unsigned efi_smp_discover(smp_cpu_desc_t *cpus, unsigned capacity,
                                 uint64_t boot_mpidr)
{
    const struct machine_profile *profile = machine_profile_active();
    if (profile && profile->smp_discover)
        return profile->smp_discover(cpus, capacity, boot_mpidr);
    const acpi_context_t *acpi = arch_acpi_context();
    unsigned count = 0;
    if (acpi && capacity) {
        acpi_table_t table;
        if (acpi_table_find(acpi, "APIC", 0, &table) == ACPI_OK) {
            for (size_t off = 44; off + 2 <= table.length && count < capacity;) {
                uint8_t type = table.data[off];
                uint8_t length = table.data[off + 1];
                if (length < 2 || off + length > table.length)
                    break;
                if (type == 0x0B && length >= 76) {
                    uint64_t flags = 0, mpidr = 0;
                    acpi_table_read(&table, off + 12, 4, &flags);
                    acpi_table_read(&table, off + 68, 8, &mpidr);
                    if ((flags & 1) && mpidr) {
                        cpus[count].hw_id = mpidr;
                        cpus[count].platform_cookie = mpidr;
                        count++;
                    }
                }
                off += length;
            }
            acpi_table_release(acpi, &table);
        }
    }
    if (!count) {
        cpus[0].hw_id = boot_mpidr;
        cpus[0].platform_cookie = boot_mpidr;
        return 1;
    }
    return count;
}

static int efi_smp_start(const smp_cpu_desc_t *cpu, uintptr_t entry_pa,
                         uintptr_t logical_id)
{
    if (logical_id == 1)
        aarch64_boot_clean_page_tables();
    return (int)firmware_cpu_on(cpu->hw_id, entry_pa, logical_id);
}

static void efi_smp_send_ipi(const smp_cpu_desc_t *cpu, smp_ipi_reason_t reason)
{
    (void)reason;
    aarch64_gicv3_send_reschedule(cpu->hw_id);
}

static int efi_remote_tlb_flush(uint32_t mask, uint64_t addr, uint64_t size)
{
    (void)addr;
    (void)size;
    if (mask)
        __asm__ __volatile__("dsb ishst\n\ttlbi vmalle1is\n\tdsb ish\n\tisb"
                             ::: "memory");
    return 0;
}

static const smp_platform_ops_t efi_smp_ops = {
    .discover = efi_smp_discover,
    .start = efi_smp_start,
    .send_ipi = efi_smp_send_ipi,
    .remote_tlb_flush = efi_remote_tlb_flush,
};

static void efi_early_init(void)
{
    (void)machine_profile_select();
    uintptr_t gicd, gicr, gicr_size;
    if (acpi_gicv3_bases(&gicd, &gicr, &gicr_size) == 0)
        aarch64_gicv3_set_bases(gicd, gicr, gicr_size);
    machine_profile_early_init();
}

static void efi_poweroff(void) { firmware_shutdown(); }
static void efi_reboot(void) { firmware_reboot(); }

static void efi_enumerate_devices(void)
{
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return;
    fw_node_t root;
    if (acpi_namespace_initialize(acpi, &root) == ACPI_OK)
        firmware_device_enumerate(&root);
}

extern int arm_smmu_v3_init(void);
extern void pci_enumerate_segment(uint16_t segment, uintptr_t ecam_base,
                                  int bus_start, int bus_end);

static void acpi_pci_enumerate_windows(void)
{
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi)
        return;
    acpi_table_t table;
    if (acpi_table_find(acpi, "MCFG", 0, &table) != ACPI_OK)
        return;
    size_t count = 0;
    if (acpi_mcfg_count(&table, &count) == ACPI_OK) {
        (void)acpi_pci_register_mmio_apertures();
        for (size_t i = 0; i < count; i++) {
            acpi_mcfg_entry_t entry;
            if (acpi_mcfg_get(&table, i, &entry) != ACPI_OK)
                continue;
            pci_enumerate_segment(entry.segment,
                                  (uintptr_t)(entry.base + PAGE_OFFSET),
                                  entry.start_bus, (int)entry.end_bus + 1);
        }
    }
    acpi_table_release(acpi, &table);
}

static void efi_enumerate_buses(void)
{
    /* A profile-less target uses ACPI IORT/MCFG.  A machine profile owns its
     * PCIe topology and IOMMU (Surface configures its roots through the WCN
     * and Apps SMMU drivers), so the generic probe must not claim those
     * requesters or enumerate firmware-owned links. */
    if (machine_profile_active())
        return;
    (void)arm_smmu_v3_init();
    acpi_pci_enumerate_windows();
}

const char *arch_bootargs_get(void)
{
    const boot_context_t *boot = boot_context_get();
    return boot && boot->command_line ? boot->command_line : "";
}

int arch_cpuinfo_fields(char *buf, size_t size)
{
    return snprintf(buf, size, "CPU architecture: 8\n");
}

static const board_config_t aarch64_efi = {
    .name = "aarch64-efi",
    /* RAM is described by the UEFI memory map in boot_context, not by a
     * compile-time board window.  ARM_PC_RAM_BASE/END remain only the loader
     * link/load agreement (see board_boot.h), never an allocator aperture. */
    .irqchip = &aarch64_gicv3_ops,
    .timer = &efi_timer_ops,
    .smp = &efi_smp_ops,
    .early_init = efi_early_init,
    .poweroff = efi_poweroff,
    .reboot = efi_reboot,
    .enumerate_devices = efi_enumerate_devices,
    .enumerate_buses = efi_enumerate_buses,
    .configure_devices = machine_profile_enumerate_devices,
    .prepare_scheduler = machine_profile_prepare_scheduler,
};

const board_config_t *const current_board = &aarch64_efi;
