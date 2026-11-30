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

/* Provider route check: the firmware/controller segment must match the
 * segment carried in the full requester identity.  Providers that own one
 * hardware unit use this to reject other domains instead of masking the
 * high half to zero. */
static inline bool iommu_pci_id_matches_segment(uint16_t segment,
                                                uint32_t pci_id)
{
    return (uint16_t)(pci_id >> 16) == segment;
}

static inline uint16_t iommu_pci_id_requester(uint32_t pci_id)
{
    return (uint16_t)pci_id;
}

/* A built-in PCI provider owns a firmware-defined segment/requester route.
 * Map and unmap return only after IOTLB sync. On an uncertain invalidation,
 * the provider retains backing references and blocks the requester. */
struct iommu_ops {
    /* Stable provider name for diagnostics and /proc/a20/iommu. */
    const char *name;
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
    /* Optional explicit IOTLB barrier for bulk map/unmap sequences.  The
     * map/unmap callbacks must still complete their own invalidation. */
    int (*iotlb_sync)(uint32_t pci_id, int owner);
};

/* Built-in providers register themselves; loadable/provider-specific units use
 * iommu_register_provider() so the lookup table is no longer an #ifdef list. */
int iommu_register_provider(const struct iommu_ops *ops);
void iommu_unregister_provider(const struct iommu_ops *ops);
size_t iommu_provider_count(void);
const struct iommu_ops *iommu_provider_at(size_t index);

const struct iommu_ops *iommu_pci_provider(uint16_t segment, uint16_t requester);

/*
 * Platform stream IOMMUs (non-PCI requesters such as a DWC3 or QUP StreamID).
 * The provider owns StreamID/context selection; consumers receive an opaque
 * domain and never touch the SMMU register window or context-bank layout.
 */
struct iommu_stream_domain;

struct iommu_stream_ops {
    /* provider context, consumer, StreamID, owner token, provider domain */
    int (*attach)(void *context, struct device *consumer, uint32_t stream_id,
                  int owner, void **out_domain);
    int (*activate)(void *domain);
    /* Must retain its own state and return an error if hardware teardown is
     * uncertain; the caller keeps the domain handle for a retry. */
    int (*detach)(void *domain);
    int (*fault_poll)(void *domain, struct iommu_fault *fault);
    /* Optional: expose the provider's DMA arena, activation handle and size. */
    int (*dma_info)(void *domain, void **base, void **dma_handle,
                    uint64_t *address, size_t *size);
};

int iommu_stream_provider_register(struct device *provider, const char *name,
                                   const struct iommu_stream_ops *ops,
                                   void *context);
int iommu_stream_provider_unregister(const char *name);

int iommu_stream_attach(struct device *consumer, const char *provider,
                        uint32_t stream_id, int owner,
                        struct iommu_stream_domain **out);
int iommu_stream_activate(struct iommu_stream_domain *domain);
int iommu_stream_fault_poll(struct iommu_stream_domain *domain,
                            struct iommu_fault *fault);
int iommu_stream_dma_info(struct iommu_stream_domain *domain, void **base,
                          void **dma_handle, uint64_t *address, size_t *size);
/* Frees the wrapper only after the provider confirms detach. */
int iommu_stream_detach(struct iommu_stream_domain *domain);

#endif
