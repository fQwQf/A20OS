/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_IOMMU_H
#define A20_DRIVERS_IOMMU_H

#include "mm/frame.h"

struct device;
struct driver_dma_domain;

struct iommu_fault {
    uint64_t count;
    uint64_t iova;
    uint32_t cause;
    int blocked;
};

/* Segment in the high half, PCI requester ID in the low half. */
static inline uint32_t iommu_pci_id(uint16_t segment, uint16_t requester)
{
    return ((uint32_t)segment << 16) | requester;
}

/* A built-in PCI provider owns a firmware-defined segment/requester route.
 * Map and unmap return only after IOTLB sync. On an uncertain invalidation,
 * the provider retains backing references and blocks the requester. */
struct iommu_ops {
    bool (*routes)(uint32_t pci_id);
    /* Failed attachment returns -EINPROGRESS when the owner must retry
     * attachment or detach to dispose of retained hardware state. */
    int (*attach_device)(uint32_t pci_id, int owner);
    int (*detach_device)(uint32_t pci_id, int owner);
    int (*map_pages)(uint32_t pci_id, int owner, const pfn_t *pages,
                     uint32_t count, uint64_t *iova);
    int (*unmap_pages)(uint32_t pci_id, int owner, uint64_t iova, uint32_t count);
    int (*fault_poll)(uint32_t pci_id, int owner, struct iommu_fault *fault);
    int (*domain_alloc)(struct device *, struct driver_dma_domain **);
};

const struct iommu_ops *iommu_pci_provider(uint16_t segment, uint16_t requester);

#endif
