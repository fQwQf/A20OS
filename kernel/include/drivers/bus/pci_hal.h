#ifndef _DRIVERS_BUS_PCI_HAL_H
#define _DRIVERS_BUS_PCI_HAL_H

#include "core/types.h"

void arch_pci_host_init(uintptr_t ecam_base);
uint32_t arch_pci_config_read32(int bus, int dev, int func, uint32_t reg);
void arch_pci_config_write32(int bus, int dev, int func, uint32_t reg, uint32_t val);
uintptr_t arch_pci_bar_to_resource(uint64_t bar_addr);
/* CPU-physical allocation aperture; unavailable platforms return -EOPNOTSUPP. */
int arch_pci_mmio_window(uint64_t *base, uint64_t *size);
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
/* Per-segment/per-bus aperture.  The pci_bus weak default prefers a registered
 * segment aperture, intersected with the narrowest bridge window; otherwise it
 * intersects the segment-0 host window with that bridge window.  A nonzero
 * segment with neither source fails closed.  A platform with a different
 * layout may still override this symbol. */
int arch_pci_mmio_window_for_bus(uint16_t segment, int bus,
                                 uint64_t *base, uint64_t *length);
/* Pure mapping/policy check; never touches device registers or assigns a BAR. */
int arch_pci_bar_reachable(uint64_t base, uint64_t size);
int arch_pci_intx_irq(int bus, int dev, int func, int pin);

#endif
