#include "drivers/bus/pci_hal.h"
#include "platform.h"
extern void *arch_device_map_mmio(uint64_t, size_t, uint32_t);
static uintptr_t pci_ecam_base;

#define PCI_HOST_MAX_SEGMENTS 16
struct pci_host_segment {
    uint16_t segment;
    uintptr_t ecam_base;
    bool used;
};
static struct pci_host_segment pci_segments[PCI_HOST_MAX_SEGMENTS];

static struct pci_host_segment *pci_segment_find(uint16_t segment) {
    for (unsigned i = 0; i < PCI_HOST_MAX_SEGMENTS; i++)
        if (pci_segments[i].used && pci_segments[i].segment == segment)
            return &pci_segments[i];
    return NULL;
}

void arch_pci_host_init(uintptr_t ecam_base) {
    pci_ecam_base = ecam_base;
    struct pci_host_segment *seg0 = pci_segment_find(0);
    if (seg0)
        seg0->ecam_base = ecam_base;
}

void arch_pci_segment_init(uint16_t segment, uintptr_t ecam_base) {
    if (!ecam_base || ecam_base < PAGE_OFFSET)
        return;
    struct pci_host_segment *entry = pci_segment_find(segment);
    if (!entry) {
        for (unsigned i = 0; i < PCI_HOST_MAX_SEGMENTS; i++) {
            if (!pci_segments[i].used) {
                entry = &pci_segments[i];
                entry->used = true;
                entry->segment = segment;
                break;
            }
        }
    }
    if (entry)
        entry->ecam_base = ecam_base;
}

bool arch_pci_segment_supported(uint16_t segment) {
    if (segment == 0 && pci_ecam_base)
        return true;
    return pci_segment_find(segment) != NULL;
}

static volatile uint32_t *pci_config_at(uintptr_t ecam_base, int bus, int dev,
                                        int func, uint32_t reg) {
    if (!ecam_base || bus < 0 || bus > 255 ||
        dev < 0 || dev > 31 || func < 0 || func > 7 ||
        reg > 4092 || (reg & 3))
        return NULL;
    uint64_t offset = ((uint64_t)bus << 20) | ((uint64_t)dev << 15) |
                      ((uint64_t)func << 12) | reg;
    uint64_t base;
    if (__builtin_sub_overflow((uint64_t)ecam_base,
                              (uint64_t)PAGE_OFFSET, &base))
        return NULL;
    if (base > (~(uint64_t)0) - offset)
        return NULL;
    return arch_device_map_mmio(base + offset, 4, 0);
}

static volatile uint32_t *pci_config_segment(uint16_t segment, int bus,
                                             int dev, int func, uint32_t reg) {
    if (!segment)
        return pci_config_at(pci_ecam_base, bus, dev, func, reg);
    struct pci_host_segment *entry = pci_segment_find(segment);
    return entry ? pci_config_at(entry->ecam_base, bus, dev, func, reg) : NULL;
}

uint32_t arch_pci_config_read32(int bus,int dev,int func,uint32_t reg) {
    volatile uint32_t *p = pci_config_at(pci_ecam_base, bus, dev, func, reg);
    return p ? *p : 0xffffffffU;
}
void arch_pci_config_write32(int bus,int dev,int func,uint32_t reg,uint32_t value) {
    volatile uint32_t *p = pci_config_at(pci_ecam_base, bus, dev, func, reg);
    if (p) *p = value;
}
uint32_t arch_pci_config_read32_segment(uint16_t segment, int bus, int dev,
                                        int func, uint32_t reg) {
    volatile uint32_t *p = pci_config_segment(segment, bus, dev, func, reg);
    return p ? *p : 0xffffffffU;
}
void arch_pci_config_write32_segment(uint16_t segment, int bus, int dev,
                                     int func, uint32_t reg, uint32_t value) {
    volatile uint32_t *p = pci_config_segment(segment, bus, dev, func, reg);
    if (p) *p = value;
}
uintptr_t arch_pci_bar_to_resource(uint64_t pa) {
    return (uintptr_t)arch_device_map_mmio(pa, 1, 0);
}

#include "core/errno.h"
extern void *arch_device_map_mmio(uint64_t, size_t, uint32_t);
int arch_pci_mmio_window(uint64_t *base, uint64_t *size) {
    if (!base || !size) return -EINVAL;
    *base = 0; *size = 0;
    int rc = pci_mmio_aperture_lookup(0, base, size);
    return rc == -ENOENT ? -EOPNOTSUPP : rc;
}
int arch_pci_bar_reachable(uint64_t base, uint64_t size) {
    if (!size || size > (uint64_t)(~(size_t)0)) return 0;
    return arch_device_map_mmio(base, (size_t)size, 0) != NULL;
}
