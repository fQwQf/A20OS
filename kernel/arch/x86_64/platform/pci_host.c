#ifdef CONFIG_X86_64

#include "cpu.h"
#include "drivers/bus/pci_hal.h"
#include "platform.h"
#include "core/lock.h"
#include "core/errno.h"
extern void *arch_device_map_mmio(uint64_t, size_t, uint32_t);
static spinlock_t pci_config_lock = SPINLOCK_INIT;

#define PCI_CFG_ADDRESS_PORT 0x0CF8
#define PCI_CFG_DATA_PORT    0x0CFC

static uintptr_t pci_ecam_base = PCI_ECAM_BASE;
static int pci_legacy_only;

#define PCI_HOST_MAX_SEGMENTS 16
struct pci_host_segment {
    uint16_t segment;
    uintptr_t ecam_base;
    bool used;
};
static struct pci_host_segment pci_segments[PCI_HOST_MAX_SEGMENTS];

static struct pci_host_segment *pci_segment_find(uint16_t segment)
{
    for (unsigned i = 0; i < PCI_HOST_MAX_SEGMENTS; i++)
        if (pci_segments[i].used && pci_segments[i].segment == segment)
            return &pci_segments[i];
    return NULL;
}

void arch_pci_segment_init(uint16_t segment, uintptr_t ecam_base)
{
    if (!ecam_base || ecam_base < PAGE_OFFSET)
        return;
    struct pci_host_segment *entry = pci_segment_find(segment);
    if (!entry) {
        for (unsigned i = 0; i < PCI_HOST_MAX_SEGMENTS; i++)
            if (!pci_segments[i].used) {
                entry = &pci_segments[i];
                entry->used = true;
                entry->segment = segment;
                break;
            }
    }
    if (entry)
        entry->ecam_base = ecam_base;
}

bool arch_pci_segment_supported(uint16_t segment)
{
    if (segment == 0 && !pci_legacy_only)
        return true;
    return pci_segment_find(segment) != NULL;
}

void arch_pci_host_init(uintptr_t ecam_base) {
    pci_ecam_base = ecam_base;
    pci_legacy_only = !ecam_base || ecam_base < PAGE_OFFSET ||
        !arch_device_map_mmio(ecam_base - PAGE_OFFSET, 4096, 0);
    struct pci_host_segment *segment0 = pci_segment_find(0);
    if (pci_legacy_only) {
        if (segment0)
            segment0->used = false;
    } else if (segment0) {
        segment0->ecam_base = ecam_base;
    }
}

/* Machines predating PCIe have no ECAM window at all, and the 0xCF8/0xCFC
 * indirection pair is the only way in.  Deciding which one this is means asking
 * the window for something only a real ECAM can answer.
 *
 * The test is the host bridge at 00:00.0, not the base address itself.  A
 * machine with no ECAM does not read back as one fixed wrong value: QEMU's
 * i440fx leaves the address unmapped, so the first dword reads 0x00000000,
 * while a machine that decodes the range but has no host bridge there reads
 * 0xffffffff.  Either way it is not a vendor id, and both have to be rejected
 * -- checking only for all-ones is what let an i440fx boot enumerate 129
 * phantom devices at bus fe with id=0000:0000 and then fail much later with
 * "no init program found", pointing at nothing.
 *
 * A real host bridge always has a vendor id, and no machine has one at 00:00.0,
 * so a nonzero, non-all-ones vendor id means the window is live. */
static int ecam_absent(void) {
    if (pci_legacy_only)
        return 1;
    uint32_t id = *(volatile uint32_t *)pci_ecam_base;
    if (id == 0x00000000U || id == 0xffffffffU) {
        pci_legacy_only = 1;
        return 1;
    }
    return 0;
}

/* Serialize CF8 selection with the exact-width CFC transaction. Width must
 * not be emulated using read/modify/write (PCI status bits may be W1C). */
int x86_pci_legacy_access(int bus, int dev, int func, unsigned reg,
                          unsigned width, int write, uint32_t *value) {
    if (!value || bus < 0 || bus > 255 || dev < 0 || dev > 31 || func < 0 || func > 7 ||
        (width != 1 && width != 2 && width != 4) || reg >= 256 ||
        width > 256 - reg || (reg & (width - 1))) return -EINVAL;
    uint64_t saved = spin_lock_irqsave(&pci_config_lock);
    outl(PCI_CFG_ADDRESS_PORT, 0x80000000U | ((uint32_t)bus << 16) |
         ((uint32_t)dev << 11) | ((uint32_t)func << 8) | (reg & 0xfc));
    uint16_t port = PCI_CFG_DATA_PORT + (reg & 3);
    if (write) {
        if (width == 1) outb(port, (uint8_t)*value);
        else if (width == 2) outw(port, (uint16_t)*value);
        else outl(port, *value);
    } else {
        if (width == 1) *value = inb(port);
        else if (width == 2) *value = inw(port);
        else *value = inl(port);
    }
    spin_unlock_irqrestore(&pci_config_lock, saved);
    return 0;
}

static uint32_t pci_cfg_read32(int bus, int dev, int func, uint32_t reg) {
    if (!ecam_absent()) {
        uintptr_t addr = pci_ecam_base
            | ((uint32_t)bus << 20)
            | ((uint32_t)dev << 15)
            | ((uint32_t)func << 12)
            | (reg & 0xFFC);
        return *(volatile uint32_t *)addr;
    }
    uint32_t value = 0xffffffffU;
    (void)x86_pci_legacy_access(bus, dev, func, reg, 4, 0, &value);
    return value;
}

static void pci_cfg_write32(int bus, int dev, int func, uint32_t reg,
                            uint32_t val) {
    if (!ecam_absent()) {
        uintptr_t addr = pci_ecam_base
            | ((uint32_t)bus << 20)
            | ((uint32_t)dev << 15)
            | ((uint32_t)func << 12)
            | (reg & 0xFFC);
        *(volatile uint32_t *)addr = val;
        return;
    }
    (void)x86_pci_legacy_access(bus, dev, func, reg, 4, 1, &val);
}

uint32_t arch_pci_config_read32_segment(uint16_t segment, int bus, int dev,
                                        int func, uint32_t reg)
{
    if (!segment)
        return arch_pci_config_read32(bus, dev, func, reg);
    struct pci_host_segment *entry = pci_segment_find(segment);
    if (!entry || entry->ecam_base < PAGE_OFFSET)
        return 0xffffffffU;
    uintptr_t addr = entry->ecam_base
        | ((uint32_t)bus << 20)
        | ((uint32_t)dev << 15)
        | ((uint32_t)func << 12)
        | (reg & 0xFFC);
    return *(volatile uint32_t *)addr;
}

void arch_pci_config_write32_segment(uint16_t segment, int bus, int dev,
                                     int func, uint32_t reg, uint32_t val)
{
    if (!segment) {
        arch_pci_config_write32(bus, dev, func, reg, val);
        return;
    }
    struct pci_host_segment *entry = pci_segment_find(segment);
    if (!entry || entry->ecam_base < PAGE_OFFSET)
        return;
    uintptr_t addr = entry->ecam_base
        | ((uint32_t)bus << 20)
        | ((uint32_t)dev << 15)
        | ((uint32_t)func << 12)
        | (reg & 0xFFC);
    *(volatile uint32_t *)addr = val;
}

uint32_t arch_pci_config_read32(int bus, int dev, int func, uint32_t reg) {
    return pci_cfg_read32(bus, dev, func, reg);
}

void arch_pci_config_write32(int bus, int dev, int func, uint32_t reg, uint32_t val) {
    pci_cfg_write32(bus, dev, func, reg, val);
}

uintptr_t arch_pci_bar_to_resource(uint64_t bar_addr) {
    return (uintptr_t)arch_device_map_mmio(bar_addr, 1, 0);
}

/* Return the MMIO aperture of the deepest PCI-to-PCI bridge that contains
 * @bus.  Firmware normally programs these windows; if it did not, or the
 * window is outside the host aperture, pci_bus falls back to the host window.
 * Only segment 0 is covered here; a segment-aware bridge allocator would need
 * the same table as the ECAM path. */
int arch_pci_mmio_window_for_bus(int bus, uint64_t *base, uint64_t *length)
{
    uint64_t host_base = 0, host_length = 0;
    if (arch_pci_mmio_window(&host_base, &host_length) < 0 ||
        !host_length)
        return -EOPNOTSUPP;
    uint64_t best_base = 0, best_length = 0;
    int best_secondary = -1;
    for (int b = 0; b < 256; b++) {
        for (int dev = 0; dev < 32; dev++) {
            for (int func = 0; func < 8; func++) {
                uint32_t id = pci_cfg_read32(b, dev, func, 0);
                if (id == 0xffffffffU || id == 0)
                    continue;
                uint32_t header = pci_cfg_read32(b, dev, func, 0x0c);
                if (((header >> 16) & 0x7fU) != 1U)
                    continue;
                uint32_t buses = pci_cfg_read32(b, dev, func, 0x18);
                unsigned secondary = (buses >> 8) & 0xffU;
                unsigned subordinate = (buses >> 16) & 0xffU;
                if (secondary == 0 || subordinate < secondary ||
                    (unsigned)bus < secondary || (unsigned)bus > subordinate)
                    continue;
                if ((int)secondary <= best_secondary)
                    continue;
                uint64_t window_base = 0, window_end = 0;
                uint32_t pf_lo = pci_cfg_read32(b, dev, func, 0x24);
                uint32_t pf_lim = pci_cfg_read32(b, dev, func, 0x26);
                uint64_t pf_base = (uint64_t)(pf_lo & 0xfff0U);
                uint64_t pf_end = (uint64_t)(pf_lim & 0xfff0U) | 0xfffU;
                if (pf_lo & 0x1U) { /* 64-bit prefetchable window */
                    pf_base |= (uint64_t)pci_cfg_read32(b, dev, func, 0x28) << 32;
                    pf_end |= (uint64_t)pci_cfg_read32(b, dev, func, 0x2c) << 32;
                }
                if (pf_end >= pf_base && pf_base) {
                    window_base = pf_base;
                    window_end = pf_end;
                } else {
                    uint32_t mem_base = pci_cfg_read32(b, dev, func, 0x20);
                    uint32_t mem_lim = pci_cfg_read32(b, dev, func, 0x22);
                    uint64_t mb = (uint64_t)(mem_base & 0xfff0U);
                    uint64_t me = (uint64_t)(mem_lim & 0xfff0U) | 0xfffU;
                    if (!mb || me < mb)
                        continue;
                    window_base = mb;
                    window_end = me;
                }
                /* Do not hand out addresses the host aperture cannot reach. */
                if (window_base < host_base ||
                    window_end > host_base + host_length - 1U)
                    continue;
                best_base = window_base;
                best_length = window_end - window_base + 1U;
                best_secondary = (int)secondary;
            }
        }
    }
    if (!best_length || !base || !length)
        return arch_pci_mmio_window(base, length);
    *base = best_base;
    *length = best_length;
    return 0;
}

#endif

#include "core/errno.h"
extern void *arch_device_map_mmio(uint64_t, size_t, uint32_t);
int arch_pci_mmio_window(uint64_t *base, uint64_t *size) {
    if (!base || !size) return -EINVAL;
#ifdef CONFIG_BOARD_QEMU_VIRT_X86_64
    *base = 0xc0000000ULL; *size = 0x30000000ULL;
    return 0;
#else
    *base = 0; *size = 0;
    return -EOPNOTSUPP;
#endif
}
int arch_pci_bar_reachable(uint64_t base, uint64_t size) {
    if (!size || size > (uint64_t)(~(size_t)0)) return 0;
    return arch_device_map_mmio(base, (size_t)size, 0) != NULL;
}
