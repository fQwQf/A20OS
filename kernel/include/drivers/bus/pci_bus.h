#ifndef _DRIVERS_BUS_PCI_BUS_H
#define _DRIVERS_BUS_PCI_BUS_H

#include "drivers/core/driver_core.h"

extern bus_type_t pci_bus;

/* Narrow PCI view used by the user-driver isolation layer.  The private PCI
 * enumeration record stays private; only an explicitly matched function and
 * its BAR0/requester ID cross the boundary. */
typedef struct pci_user_device_info {
    uint16_t vendor;
    uint16_t device;
    uint16_t devid;       /* requester ID: bus << 8 | device << 3 | function */
    uint16_t irq;
    uint64_t bar0_phys;
    uint64_t bar0_size;
} pci_user_device_info_t;

bus_type_t *get_pci_bus(void);
/* Process context; caller must quiesce hardware before BAR sizing/relocation.
 * Serializes with discovery and checked aperture claims. Plans and validates
 * every BAR before writing a new address; failed planning preserves command,
 * BARs and published resources (the monotonic allocation cursor may advance).
 * It does not drain in-flight DMA or make config writes fallible. */
int pci_enable_and_assign_bars(device_t *dev);
/*
 * Config-space access for an already published function.  All reads and writes
 * are dword accesses at ECAM: a byte or half-word crossing a dword boundary is
 * not split, so a register that straddles 0x3C must be read through
 * pci_cfg_read32() instead.
 */
uint8_t  pci_cfg_read8(const device_t *dev, uint32_t reg);
uint16_t pci_cfg_read16(const device_t *dev, uint32_t reg);
uint32_t pci_cfg_read32(const device_t *dev, uint32_t reg);
void pci_cfg_write16(const device_t *dev, uint32_t reg, uint16_t val);
void pci_cfg_write32(const device_t *dev, uint32_t reg, uint32_t val);
/* Walk the capability list and return the config-space offset of @cap_id, or
 * 0 when the function has no such capability.  Also returns 0 when the list
 * advertises capabilities but the first pointer is unmasked garbage, so a
 * caller can treat "no capability" and "broken list" alike. */
uint8_t pci_find_capability(const device_t *dev, uint8_t cap_id);
/* Packed class/subclass/prog-if (class << 16 | subclass << 8 | prog-if). */
uint32_t pci_class_code(const device_t *dev);
/* PCI vendor/device as vendor << 16 | device. */
uint32_t pci_device_id(const device_t *dev);
/* Published function address, without exposing the private enumeration record.
 * Returns -ENODEV for devices on another bus.  The segment-aware variant keeps
 * segment identity available to capability/IOMMU consumers; the legacy
 * variant remains segment-zero for callers whose ABI carries no segment. */
int pci_device_location(const device_t *dev, unsigned *bus,
                        unsigned *slot, unsigned *function);
int pci_device_location_segment(const device_t *dev, uint16_t *segment,
                                unsigned *bus, unsigned *slot,
                                unsigned *function);
/* Process-context lookup of a published function. Returns a device reference
 * (device_put by caller), or clears out on failure. The lookup is keyed by the
 * full segment/requester pair; a segment the platform cannot access has no
 * published records, so it returns -ENODEV rather than aliasing segment zero.
 * The reference pins metadata, not physical presence or a driver binding.
 * Serialize lookup AND subsequent binding/config use with a discovery
 * transaction when they must describe the same lifecycle observation. */
int pci_device_find_get(uint16_t segment, uint16_t requester, device_t **out);
/* Native software ownership of an explicit requester set. No group number,
 * inferred aliases or isolation guarantee. IDs need not be published; the
 * caller supplies the complete set from its verified hardware/firmware policy.
 * This lease does not block raw config writes or nonparticipating providers. */
#define PCI_REQUESTER_SET_MAX 128
typedef struct pci_requester_reservation pci_requester_reservation_t;
/* Task context, caller holds a registered owner reference. Copies, sorts and
 * deduplicates 1..MAX IDs, then reserves the whole set atomically. Overlap is
 * -EBUSY even for the same owner. Nonzero segment -> -EOPNOTSUPP; too many
 * input IDs -> -E2BIG. Failure clears out. Pins owner, not its binding; the
 * reservation survives unregister, BDF replacement and controller rebind.
 * The legacy user-device ABI is segment-zero only; kernel IOMMU/IVRS owners
 * that have already validated a firmware segment use the explicit variant. */
int pci_requester_reserve(device_t *owner, uint16_t segment,
                            const uint16_t *requesters, size_t count,
                            pci_requester_reservation_t **out);
/* Same lease semantics with an explicit validated segment namespace.  Callers
 * must obtain the segment from firmware/controller policy, not guess it. */
int pci_requester_reserve_segment(device_t *owner, uint16_t segment,
                                  const uint16_t *requesters, size_t count,
                                  pci_requester_reservation_t **out);
/* Task context, exclusive release. DMA/context invalidation must already be
 * confirmed by the provider; preserve this handle on uncertain hardware stop.
 * No automatic release on device teardown and no hardware access here. */
void pci_requester_release(pci_requester_reservation_t *);
/* Task-context topology observation. Finds the client itself or an ancestor
 * bridge on scope_bus whose devfn lies in [first,last], returning a reference
 * released by device_put(). Validates the whole published bridge path:
 * missing scope/client -> -ENODEV, overlapping routes -> -EBUSY, malformed
 * bridge windows -> -EINVAL, cycles -> -ELOOP. Identity changes fail closed.
 * Clears out on error. No enumeration, BAR/config writes or inferred device
 * dependencies. This does not prove ACS/alias isolation or freeze hardware.
 * Caller holds a client reference; use an outer discovery transaction across
 * this query AND subsequent binding/config observations when needed. */
int pci_device_scope_get(device_t *client, uint8_t scope_bus, uint8_t first,
                           uint8_t last, device_t **out);
/* Return the MMIO or I/O-port resource for a physical PCI BAR number.
 * Resources are compacted in device->res, so display drivers must not assume
 * that BAR2 is the second resource when BAR0 is a 64-bit BAR. */
resource_t *pci_get_bar_resource(device_t *dev, unsigned int bar);
void *pci_map_bar(device_t *dev, unsigned int bar);
/* Resolve the INTx interrupt line for an enumerated PCI function through
 * arch_pci_intx_irq(), or -1 when the platform has no routing for it.
 * Drivers must keep their polling fallback for the -1 case and must NOT
 * treat the legacy IRQ Line register as a usable interrupt identifier. */
int pci_intx_irq(const device_t *dev);
int pci_user_device_find(uint16_t vendor, uint16_t device,
                         pci_user_device_info_t *out);
/* Nth (zero-based) matching function.  pci_user_device_find() is index 0. */
int pci_user_device_find_index(uint16_t vendor, uint16_t device,
                               unsigned index, pci_user_device_info_t *out);
/* Segment-aware variant of pci_user_device_find_index().  The returned devid
 * is still the segment-local requester ID; callers must keep @segment
 * alongside it for later config/IOMMU operations. */
int pci_user_device_find_index_segment(uint16_t segment, uint16_t vendor,
                                       uint16_t device, unsigned index,
                                       pci_user_device_info_t *out);
/* Find the first published matching user-viewable PCI function in any
 * segment, returning its segment in *@out_segment when non-NULL. */
int pci_user_device_find_any(uint16_t vendor, uint16_t device,
                             pci_user_device_info_t *out,
                             uint16_t *out_segment);
/* Populate user-viewable PCI BAR/IRQ metadata for a known @dev, assigning
 * BARs if it is not yet owned. */
int pci_user_device_prepare(device_t *dev, pci_user_device_info_t *out);
/* Segment is part of the lookup key: the same vendor/device in another
 * domain is not the requested function.  Kept inline so the host ABI test can
 * cover the exact predicate used by the production scan. */
static inline bool pci_user_function_matches(uint16_t slot_segment,
                                             uint16_t slot_vendor,
                                             uint16_t slot_device,
                                             uint16_t segment,
                                             uint16_t vendor,
                                             uint16_t device)
{
    return slot_segment == segment && slot_vendor == vendor &&
           slot_device == device;
}
/* Match a segment-local requester ID against a published slot.  This is the
 * bus-master/IOMMU identity rule; two domains may repeat the same BDF. */
static inline bool pci_user_requester_matches(uint16_t slot_segment,
                                              uint16_t slot_bus,
                                              uint16_t slot_dev,
                                              uint16_t slot_func,
                                              uint16_t segment,
                                              uint16_t devid)
{
    return slot_segment == segment && slot_bus == (uint16_t)(devid >> 8) &&
           slot_dev == (uint16_t)((devid >> 3) & 0x1fU) &&
           slot_func == (uint16_t)(devid & 0x7U);
}
/* Find the user-viewable PCI function whose BAR0 contains @physical.  Fails
 * closed when the function is bound to a kernel driver.  This is the legacy
 * segment-zero udriver lookup path; nonzero domains must use a capability
 * handle, which retains the segment explicitly. */
int pci_user_device_find_bar(uint64_t physical, pci_user_device_info_t *out);
/* Find a registered function by vendor/device without requiring BAR0 or a
 * user-mappable aperture.  Driver-package presence checks use this; a kernel
 * module can own a function whose first BAR is absent or not yet assigned. */
device_t *pci_device_find_get_by_id(uint16_t segment, uint16_t vendor,
                                    uint16_t device, unsigned index);
/* Segment-agnostic lookup across all registered PCI segments. */
device_t *pci_device_find_get_any_by_id(uint16_t vendor, uint16_t device,
                                        unsigned index);
/* Return 1 when at least one active PCI function is registered on any bus. */
int pci_has_registered_devices(void);
int pci_user_device_bus_master(uint16_t devid, int enable);
/* Enable/disable bus mastering on one segment-local requester.  The legacy
 * wrapper above is segment zero; capability owners pass their recorded
 * segment so two domains with the same bus/dev/func never alias. */
int pci_user_device_bus_master_segment(uint16_t segment, uint16_t devid,
                                       int enable);
void pci_enumerate(uintptr_t ecam_base, int bus_start, int bus_end);
/* Enumerate one PCI segment (domain).  ecam_base is the direct-map kernel VA
 * (PAGE_OFFSET + physical).  Segment 0 uses the architecture PCI HAL (which
 * also handles the legacy 0xCF8/0xCFC fallback); a nonzero segment is read
 * through its own direct-mapped ECAM and fails closed if unregistered. */
void pci_enumerate_segment(uint16_t segment, uintptr_t ecam_base,
                           int bus_start, int bus_end);
/* Reconcile ECAM with the published PCI device set.  Call only from process
 * context; additions probe immediately and vanished functions are removed. */
void pci_rescan(void);

/* Create a VirtIO 1.0 (modern PCI) transport for an enumerated PCI function.
 * type is the VirtIO device ID (1=net, 2=blk, 8=scsi, 16=gpu, 18=input,
 * 25=sound). */
struct virtio_transport;
int pci_virtio_transport_init(device_t *dev, int type,
                              struct virtio_transport *transport);

#endif
