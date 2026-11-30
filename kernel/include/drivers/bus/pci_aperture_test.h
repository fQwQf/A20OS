/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_BUS_PCI_APERTURE_TEST_H
#define _DRIVERS_BUS_PCI_APERTURE_TEST_H

#include "core/types.h"

/* Boot-argument selftest for platform segment apertures.  Enabled only by
 * pci.aperture_test=1; normal boots do not register synthetic segments. */
void pci_aperture_selftest_boot(void);

/* Narrow production-allocator entry points used by the selftest.  They are not
 * part of the driver SDK and are never exported to loadable modules. */
int pci_mmio_allocate_for_test(uint16_t segment, uint64_t size, int is_64,
                               uint64_t *address);
void pci_mmio_release_for_test(uint16_t segment, uint64_t address,
                               uint64_t size);

#endif
