#ifndef _DRIVERS_BUS_PCI_HAL_H
#define _DRIVERS_BUS_PCI_HAL_H

#include "core/types.h"

void arch_pci_host_init(uintptr_t ecam_base);
/* Register a non-segment-0 ECAM aperture.  Platforms without segment-aware
 * config space leave the weak default in place and nonzero segments fail
 * closed. */
void arch_pci_segment_init(uint16_t segment, uintptr_t ecam_base);
bool arch_pci_segment_supported(uint16_t segment);
uint32_t arch_pci_config_read32(int bus, int dev, int func, uint32_t reg);
void arch_pci_config_write32(int bus, int dev, int func, uint32_t reg, uint32_t val);
uintptr_t arch_pci_bar_to_resource(uint64_t bar_addr);
/* CPU-physical allocation aperture; unavailable platforms return -EOPNOTSUPP. */
int arch_pci_mmio_window(uint64_t *base, uint64_t *size);
/* Optional per-segment/per-bus aperture (root port / bridge window).  The weak
 * default in pci_bus.c prefers a registered segment aperture (see below) and
 * otherwise the host aperture, intersected with the narrowest bridge window.
 * A nonzero segment with no registered aperture fails closed.  A segment-aware
 * implementation must read bridge configuration through the segment's own
 * ECAM table, not through the segment-zero HAL. */
int arch_pci_mmio_window_for_bus(uint16_t segment, int bus, uint64_t *base,
                                 uint64_t *length);
/* Register a platform/firmware MMIO aperture for one PCI segment.  The range
 * is CPU-physical and inclusive; a segment can be registered once.  This is
 * how a platform covers nonzero segments whose ECAM is known but whose BAR
 * window is not described by arch_pci_mmio_window().  Duplicate registration
 * returns -EEXIST; zero/overflowing ranges return -EINVAL. */
int pci_mmio_aperture_register(uint16_t segment, uint64_t base,
                               uint64_t length);
/* Look up a registered segment aperture.  Returns -ENOENT when the platform
 * did not provide one. */
int pci_mmio_aperture_lookup(uint16_t segment, uint64_t *base,
                             uint64_t *length);
/* Generic bridge-window scanner used by arch_pci_mmio_window_for_bus().
 * @read must be the segment-aware configuration reader (returning
 * 0xffffffff for an absent function).  Returns 0 with the deepest matching
 * window, -ENODEV when no configured bridge matches, and -EINVAL for bad
 * arguments.  It never falls back to segment 0. */
typedef uint32_t (*pci_config_read32_fn)(uint16_t segment, int bus, int dev,
                                         int func, uint32_t reg);
int pci_bridge_mmio_window(uint16_t segment, int bus, uint64_t host_base,
                           uint64_t host_length, pci_config_read32_fn read,
                           uint64_t *base, uint64_t *length);
/* Pure mapping/policy check; never touches device registers or assigns a BAR. */
int arch_pci_bar_reachable(uint64_t base, uint64_t size);
int arch_pci_intx_irq(int bus, int dev, int func, int pin);
int arch_pci_intx_irq_segment(uint16_t segment, int bus, int dev, int func,
                              int pin);

#endif
