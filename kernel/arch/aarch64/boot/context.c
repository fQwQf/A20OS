#include "core/arch.h"
#include "drivers/platform/machine_profile.h"
#include "boot_config.h"
#include "../../common/boot_context.h"
#ifdef CONFIG_ACPI
#include "firmware/acpi.h"
#endif

extern uint64_t aarch64_boot_dtb;
#ifdef AARCH64_BOOT_UEFI
extern uint64_t aarch64_boot_acpi_rsdp;
extern uint64_t aarch64_boot_cmdline, aarch64_boot_uefi_handoff;
#include "uefi/handoff.h"
#include "mm/frame.h"
static a64_uefi_range_t uefi_ranges[PFA_MAX_RANGES];
static size_t uefi_range_count;
size_t aarch64_uefi_ram_range_count(void) {
    return uefi_range_count;
}
int aarch64_uefi_ram_range(size_t index, uint64_t *base, uint64_t *end) {
    if (index >= uefi_range_count || !base || !end)
        return -EINVAL;
    *base = uefi_ranges[index].base;
    *end = *base + uefi_ranges[index].size;
    return 0;
}
#endif
#if defined(A64_UEFI_SURFACE) && defined(CONFIG_RAMFS_DISTRO)
#include "core/defs.h"
#include "core/stdio.h"
#define HIGH_RAM_SLOTS ((SURFACE_HIGH_RAM_END - SURFACE_HIGH_RAM_BASE) >> 30)
static uint64_t extra_l2[1 + HIGH_RAM_SLOTS][512] __attribute__((aligned(4096)));
static uint64_t extra_l3[PFA_MAX_RANGES * 2][512] __attribute__((aligned(4096)));

/* Leave EFI holes unmapped, and fill empty entries around the GOP mapping. */
static void map_surface_extra_ram(void)
{
    uint64_t *l1 = arch_pte_to_ptr(boot_pgdir[1]);
    const unsigned first = SURFACE_HIGH_RAM_BASE >> 30;
    const uint64_t flags = PTE_R | PTE_W | PTE_MAT1 | PTE_LEAF;
    unsigned edges = 0;
    uint64_t high_bytes = 0, low_bytes = 0;
    for (size_t i = 0; i < uefi_range_count; i++) {
        uint64_t pa = uefi_ranges[i].base;
        uint64_t end = pa + uefi_ranges[i].size;
        if (end <= A64_UEFI_RAM_END)
            continue;
        if (pa < A64_UEFI_RAM_END)
            pa = A64_UEFI_RAM_END;
        if (end > SURFACE_HIGH_RAM_BASE)
            high_bytes += end - (pa > SURFACE_HIGH_RAM_BASE ? pa : SURFACE_HIGH_RAM_BASE);
        if (pa < SURFACE_HIGH_RAM_BASE)
            low_bytes += (end < SURFACE_HIGH_RAM_BASE ? end : SURFACE_HIGH_RAM_BASE) - pa;
        while (pa < end) {
            unsigned slot = pa >> 30;
            unsigned table = slot < first ? 0 : 1 + slot - first;
            if (table >= ARRAY_SIZE(extra_l2))
                panic("boot: Surface RAM out of range");
            if (!l1[slot])
                l1[slot] = arch_pte_from_pa((uintptr_t)extra_l2[table] - PAGE_OFFSET) | PTE_DIR;
            if ((l1[slot] & 3) != 3)
                panic("boot: overlapping Surface RAM region");
            uint64_t *l2 = arch_pte_to_ptr(l1[slot]);
            uint64_t *pmd = &l2[arch_pt_vpn(pa, 1)];
            uint64_t boundary = (pa & ~(PMD_SIZE - 1ULL)) + PMD_SIZE;
            if (!*pmd && !(pa & (PMD_SIZE - 1)) && end >= boundary) {
                *pmd = arch_pte_block(pa, flags);
                pa = boundary;
                continue;
            }
            uint64_t *pt;
            if (!*pmd) {
                if (edges == ARRAY_SIZE(extra_l3))
                    panic("boot: excessive Surface high RAM fragments");
                pt = extra_l3[edges++];
                *pmd = arch_pte_from_pa((uintptr_t)pt - PAGE_OFFSET) | PTE_DIR;
            } else if ((*pmd & 3) == 3) {
                pt = arch_pte_to_ptr(*pmd);
            } else {
                panic("boot: overlapping Surface RAM block");
            }
            for (; pa < end && pa < boundary; pa += PAGE_SIZE) {
                uint64_t *leaf = &pt[arch_pt_vpn(pa, 0)];
                if (*leaf)
                    panic("boot: overlapping Surface RAM page");
                *leaf = arch_pte_leaf(pa, flags);
            }
        }
    }
    arch_tlb_flush();
    printf("[SURFACE] EFI high RAM: %lu MiB; additional low RAM: %lu MiB\n",
           (unsigned long)(high_bytes >> 20), (unsigned long)(low_bytes >> 20));
}
#endif

#if defined(A64_UEFI_SURFACE) || defined(CONFIG_BOARD_VIRTUALBOX_AARCH64)
static int reserve_uefi_range(uint64_t physical, size_t bytes) {
    extern char _start[], _end[];
    uint64_t start = (uintptr_t)_start - PAGE_OFFSET,
             end = (uintptr_t)_end - PAGE_OFFSET;
    if (bytes > UINT64_MAX - physical ||
        (physical < end && start < physical + bytes))
        return -EINVAL;
    return a64_uefi_reserve_range(uefi_ranges, &uefi_range_count,
                                  PFA_MAX_RANGES, physical, bytes);
}
#endif
#ifdef CONFIG_BOARD_VIRTUALBOX_AARCH64
static int reserve_acpi(void *opaque, uint64_t physical, size_t bytes) {
    (void)opaque;
    return reserve_uefi_range(physical, bytes);
}
#endif
void arch_boot_context_init(void) {
    boot_context_t context = {.protocol = BOOT_PROTOCOL_STATIC};
#ifdef AARCH64_BOOT_UEFI
    context.protocol = BOOT_PROTOCOL_UEFI;
    context.acpi_rsdp = aarch64_boot_acpi_rsdp;
    uint64_t physical = aarch64_boot_uefi_handoff;
    if (!physical || physical < A64_UEFI_RAM_BASE ||
        physical > A64_UEFI_RAM_END - A64_UEFI_HANDOFF_BYTES)
        panic("boot: incompatible AArch64 UEFI loader; rebuild BOOTAA64.EFI");
    const a64_uefi_handoff_t *handoff =
        (const void *)(uintptr_t)(physical + PAGE_OFFSET);
    extern char _start[], _end[];
    uint64_t ram_end = A64_UEFI_RAM_END;
#if defined(A64_UEFI_SURFACE) && defined(CONFIG_RAMFS_DISTRO)
    ram_end = SURFACE_HIGH_RAM_END;
#endif
    if (a64_uefi_memory_ranges(handoff, A64_UEFI_HANDOFF_BYTES, physical,
                               A64_UEFI_RAM_BASE, ram_end,
                               (uintptr_t)_start - PAGE_OFFSET,
                               (uintptr_t)_end - PAGE_OFFSET, uefi_ranges,
                               PFA_MAX_RANGES, &uefi_range_count))
        panic("boot: invalid AArch64 UEFI memory handoff");
    if (handoff->cmdline_physical != aarch64_boot_cmdline)
        panic("boot: inconsistent AArch64 UEFI command line");
    context.command_line =
        handoff->cmdline_physical
            ? (const char *)(uintptr_t)(handoff->cmdline_physical + PAGE_OFFSET)
            : NULL;
#ifdef A64_UEFI_SURFACE
    if (reserve_uefi_range(SURFACE_AOP_CMD_DB_BASE, SURFACE_AOP_CMD_DB_SIZE))
        panic("boot: cannot reserve Surface AOP command database");
#ifdef CONFIG_RAMFS_DISTRO
    if (SURFACE_LOW_RAM_END < SURFACE_HIGH_RAM_BASE &&
        reserve_uefi_range(SURFACE_LOW_RAM_END, SURFACE_HIGH_RAM_BASE - SURFACE_LOW_RAM_END))
        panic("boot: cannot isolate Surface low and high RAM");
#endif
    machine_profile_firmware_devices(handoff);
    context.framebuffer = handoff->framebuffer;
    context.framebuffer_memory = BOOT_FRAMEBUFFER_FIRMWARE;
    if (boot_framebuffer_validate(&context.framebuffer) ||
        reserve_uefi_range(context.framebuffer.physical,
                           context.framebuffer.aperture_bytes) ||
        arch_boot_framebuffer_prepare(&context.framebuffer,
                                      &context.framebuffer_memory, 0, 0))
        panic("boot: invalid Surface GOP handoff");
#ifdef CONFIG_RAMFS_DISTRO
    map_surface_extra_ram();
#endif
#endif
#else
    uint64_t pa = aarch64_boot_dtb;
    if (pa) {
        context.protocol = BOOT_PROTOCOL_FDT;
        context.fdt_available =
            arch_boot_mapped_span(pa, PHYS_MEMORY_BASE, PHYS_MEMORY_END);
        context.fdt_physical = pa;
        context.fdt = (const void *)(uintptr_t)(pa + PAGE_OFFSET);
    }
#endif
    arch_boot_publish(&context);
#ifdef CONFIG_BOARD_VIRTUALBOX_AARCH64
    const acpi_context_t *acpi = arch_acpi_context();
    if (!acpi || acpi_reserve_tables(acpi, reserve_acpi, NULL))
        panic("boot: cannot preserve complete UEFI ACPI tables");
#endif
}

#ifdef CONFIG_ACPI
#include "firmware/acpi.h"
/* The UEFI boot map has one 1-GiB Normal-memory L1 block starting at
 * PHYS_MEMORY_BASE.  ACPI tables handed over by firmware live in that RAM, so
 * they are reachable through the same PAGE_OFFSET alias without a second
 * mapping.  Device windows are deliberately not accepted here: table readers
 * use unaligned byte accesses that are unsafe on Device memory. */
static bool boot_linear_ram(uint64_t pa, size_t length) {
    const uint64_t window = 1ULL << 30;
    uint64_t offset = pa - (uint64_t)PHYS_MEMORY_BASE;
    return length && pa + length >= pa && offset < window &&
           length <= window - offset;
}

static const void *boot_acpi_map(void *opaque, uint64_t pa, size_t length) {
    (void)opaque;
    if (boot_linear_ram(pa, length))
        return (const void *)(uintptr_t)(PAGE_OFFSET + pa);
#ifdef CONFIG_BOARD_VIRTUALBOX_AARCH64
    if (pa < 0x48000000ULL && pa + length <= 0x48000000ULL)
        return (const void *)(uintptr_t)(PAGE_OFFSET + pa);
#endif
    return NULL;
}
extern void *arch_device_map_mmio(uint64_t, size_t, uint32_t);
static const void *boot_acpi_map_region(void *opaque, uint64_t pa,
                                        size_t length) {
    (void)opaque;
    if (boot_linear_ram(pa, length))
        return (const void *)(uintptr_t)(PAGE_OFFSET + pa);
    return arch_device_map_mmio(pa, length, 0);
}
static void boot_acpi_unmap(void *opaque, const void *mapped, size_t length) {
    (void)opaque;
    (void)mapped;
    (void)length;
}
const acpi_context_t *arch_acpi_context(void) {
    static acpi_context_t acpi;
    static int initialized;
    if (!boot_context_get()->acpi_rsdp)
        return NULL;
    if (!initialized) {
        const acpi_mapper_t mapper = {.map = boot_acpi_map,
                                      .unmap = boot_acpi_unmap,
                                      .map_region = boot_acpi_map_region};
        if (acpi_context_open(&acpi, &mapper, boot_context_get()->acpi_rsdp) !=
            ACPI_OK)
            panic("boot: malformed or unmapped ACPI root");
        initialized = 1;
    }
    return &acpi;
}
#endif
