
#include "drivers/core/driver_core.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/pci_hal.h"
#include "firmware/devicetree.h"
#include "core/arch.h"
#include "core/bootargs.h"
#include "core/string.h"
#include "boot/context.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/timer.h"
#include "firmware.h"
#include "gicv2_device.h"
#include "mm/frame.h"
#include "mm/mm.h"

#if CONFIG_NR_CPUS > 8
#error "QEMU virt AArch64 SMP supports at most 8 CPUs with GICv2 SGI targets"
#endif

#define GICD_SGIR 0xF00U

static inline volatile uint32_t *aa64_gicd_reg32(uint32_t off) {
    return (volatile uint32_t *)(uintptr_t)(GICD_BASE + off);
}

static inline volatile uint32_t *aa64_gicc_reg32(uint32_t off) {
    return (volatile uint32_t *)(uintptr_t)(GICC_BASE + off);
}

static uint64_t aa64_timer_read_ticks(void) {
    return timer_get_ticks();
}

static uint64_t aa64_timer_ticks_per_sec(void) {
    return ARCH_TIMER_FREQ;
}

static const timer_ops_t aa64_generic_timer_ops = {
    .read_ticks = aa64_timer_read_ticks,
    .ticks_per_sec = aa64_timer_ticks_per_sec,
};

static unsigned aa64_smp_discover(smp_cpu_desc_t *cpus, unsigned capacity,
                                  uint64_t boot_mpidr) {
    if (boot_mpidr != 0)
        return 0;
    for (unsigned cpu = 0; cpu < capacity; cpu++) {
        cpus[cpu].hw_id = cpu;
        cpus[cpu].platform_cookie = 0;
    }
    return capacity;
}

static int aa64_smp_start(const smp_cpu_desc_t *cpu, uintptr_t entry_pa,
                          uintptr_t logical_context) {
    return (int)firmware_cpu_on(cpu->hw_id, entry_pa, logical_context);
}

static void aa64_smp_send_ipi(const smp_cpu_desc_t *cpu,
                              smp_ipi_reason_t reason) {
    (void)reason;
    arch_wmb();
    *aa64_gicd_reg32(GICD_SGIR) = (1U << (16 + cpu->hw_id)) | IRQ_S_SOFT;
}

static void aa64_smp_secondary_init(const smp_cpu_desc_t *cpu) {
    (void)cpu;
    *aa64_gicc_reg32(0x0000) = 0;
    *aa64_gicc_reg32(0x0004) = 0xFF;
    *aa64_gicc_reg32(0x0000) = 1;
}

static const smp_platform_ops_t aa64_smp_ops = {
    .discover = aa64_smp_discover,
    .start = aa64_smp_start,
    .send_ipi = aa64_smp_send_ipi,
    .secondary_init = aa64_smp_secondary_init,
};

static void aa64_early_init(void) {
}

/* QEMU -kernel hands the DTB in x0 (Linux boot protocol); entry.S stashes it
 * in aarch64_boot_dtb.  Prefer /chosen/bootargs from the DTB; fall back to
 * the deterministic slirp defaults when the FDT carries no command line. */
extern uint64_t aarch64_boot_dtb;

const char *arch_bootargs_get(void) {
    static char buf[1024];
    static int ready;

    if (!ready) {
        buf[0] = '\0';
        const boot_context_t *b = boot_context_get();
        if (b && b->command_line && strlen(b->command_line) < sizeof(buf))
            memcpy(buf, b->command_line, strlen(b->command_line) + 1);
        ready = 1;
    }
    if (buf[0])
        return buf;
    return "a20.ip=10.0.2.15 a20.netmask=255.255.255.0 "
           "a20.gateway=10.0.2.2 a20.dns=10.0.2.3 "
           "a20.hostname=a20os-qemu";
}

static void aa64_poweroff(void) {
    sbi_shutdown();
}

static void aa64_reboot(void) {
    sbi_reboot();
}

extern void virtio_mmio_enumerate(uintptr_t base, int max_slots, int irq_base);

static void aa64_enumerate_devices(void) {
    /* The DT encodes SPI numbers relative to INTID 32. request_irq() and
     * GICD registers use the full INTID, so SPI 16 is interrupt 48. */
    virtio_mmio_enumerate((VIRTIO_BASE - PAGE_OFFSET), 8, 32 + 16);
}

extern void *arch_device_map_mmio(uint64_t pa, size_t length, uint32_t flags);

/* Map a high-PA (>= 4 GiB) PCIe ECAM window into the shared boot_pgdir[1]
 * direct map as Device-nGnRnE 2 MiB blocks so QEMU virt's default highmem
 * ECAM (0x40_1000_0000) is reachable through arch_device_map_mmio(). */
static int aa64_map_pci_ecam(uint64_t pa, uint64_t size)
{
    if (!size)
        return -EINVAL;
    if (arch_device_map_mmio(pa, (size_t)size, 0))
        return 0;
#ifdef CONFIG_NOMMU
    return -ERANGE;
#else
    if (pa >= (uint64_t)PAGE_OFFSET || size > (uint64_t)PAGE_OFFSET - pa)
        return -ERANGE;
    if ((pa & (PMD_SIZE - 1ULL)) || (size & (PMD_SIZE - 1ULL)))
        return -EINVAL;
    uint64_t *l1 = arch_pte_to_ptr(boot_pgdir[1]);
    if (!l1)
        return -ENODEV;

    uint64_t end = pa + size;
    for (uint64_t cur = pa; cur < end; cur += PMD_SIZE) {
        unsigned l1_idx = (unsigned)(cur >> 30);
        uint64_t *l2;
        if (!l1[l1_idx]) {
            l2 = frame_alloc();
            if (!l2)
                return -ENOMEM;
            memset(l2, 0, PAGE_SIZE);
            arch_wmb();
            l1[l1_idx] = arch_pte_from_pa(va_to_pa(l2)) | PTE_DIR;
        } else if ((l1[l1_idx] & 0x3UL) == 0x3UL) {
            l2 = arch_pte_to_ptr(l1[l1_idx]);
        } else {
            return -EBUSY;
        }
        unsigned l2_idx = arch_pt_vpn(cur, 1);
        if (l2[l2_idx])
            return -EBUSY;
        l2[l2_idx] = arch_pte_block(cur, PTE_R | PTE_W | PTE_LEAF);
    }
    arch_wmb();
    arch_tlb_flush();
    return 0;
#endif
}

/* QEMU virt PCIe root INTx swizzling from the FDT interrupt-map:
 * (dev + pin - 1) % 4 maps to GIC SPI 3..6 (INTID 35..38). */
int arch_pci_intx_irq(int bus, int dev, int func, int pin)
{
    (void)bus;
    (void)func;
    if (pin < 1 || pin > 4)
        return -1;
    return 32 + 3 + ((dev + pin - 1) & 3);
}

static void aa64_enumerate_pci_fallback(void)
{
    /* When QEMU boots an ELF kernel directly (without Linux-Image FDT
     * handoff), qemu-virt still exposes its GPEX PCIe ECAM at 0x40_1000_0000
     * (default highmem=on) or 0x3f00_0000 (highmem=off), with 32-bit MMIO
     * aperture 0x1000_0000..0x3efe_ffff. Probe the root bridge vendor/device
     * (1b36:0008) before publishing the bus. */
    static const struct {
        uint64_t ecam_base;
        uint64_t ecam_size;
    } candidates[] = {
        { 0x4010000000ULL, 0x10000000ULL },
        { 0x3f000000ULL,   0x01000000ULL },
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (aa64_map_pci_ecam(candidates[i].ecam_base, candidates[i].ecam_size) < 0)
            continue;
        volatile uint32_t *id = (volatile uint32_t *)arch_device_map_mmio(
            candidates[i].ecam_base, 4, 0);
        /* Root bridge vendor=0x1b36 (Red Hat/QEMU), device=0x0008 (GPEX). */
        if (!id || *id != 0x00081b36U)
            continue;
        if (!pci_mmio_aperture_register(0, 0x10000000ULL, 0x2eff0000ULL))
            pci_enumerate(PAGE_OFFSET + candidates[i].ecam_base, 0, 1);
        return;
    }
}

static void aa64_enumerate_pci(void)
{
    const boot_context_t *boot = boot_context_get();
    fw_dt_t tree;
    fw_node_t root, child, previous;
    if (!boot || !boot->fdt_available) {
        aa64_enumerate_pci_fallback();
        return;
    }
    if (fw_dt_init(&tree, boot->fdt, boot->fdt_available) ||
        fw_dt_root(&tree, &root))
        return;

    const fw_node_t *cursor = NULL;
    while (!fw_node_next_child(&root, cursor, &child)) {
        previous = child;
        cursor = &previous;
        if (fw_node_match_id(&child, "pci-host-ecam-generic") != 1 ||
            fw_node_available(&child) != 1)
            continue;

        fw_resource_t ecam;
        fw_property_t ranges;
        uint32_t buses[2];
        const uint64_t bus_size = 1ULL << 20;
        if (fw_node_resource(&child, 0, &ecam) || ecam.type != FW_RESOURCE_MEMORY ||
            fw_node_read_u32_array(&child, "bus-range", buses, 2) ||
            buses[0] != 0 || buses[1] > 255 || ecam.size < (buses[1] + 1) * bus_size ||
            fw_node_property(&child, "ranges", &ranges) || ranges.size % 28)
            return;

        if (aa64_map_pci_ecam(ecam.address, ecam.size) < 0)
            return;

        /* The virt PCI root describes three child, two parent and two size
         * cells. A non-prefetchable 32-bit identity range can host any BAR. */
        const uint8_t *cells = ranges.data;
        for (size_t off = 0; off < ranges.size; off += 28) {
            const uint8_t *range = cells + off;
            uint64_t address = fdt_u64(range + 12);
            uint64_t size = fdt_u64(range + 20);
            if ((fdt_u32(range) & 0x43000000) != 0x02000000 ||
                fdt_u64(range + 4) != address || address >= (1ULL << 32) ||
                size > (1ULL << 32) - address)
                continue;
            if (!pci_mmio_aperture_register(0, address, size))
                pci_enumerate(PAGE_OFFSET + ecam.address, 0, 1);
            return;
        }
    }
}

void board_configure_devices(void);
int board_user_mmio_allowed(uint64_t physical, uint64_t size);
int board_user_mmio_owned(uint64_t physical);
int board_user_mmio_present(uint64_t physical);
int board_user_mmio_index(uint64_t physical);

static const board_config_t qemu_virt_aa64 = {
    .configure_devices = board_configure_devices,
    .user_mmio_allowed = board_user_mmio_allowed,
    .user_mmio_owned = board_user_mmio_owned,
    .user_mmio_present = board_user_mmio_present,
    .user_mmio_index = board_user_mmio_index,
    .name = "qemu-virt-aa64",
    .ram_base = PHYS_MEMORY_BASE,
    .ram_end = PHYS_MEMORY_END,
    .irqchip = &aarch64_gicv2_ops,
    .timer = &aa64_generic_timer_ops,
    .smp = &aa64_smp_ops,
    .early_init = aa64_early_init,
    .poweroff = aa64_poweroff,
    .reboot = aa64_reboot,
    .enumerate_buses = aa64_enumerate_pci,
    .enumerate_devices = aa64_enumerate_devices,
};

const board_config_t *const current_board = &qemu_virt_aa64;
