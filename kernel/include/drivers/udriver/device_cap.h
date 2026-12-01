/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_CORE_DEVICE_CAP_H
#define _DRIVERS_CORE_DEVICE_CAP_H

#include "core/types.h"

struct device;
struct mm_struct;
struct vmo;
struct a20_eventq;
struct resource;
typedef struct resource resource_t;
struct a20_device_cap;

/* Capability bits carried by a device handle.  The bits describe what the
 * handle may do, not what the hardware happens to implement: a handle without
 * A20_DEVICE_CAP_DMA cannot create an IOMMU mapping even if the device has an
 * IOMMU route. */
#define A20_DEVICE_CAP_MMIO (1U << 0)
#define A20_DEVICE_CAP_IRQ  (1U << 1)
#define A20_DEVICE_CAP_DMA  (1U << 2)
#define A20_DEVICE_CAP_CFG  (1U << 3)
#define A20_DEVICE_CAP_ALL  (A20_DEVICE_CAP_MMIO | A20_DEVICE_CAP_IRQ | \
                             A20_DEVICE_CAP_DMA | A20_DEVICE_CAP_CFG)

/* Pin one published device and bind it to an owner process.  The device is
 * released only after the last handle reference and every mapping/IRQ have
 * been torn down. */
struct a20_device_cap *device_cap_create(struct device *dev, uint32_t rights,
                                         int owner_pid);
void device_cap_get(void *cap);
void device_cap_put(void *cap);

/* Process-context lookup used by the native device_open syscall.  A PCI
 * function is selected by segment/vendor/device/index; a raw MMIO device by
 * the physical base of one of its published resources.  Both paths fail
 * closed unless the function is user-owned or has no kernel driver bound.
 * The segment is retained by the capability and used for config access,
 * bus-master control and IOMMU routing. */
int device_cap_open_pci(uint16_t segment, uint16_t vendor, uint16_t device,
                        unsigned index, uint32_t rights, int owner_pid,
                        struct a20_device_cap **out);
int device_cap_open_mmio(uint64_t phys, uint64_t length, uint32_t rights,
                         int owner_pid, struct a20_device_cap **out);

/* Query the nth resource of a type.  Returns 0 and fills out on success.
 * IRQs not materialized by a kernel probe are resolved from the device's
 * firmware description, so a user-owned slot does not need a kernel driver. */
int device_cap_get_resource(struct a20_device_cap *cap, uint32_t type,
                            int index, resource_t *out);
/* Map resource[index] (an MMIO resource) into the caller address space. */
int device_cap_map_resource(struct a20_device_cap *cap, struct mm_struct *mm,
                            int index, uint32_t prot, int owner_pid,
                            uint64_t *out_va);
/* Bind IRQ resource[index] to an event queue. */
int device_cap_bind_irq(struct a20_device_cap *cap, int index,
                        struct a20_eventq *queue, uint64_t user_data,
                        int owner_pid);
/* Map a VMO into the device's IOMMU domain and return its device address.
 * Non-contiguous resident VMOs are accepted; without an IOMMU provider the
 * request fails instead of exposing a physical kernel address. */
int device_cap_map_dma(struct a20_device_cap *cap, struct vmo *vmo,
                       int owner_pid, uint64_t *out_iova);
/* Remove one VMO mapping created by device_cap_map_dma().  IOTLB sync is
 * performed by the provider before the call returns. */
int device_cap_unmap_dma(struct a20_device_cap *cap, struct vmo *vmo);
int device_cap_owner_pid(const struct a20_device_cap *cap);
/* True when map_dma() has an IOMMU provider and will return an IOVA.  A false
 * result means the caller must use an explicitly identity-DMA path; it must
 * never infer that from a failed map after exposing a raw address. */
bool device_cap_has_iommu(const struct a20_device_cap *cap);

#endif /* _DRIVERS_CORE_DEVICE_CAP_H */
