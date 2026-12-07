#ifndef _DRIVERS_BUS_PCI_MSIX_SNAPSHOT_H
#define _DRIVERS_BUS_PCI_MSIX_SNAPSHOT_H

#include "core/types.h"

/* Owned copy so procfs can render the snapshot after device removal. */
typedef struct pci_msix_affinity_entry {
    char name[32];
    uint32_t index;
    uint32_t vector;
    int32_t cpu;
} pci_msix_affinity_entry_t;

#endif
