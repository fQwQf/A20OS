/*
 * PCI Bus — device enumeration via ECAM or Type-0/1 config cycles
 *
 * Used by LoongArch QEMU virt and future PC platforms.
 */
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/tests/pci_aperture_test.h"
#include "drivers/bus/pci_hal.h"
#include "drivers/bus/pci_msix.h"
#include "drivers/bus/virtio_transport.h"
#include "drivers/block/virtio_blk.h"
#include "core/defs.h"
#include "core/stdio.h"
#include "core/klog.h"
#include "core/string.h"
#include "mm/slab.h"

#include "core/errno.h"
#include "core/lock.h"
#include "core/sync.h"

#define PCI_ANY_ID          0xFFFFFFFFUL
#define PCI_VENDOR_ID_REDHAT 0x1AF4

#define PCI_MAX_BUS   256
#define PCI_MAX_DEV   32
#define PCI_MAX_FUNC  8
#define PCI_MAX_SEGMENTS 8

/* DRIVER_ENUMERATION_FAILURE_MODEL: PCI enumeration publishes bounded static
 * device records; driver_core rolls failed probes back to unbound devices. */

typedef struct pci_segment_data {
    uintptr_t ecam_base;   /* kernel virtual address of the segment ECAM */
    int       bus_start;
    int       bus_end;
    uint16_t  segment;
    uint8_t   in_use;
} pci_segment_data_t;

/* Segments are append-only: a segment is registered during platform bring-up
 * and never removed.  Readers therefore need no lock, while the writer is
 * serialized by the driver discovery transaction that owns enumeration. */
static pci_segment_data_t g_pci_segments[PCI_MAX_SEGMENTS];
static unsigned g_pci_segment_count;
static int g_pci_initialized;

extern void *arch_device_map_mmio(uint64_t pa, size_t length, uint32_t flags);

static pci_segment_data_t *pci_segment_find(uint16_t segment)
{
    for (unsigned i = 0; i < g_pci_segment_count; i++)
        if (g_pci_segments[i].in_use && g_pci_segments[i].segment == segment)
            return &g_pci_segments[i];
    return NULL;
}

static pci_segment_data_t *pci_segment_register(uint16_t segment,
                                                uintptr_t ecam_base,
                                                int bus_start, int bus_end)
{
    pci_segment_data_t *entry = pci_segment_find(segment);
    if (!entry) {
        if (g_pci_segment_count >= PCI_MAX_SEGMENTS)
            return NULL;
        entry = &g_pci_segments[g_pci_segment_count++];
    }
    *entry = (pci_segment_data_t){
        .ecam_base = ecam_base,
        .bus_start = bus_start,
        .bus_end = bus_end,
        .segment = segment,
        .in_use = 1,
    };
    return entry;
}

/* Config-space access goes through the arch HAL, which decides between an ECAM
 * memory window and the legacy 0xCF8/0xCFC port pair once per access by probing
 * for a host bridge at 00:00.0.
 *
 * This used to compute the ECAM address here and read it directly, which made
 * the legacy path in pci_host.c unreachable: on a machine with no ECAM window at
 * all (i440fx) every read returned zero, enumeration published one phantom
 * device per slot, and nothing was ever found.  The arch layer exists precisely
 * so that question is answered in one place. */
static uint32_t pci_ecam_read(int bus, int dev, int func, uint32_t reg) {
    return arch_pci_config_read32(bus, dev, func, reg);
}

static void pci_ecam_write(int bus, int dev, int func, uint32_t reg, uint32_t val) {
    arch_pci_config_write32(bus, dev, func, reg, val);
}

/* Segment 0 keeps the historic arch HAL, including the legacy 0xCF8/0xCFC
 * fallback.  A nonzero segment is addressed through the direct-mapped ECAM
 * registered with pci_enumerate_segment(); an unregistered segment fails
 * closed instead of aliasing segment 0 and reading the wrong function. */

__attribute__((weak)) uint32_t
arch_pci_config_read32_segment(uint16_t segment, int bus, int dev, int func,
                               uint32_t reg)
{
    (void)segment; (void)bus; (void)dev; (void)func; (void)reg;
    return 0xffffffffU;
}

__attribute__((weak)) void
arch_pci_config_write32_segment(uint16_t segment, int bus, int dev, int func,
                                uint32_t reg, uint32_t val)
{
    (void)segment; (void)bus; (void)dev; (void)func; (void)reg; (void)val;
}

__attribute__((weak)) void
arch_pci_segment_init(uint16_t segment, uintptr_t ecam_base)
{
    (void)segment; (void)ecam_base;
}

__attribute__((weak)) bool arch_pci_segment_supported(uint16_t segment)
{
    (void)segment;
    return false;
}

static uint32_t pci_ecam_read_seg(uint16_t segment, int bus, int dev, int func,
                                  uint32_t reg)
{
    if (arch_pci_segment_supported(segment))
        return arch_pci_config_read32_segment(segment, bus, dev, func, reg);
    if (!segment)
        return pci_ecam_read(bus, dev, func, reg);
    return 0xffffffffU;
}

static void pci_ecam_write_seg(uint16_t segment, int bus, int dev, int func,
                               uint32_t reg, uint32_t val)
{
    if (arch_pci_segment_supported(segment)) {
        arch_pci_config_write32_segment(segment, bus, dev, func, reg, val);
    } else if (!segment) {
        pci_ecam_write(bus, dev, func, reg, val);
    }
}

typedef struct pci_dev_info {
    uint16_t segment;
    uint16_t vendor;
    uint16_t device;
    uint8_t  bus;
    uint8_t  dev;
    uint8_t  func;
    uint8_t  irq;
    uint16_t subvendor;
    uint16_t subdevice;
    uint64_t bar[6];             /* raw, indexed by PCI BAR number */
    uint64_t bar_size[6];
    uint8_t bar_io[6];
    uint8_t bar_host_mask;       /* bits: BAR was assigned by the host allocator */
    int      bar_resource[6];    /* PCI BAR -> published MMIO/port resource */
} pci_dev_info_t;

/* Device records are allocated one at a time so a published device_t keeps a
 * stable address for the whole boot; the pointer index may grow without
 * relocating any record.  Slots become reusable when their device is no
 * longer registered and only the creator reference remains. */
struct pci_slot {
    pci_dev_info_t info;
    resource_t resources[7];
    char name[32];
    device_t dev;
    uint16_t segment;
    uint8_t in_use;
    uint32_t seen_epoch;
};
static struct pci_slot **g_pci_slots;
static unsigned g_pci_slot_count;
static unsigned g_pci_slot_cap;
static uint32_t g_pci_scan_epoch;
static spinlock_t g_pci_slot_lock = SPINLOCK_INIT;

/* Reserve a reusable slot index, or append a new stable record. */
static int pci_slot_reserve(void)
{
    uint64_t flags = spin_lock_irqsave(&g_pci_slot_lock);
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        struct pci_slot *slot = g_pci_slots[i];
        if (!slot->in_use &&
            __atomic_load_n(&slot->dev.references, __ATOMIC_ACQUIRE) <= 1) {
            spin_unlock_irqrestore(&g_pci_slot_lock, flags);
            return (int)i;
        }
    }
    if (g_pci_slot_count == g_pci_slot_cap) {
        unsigned cap = g_pci_slot_cap ? g_pci_slot_cap * 2U : 64U;
        struct pci_slot **grown =
            krealloc(g_pci_slots, (size_t)cap * sizeof(*grown));
        if (!grown) {
            spin_unlock_irqrestore(&g_pci_slot_lock, flags);
            return -ENOSPC;
        }
        g_pci_slots = grown;
        g_pci_slot_cap = cap;
    }
    struct pci_slot *slot = kcalloc(1, sizeof(*slot));
    if (!slot) {
        spin_unlock_irqrestore(&g_pci_slot_lock, flags);
        return -ENOSPC;
    }
    g_pci_slots[g_pci_slot_count] = slot;
    int index = (int)g_pci_slot_count++;
    spin_unlock_irqrestore(&g_pci_slot_lock, flags);
    return index;
}

struct pci_requester_reservation {
    struct pci_requester_reservation *next;
    device_t *owner;
    uint16_t segment;
    size_t count;
    uint16_t requesters[];
};
/* Protected by the discovery/lifecycle transaction. Reservations are address
 * namespace leases, deliberately independent of the published-device slots. */
static struct pci_requester_reservation *pci_requester_reservations;

int pci_requester_reserve_segment(device_t *owner, uint16_t segment,
                                  const uint16_t *requesters, size_t count,
                                  pci_requester_reservation_t **out) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!owner || !requesters || !count)
        return -EINVAL;
    if (count > PCI_REQUESTER_SET_MAX)
        return -E2BIG;
    driver_discovery_begin();
    int ret = -ENODEV;
    if (!device_is_registered(owner))
        goto done;
    struct pci_requester_reservation *claim =
        kmalloc(sizeof(*claim) + count * sizeof(*requesters));
    ret = -ENOMEM;
    if (!claim)
        goto done;
    /* A bounded insertion sort keeps the retained representation compact.
     * Duplicate input IDs are one key, never independent grants. */
    claim->count = 0;
    for (size_t i = 0; i < count; i++) {
        uint16_t id = requesters[i];
        size_t at = 0;
        while (at < claim->count && claim->requesters[at] < id)
            at++;
        if (at < claim->count && claim->requesters[at] == id)
            continue;
        for (size_t j = claim->count; j > at; j--)
            claim->requesters[j] = claim->requesters[j - 1];
        claim->requesters[at] = id;
        claim->count++;
    }
    for (struct pci_requester_reservation *other = pci_requester_reservations;
         other; other = other->next) {
        if (other->segment != segment)
            continue;
        size_t a = 0, b = 0;
        while (a < claim->count && b < other->count) {
            if (claim->requesters[a] == other->requesters[b]) {
                ret = -EBUSY;
                goto discard;
            }
            if (claim->requesters[a] < other->requesters[b])
                a++;
            else
                b++;
        }
    }
    claim->owner = device_get(owner);
    if (!claim->owner) {
        ret = -ENODEV;
        goto discard;
    }
    claim->segment = segment;
    claim->next = pci_requester_reservations;
    pci_requester_reservations = claim;
    *out = claim;
    ret = 0;
    goto done;
discard:
    kfree(claim);
done:
    driver_discovery_end();
    return ret;
}

int pci_requester_reserve(device_t *owner, uint16_t segment,
                            const uint16_t *requesters, size_t count,
                            pci_requester_reservation_t **out) {
    /* Legacy user-device path: the ABI carries no segment.  Kernel IOMMU
     * owners with a validated firmware segment use the explicit variant. */
    if (segment)
        return -EOPNOTSUPP;
    return pci_requester_reserve_segment(owner, segment, requesters, count,
                                         out);
}

void pci_requester_release(pci_requester_reservation_t *claim) {
    if (!claim)
        return;
    driver_discovery_begin();
    struct pci_requester_reservation **at = &pci_requester_reservations;
    while (*at && *at != claim)
        at = &(*at)->next;
    if (*at) {
        *at = claim->next;
        device_put(claim->owner);
        kfree(claim);
    }
    driver_discovery_end();
}

/* Keep the generic PCI layer useful to class drivers without making its
 * private enumeration record part of every driver ABI. */
uint32_t pci_class_code(const device_t *dev) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    if (!info)
        return 0;
    return pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x08) >> 8;
}

uint32_t pci_device_id(const device_t *dev) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    if (!info)
        return 0;
    return ((uint32_t)info->vendor << 16) | info->device;
}

int pci_device_location_segment(const device_t *dev, uint16_t *segment,
                                unsigned *bus, unsigned *slot,
                                unsigned *function) {
    if (!dev || dev->bus != &pci_bus || !dev->plat_data)
        return -ENODEV;
    const pci_dev_info_t *info = (const pci_dev_info_t *)dev->plat_data;
    if (segment) *segment = info->segment;
    if (bus) *bus = info->bus;
    if (slot) *slot = info->dev;
    if (function) *function = info->func;
    return 0;
}

int pci_device_location(const device_t *dev, unsigned *bus,
                        unsigned *slot, unsigned *function) {
    return pci_device_location_segment(dev, NULL, bus, slot, function);
}

int pci_device_find_get(uint16_t segment, uint16_t requester, device_t **out) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    driver_discovery_begin();
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        const pci_dev_info_t *info = &g_pci_slots[i]->info;
        device_t *dev = &g_pci_slots[i]->dev;
        if (g_pci_slots[i]->segment == segment && g_pci_slots[i]->in_use &&
            !device_is_stopping(dev) &&
            ((unsigned)info->bus << 8 | (unsigned)info->dev << 3 | info->func) ==
                requester && device_is_registered(dev)) {
            *out = device_get(dev);
            break;
        }
    }
    driver_discovery_end();
    return *out ? 0 : -ENODEV;
}

static device_t *pci_find_by_id_helper(bool any_segment, uint16_t segment,
                                       uint16_t vendor, uint16_t device,
                                       unsigned index) {
    device_t *found = NULL;
    unsigned seen = 0;
    driver_discovery_begin();
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        pci_dev_info_t *info = &g_pci_slots[i]->info;
        device_t *dev = &g_pci_slots[i]->dev;
        if ((!any_segment && g_pci_slots[i]->segment != segment) ||
            !g_pci_slots[i]->in_use ||
            info->vendor != vendor || info->device != device ||
            device_is_stopping(dev) || !device_is_registered(dev))
            continue;
        if (seen++ != index)
            continue;
        found = device_get(dev);
        break;
    }
    driver_discovery_end();
    return found;
}

device_t *pci_device_find_get_by_id(uint16_t segment, uint16_t vendor,
                                    uint16_t device, unsigned index) {
    return pci_find_by_id_helper(false, segment, vendor, device, index);
}

device_t *pci_device_find_get_any_by_id(uint16_t vendor, uint16_t device,
                                        unsigned index) {
    return pci_find_by_id_helper(true, 0, vendor, device, index);
}

int pci_has_registered_devices(void) {
    int present = 0;
    driver_discovery_begin();
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        device_t *dev = &g_pci_slots[i]->dev;
        if (g_pci_slots[i]->in_use &&
            !device_is_stopping(dev) &&
            device_is_registered(dev)) {
            present = 1;
            break;
        }
    }
    driver_discovery_end();
    return present;
}

int pci_device_scope_get(device_t *client, uint8_t scope_bus, uint8_t first,
                         uint8_t last, device_t **out) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!client || first > last)
        return -EINVAL;
    struct bridge_view {
        device_t *device;
        uint8_t primary, secondary, subordinate;
        bool path;
    };
    unsigned bridge_cap = g_pci_slot_count ? g_pci_slot_count : 1U;
    struct bridge_view *bridges = kcalloc(bridge_cap, sizeof(*bridges));
    if (!bridges)
        return -ENOMEM;
    size_t count = 0;
    const pci_dev_info_t *client_info = NULL;
    int ret = 0;
    driver_discovery_begin();
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        if (!g_pci_slots[i]->in_use ||
            device_is_stopping(&g_pci_slots[i]->dev))
            continue;
        if (&g_pci_slots[i]->dev == client && device_is_registered(client))
            client_info = &g_pci_slots[i]->info;
    }
    if (!client_info) {
        ret = -ENODEV;
        goto done;
    }
    /* Do not silently omit a disappeared/replaced bridge from the route.
     * A different function with the same BDF needs normal bus reconciliation. */
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        if (!g_pci_slots[i]->in_use ||
            g_pci_slots[i]->segment != client_info->segment)
            continue;
        const pci_dev_info_t *info = &g_pci_slots[i]->info;
        uint32_t id = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0);
        if (!device_is_registered(&g_pci_slots[i]->dev) ||
            device_is_stopping(&g_pci_slots[i]->dev) ||
            id != ((uint32_t)info->device << 16 | info->vendor)) {
            ret = -ENODEV;
            goto done;
        }
        uint32_t header = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x0c);
        if (header == ~(uint32_t)0) {
            ret = -EIO;
            goto done;
        }
        if (((header >> 16) & 0x7f) != 1)
            continue;
        if ((pci_class_code(&g_pci_slots[i]->dev) >> 8) != 0x0604) {
            ret = -EOPNOTSUPP;
            goto done;
        }
        uint32_t window = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x18);
        unsigned primary = window & 0xff, secondary = (window >> 8) & 0xff;
        unsigned subordinate = (window >> 16) & 0xff;
        if (!secondary && !subordinate)
            continue; /* Unconfigured bridge, not a route to any bus. */
        if (!secondary || subordinate < secondary || primary != info->bus) {
            ret = -EINVAL;
            goto done;
        }
        bridges[count++] = (struct bridge_view){&g_pci_slots[i]->dev, primary,
                                                secondary, subordinate, false};
    }
    device_t *anchor = NULL, *current = client;
    uint8_t visited[PCI_MAX_BUS] = {0};
    unsigned bus = client_info->bus;
    for (;;) {
        if (visited[bus]) {
            ret = -ELOOP;
            goto done;
        }
        visited[bus] = 1;
        const pci_dev_info_t *info = current->plat_data;
        unsigned devfn = (unsigned)info->dev << 3 | info->func;
        if (bus == scope_bus && devfn >= first && devfn <= last)
            anchor = current;
        struct bridge_view *parent = NULL;
        for (size_t i = 0; i < count; i++) {
            if (bridges[i].secondary != bus)
                continue;
            if (parent) {
                ret = -EBUSY;
                goto done;
            }
            parent = &bridges[i];
        }
        if (!parent)
            break;
        if (client_info->bus < parent->secondary ||
            client_info->bus > parent->subordinate) {
            ret = -EINVAL;
            goto done;
        }
        parent->path = true;
        current = parent->device;
        bus = parent->primary;
    }
    /* Every bridge which decodes the client bus must belong to this path.
     * A wider overlapping sibling is not an alternative valid parent. */
    for (size_t i = 0; i < count; i++)
        if (!bridges[i].path && client_info->bus >= bridges[i].secondary &&
            client_info->bus <= bridges[i].subordinate) {
            ret = -EBUSY;
            goto done;
        }
    if (anchor)
        *out = device_get(anchor);
    if (!*out)
        ret = -ENODEV;
done:
    driver_discovery_end();
    kfree(bridges);
    return ret;
}
/* Resolve the INTx interrupt line for an enumerated PCI function through the
 * platform routing hook (arch_pci_intx_irq).  Returns -1 when the function
 * has no interrupt pin or the platform provides no routing for it; callers
 * must keep their completion-polling fallback in that case. */
int pci_intx_irq(const device_t *dev) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    if (!info)
        return -1;
    uint8_t pin = (uint8_t)(pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x3C) >> 8) & 0x7U;
    if (!pin)
        return -1;
    return arch_pci_intx_irq_segment(info->segment, info->bus, info->dev,
                                     info->func, (int)pin);
}

/* VirtIO modern PCI capability layout (VirtIO 1.0, section 4.1.4.3). */
#define PCI_STATUS_CAP_LIST          0x10U
#define PCI_CAPABILITIES_PTR         0x34U
#define PCI_CAP_ID_VNDR              0x09U
#define VIRTIO_PCI_CAP_COMMON_CFG    1U
#define VIRTIO_PCI_CAP_NOTIFY_CFG    2U
#define VIRTIO_PCI_CAP_ISR_CFG       3U
#define VIRTIO_PCI_CAP_DEVICE_CFG    4U
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG 8U

#define PCOMMON_DEV_FEAT_SEL         0x00U
#define PCOMMON_DEV_FEAT             0x04U
#define PCOMMON_DRV_FEAT_SEL         0x08U
#define PCOMMON_DRV_FEAT             0x0CU
#define PCOMMON_STATUS               0x14U
#define PCOMMON_QUEUE_SEL            0x16U
#define PCOMMON_QUEUE_SIZE           0x18U
#define PCOMMON_QUEUE_ENABLE         0x1CU
#define PCOMMON_QUEUE_MSIX_VECTOR    0x1AU
#define PCOMMON_QUEUE_DESC_LO        0x20U
#define PCOMMON_QUEUE_DESC_HI        0x24U
#define PCOMMON_QUEUE_DRV_LO         0x28U
#define PCOMMON_QUEUE_DRV_HI         0x2CU
#define PCOMMON_QUEUE_DEV_LO         0x30U
#define PCOMMON_QUEUE_DEV_HI         0x34U
#define PCOMMON_QUEUE_NOTIFY_OFF     0x1EU

/* QueueNotifyOff is fixed for the lifetime of the device, but reading it back
 * costs a 16-bit MMIO round trip on every kick -- and the kick is the one
 * register write a virtio driver performs per buffer, so this is a per-packet
 * round trip on virtio-net and a per-request one on virtio-blk.  Cache it per
 * queue index: the first kick for a queue still reads it, and every later one
 * is a bare store to the doorbell.  A queue index outside the cache falls back
 * to the read, so an unusually wide device is slower rather than wrong. */
#define PCI_VIRTIO_NOTIFY_CACHE 8

typedef struct pci_virtio_transport {
    uintptr_t common;
    uintptr_t notify;
    uintptr_t isr;
    uintptr_t config;
    uint32_t notify_multiplier;
    uint16_t type;
    /* Bit i set: notify_off_cache[i] holds queue i's QueueNotifyOff. */
    uint32_t notify_off_cached;
    uint16_t notify_off_cache[PCI_VIRTIO_NOTIFY_CACHE];
    device_t   *device;       /* the function this transport describes */
    unsigned queues_selected;  /* queues given a vector by msix_prepare() */
} pci_virtio_transport_t;


static uint8_t pci_read8(const pci_dev_info_t *info, uint32_t reg) {
    uint32_t word = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, reg & ~3U);
    return (uint8_t)(word >> ((reg & 3U) * 8U));
}

static uint16_t pci_read16(const pci_dev_info_t *info, uint32_t reg) {
    uint32_t word = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, reg & ~3U);
    return (uint16_t)(word >> ((reg & 2U) * 8U));
}

uint8_t pci_cfg_read8(const device_t *dev, uint32_t reg) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    return info ? pci_read8(info, reg) : 0;
}

uint16_t pci_cfg_read16(const device_t *dev, uint32_t reg) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    return info ? pci_read16(info, reg) : 0;
}

uint32_t pci_cfg_read32(const device_t *dev, uint32_t reg) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    return info ? pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, reg) : 0;
}

void pci_cfg_write16(const device_t *dev, uint32_t reg, uint16_t val) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    if (!info)
        return;
    uint32_t offset = reg & ~3U;
    uint32_t word = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, offset);
    /* Command shares a dword with W1C Status: do not replay latched bits. */
    if (offset == 0x04 && !(reg & 2U)) word &= 0xffffU;
    uint32_t shift = (reg & 2U) * 8U;
    word &= ~(0xFFFFU << shift);
    word |= (uint32_t)val << shift;
    pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, offset, word);
}

void pci_cfg_write32(const device_t *dev, uint32_t reg, uint32_t val) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    if (!info)
        return;
    pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, reg, val);
}

/* CONFIG_CAP_WALK_MODEL:
 * - The capability list is a singly linked list of dword-aligned headers, each
 *   byte 0 the capability ID and byte 1 the next offset in its low six bits.
 * - Two guards bound the walk: a hard iteration limit, and the self-loop test
 *   below.  A cycle through two or more entries is not covered by that test,
 *   which is why the limit exists; without it a firmware bug would spin here
 *   with no other work to do. */
#define PCI_CAP_WALK_LIMIT 48

uint8_t pci_find_capability(const device_t *dev, uint8_t cap_id) {
    const pci_dev_info_t *info = dev ? (const pci_dev_info_t *)dev->plat_data : NULL;
    if (!info || !(pci_read16(info, 0x06) & PCI_STATUS_CAP_LIST))
        return 0;

    uint8_t ptr = pci_read8(info, PCI_CAPABILITIES_PTR) & 0xFCU;
    for (int limit = 0; ptr && limit < PCI_CAP_WALK_LIMIT; limit++) {
        uint32_t cap = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, ptr);
        if ((uint8_t)(cap & 0xFFU) == cap_id)
            return ptr;
        uint8_t next = (uint8_t)(cap >> 8) & 0xFCU;
        if (next == ptr)
            break;
        ptr = next;
    }
    return 0;
}

static int pci_match(device_t *dev, const driver_t *drv) {
    if (drv->bus && drv->bus != dev->bus)
        return 0;
    if (!drv->id_table)
        return 0;

    pci_dev_info_t *info = (pci_dev_info_t *)dev->plat_data;
    if (!info)
        return 0;

    for (const device_id_t *id = drv->id_table; id->vendor != 0 || id->device != 0; id++) {
        if ((id->vendor == PCI_ANY_ID || id->vendor == info->vendor) &&
            (id->device == PCI_ANY_ID || id->device == info->device) &&
            (id->subvendor == VENDOR_ANY || id->subvendor == info->subvendor) &&
            (id->subdevice == DEVICE_ANY || id->subdevice == info->subdevice)) {
            dev->matched_id = id;
            return 1;
        }
    }
    return 0;
}

/* The core calls this after a successful driver remove (or failed probe
 * cleanup), before devres/device release.  MSI-X table/Enable and the vector
 * range the PCI core allocated are bus-owned, so they are reclaimed even when
 * a driver's remove path forgot them. */
static void pci_bus_cleanup(device_t *dev)
{
    pci_msix_release(dev);
}

bus_type_t pci_bus = {
    .name  = "pci",
    .match = pci_match,
    .cleanup = pci_bus_cleanup,
};

bus_type_t *get_pci_bus(void) {
    return &pci_bus;
}

static uint64_t pci_bar_size(const pci_dev_info_t *info, int bar,
                             uint32_t bar_lo, uint32_t *bar_flags) {
    uint32_t offset = 0x10U + (uint32_t)bar * 4U;
    uint32_t original_hi = 0;
    pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, offset, 0xFFFFFFFFU);
    uint32_t mask_lo = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, offset);
    uint32_t flags = bar_lo ? bar_lo : mask_lo;
    int is_io = (flags & 1U) != 0;
    int is_64 = !is_io && ((flags & 0x6U) == 0x4U);

    if (bar_flags)
        *bar_flags = flags;
    if (is_64) {
        unsigned header = (pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x0c) >> 16) & 0x7f;
        int count = header == 0 ? 6 : header == 1 ? 2 : 0;
        if (bar + 1 >= count) {
            pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, offset, bar_lo);
            return 0;
        }
        original_hi = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, offset + 4U);
        pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, offset + 4U,
                       0xFFFFFFFFU);
    }
    uint32_t mask_hi = is_64 ?
        pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, offset + 4U) : 0;

    pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, offset, bar_lo);
    if (is_64)
        pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, offset + 4U, original_hi);

    if (is_io)
        return (uint64_t)(~(mask_lo & ~0x3U) + 1U);
    if (!is_64)
        return (uint64_t)(~(mask_lo & ~0xFU) + 1U);
    return ~(((uint64_t)mask_hi << 32) | (mask_lo & ~0xFU)) + 1U;
}

static uint64_t pci_bar_address(const pci_dev_info_t *info, int bar,
                                uint32_t bar_lo, int is_64) {
    uint64_t address = (uint64_t)(bar_lo & ~0xFU);
    if (is_64)
        address |= (uint64_t)pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func,
                                             0x10U + (uint32_t)(bar + 1) * 4U) << 32;
    return address;
}

/* Allocation policy is host-owned.  A reclaimable, segment-namespaced
 * interval list replaces the old monotonic cursor: assigned BARs are released
 * when a function disappears, and arch_pci_mmio_window_for_bus() lets a
 * platform expose one aperture per segment/root port/bridge instead of a
 * single global window. */
struct pci_mmio_interval {
    struct pci_mmio_interval *next;
    uint16_t segment;
    uint64_t start, end;
};
static struct pci_mmio_interval *g_pci_mmio_used;
static mutex_t g_pci_mmio_lock = MUTEX_INIT;

/* Platform/firmware apertures for segments whose BAR window is not the
 * segment-0 host window.  Registration happens during bring-up; lookup runs
 * from BAR planning, so both are serialized. */
typedef struct pci_segment_aperture {
    uint16_t segment;
    uint64_t base, length;
    uint8_t in_use;
} pci_segment_aperture_t;
static pci_segment_aperture_t g_pci_apertures[PCI_MAX_SEGMENTS];
static mutex_t g_pci_aperture_lock = MUTEX_INIT;

int pci_mmio_aperture_register(uint16_t segment, uint64_t base,
                               uint64_t length)
{
    if (!length || length - 1U > ~(uint64_t)0 - base)
        return -EINVAL;
    mutex_lock(&g_pci_aperture_lock);
    pci_segment_aperture_t *slot = NULL;
    for (unsigned i = 0; i < PCI_MAX_SEGMENTS; i++) {
        if (g_pci_apertures[i].in_use) {
            if (g_pci_apertures[i].segment == segment) {
                mutex_unlock(&g_pci_aperture_lock);
                return -EEXIST;
            }
        } else if (!slot) {
            slot = &g_pci_apertures[i];
        }
    }
    if (!slot) {
        mutex_unlock(&g_pci_aperture_lock);
        return -ENOSPC;
    }
    *slot = (pci_segment_aperture_t){
        .segment = segment, .base = base, .length = length, .in_use = 1,
    };
    klog_event(KLOG_INFO, "PCI", "segment %u MMIO aperture 0x%llx..0x%llx\n", segment,
               (unsigned long long)base,
               (unsigned long long)(base + length - 1U));
    mutex_unlock(&g_pci_aperture_lock);
    return 0;
}

int pci_mmio_aperture_lookup(uint16_t segment, uint64_t *base,
                             uint64_t *length)
{
    if (!base || !length)
        return -EINVAL;
    int rc = -ENOENT;
    mutex_lock(&g_pci_aperture_lock);
    for (unsigned i = 0; i < PCI_MAX_SEGMENTS; i++) {
        if (!g_pci_apertures[i].in_use ||
            g_pci_apertures[i].segment != segment)
            continue;
        *base = g_pci_apertures[i].base;
        *length = g_pci_apertures[i].length;
        rc = 0;
        break;
    }
    mutex_unlock(&g_pci_aperture_lock);
    return rc;
}

/* Default: a registered segment aperture (or the segment-0 host window),
 * intersected with the narrowest bridge window that decodes the bus.  An
 * unregistered nonzero segment fails closed instead of aliasing segment 0. */
__attribute__((weak)) int
arch_pci_mmio_window_for_bus(uint16_t segment, int bus,
                             uint64_t *base, uint64_t *length)
{
    uint64_t host_base = 0, host_length = 0;
    int rc;
    if (segment) {
        rc = pci_mmio_aperture_lookup(segment, &host_base, &host_length);
        /* A nonzero segment without a registered aperture has no safe
         * window; fail closed instead of aliasing segment 0. */
        if (rc)
            return -EOPNOTSUPP;
    } else {
        rc = arch_pci_mmio_window(&host_base, &host_length);
        if (rc)
            return rc;
    }
    if (!host_length)
        return -ENOSPC;
    uint64_t bridge_base = 0, bridge_length = 0;
    rc = pci_bridge_mmio_window(segment, bus, host_base, host_length,
                                pci_ecam_read_seg, &bridge_base,
                                &bridge_length);
    if (rc == -ENODEV) {
        *base = host_base;
        *length = host_length;
        return 0;
    }
    if (rc)
        return rc;
    uint64_t start = host_base > bridge_base ? host_base : bridge_base;
    uint64_t host_end = host_base + host_length - 1U;
    uint64_t bridge_end = bridge_base + bridge_length - 1U;
    uint64_t end = host_end < bridge_end ? host_end : bridge_end;
    if (start > end)
        return -ENOSPC;
    *base = start;
    *length = end - start + 1U;
    return 0;
}

static int pci_mmio_find_locked(uint16_t segment, uint64_t start,
                                uint64_t end, uint64_t *busy_end)
{
    for (struct pci_mmio_interval *it = g_pci_mmio_used; it; it = it->next)
        if (it->segment == segment && start <= it->end && it->start <= end) {
            if (busy_end)
                *busy_end = it->end;
            return 1;
        }
    return 0;
}

static int pci_mmio_reserve_locked(uint16_t segment, uint64_t start,
                                   uint64_t size)
{
    struct pci_mmio_interval *node = kmalloc(sizeof(*node));
    if (!node)
        return -ENOMEM;
    node->segment = segment;
    node->start = start;
    node->end = start + size - 1U;
    struct pci_mmio_interval **at = &g_pci_mmio_used;
    while (*at && (*at)->start < node->start)
        at = &(*at)->next;
    node->next = *at;
    *at = node;
    return 0;
}

static void pci_mmio_release(uint16_t segment, uint64_t start, uint64_t size)
{
    if (!size)
        return;
    uint64_t end = start + size - 1U;
    mutex_lock(&g_pci_mmio_lock);
    for (struct pci_mmio_interval **at = &g_pci_mmio_used; *at;
         at = &(*at)->next) {
        if ((*at)->segment == segment && (*at)->start == start &&
            (*at)->end == end) {
            struct pci_mmio_interval *dead = *at;
            *at = dead->next;
            kfree(dead);
            break;
        }
    }
    mutex_unlock(&g_pci_mmio_lock);
}

static void pci_mmio_release_bars(pci_dev_info_t *info)
{
    if (!info)
        return;
    for (int bar = 0; bar < 6; bar++) {
        if (!(info->bar_host_mask & (1U << bar)))
            continue;
        pci_mmio_release(info->segment, info->bar[bar], info->bar_size[bar]);
        info->bar_host_mask &= ~(1U << bar);
    }
}

int pci_bridge_mmio_window(uint16_t segment, int bus, uint64_t host_base,
                           uint64_t host_length, pci_config_read32_fn read,
                           uint64_t *base, uint64_t *length)
{
    if (!read || !base || !length || !host_length ||
        host_length > ~(uint64_t)0 - host_base)
        return -EINVAL;
    uint64_t best_base = 0, best_length = 0;
    int best_secondary = -1;
    for (int b = 0; b < 256; b++) {
        for (int dev = 0; dev < 32; dev++) {
            for (int func = 0; func < 8; func++) {
                uint32_t id = read(segment, b, dev, func, 0);
                if (id == 0xffffffffU || id == 0)
                    continue;
                uint32_t header = read(segment, b, dev, func, 0x0c);
                if (((header >> 16) & 0x7fU) != 1U)
                    continue;
                uint32_t buses = read(segment, b, dev, func, 0x18);
                unsigned secondary = (buses >> 8) & 0xffU;
                unsigned subordinate = (buses >> 16) & 0xffU;
                if (secondary == 0 || subordinate < secondary ||
                    (unsigned)bus < secondary || (unsigned)bus > subordinate)
                    continue;
                if ((int)secondary <= best_secondary)
                    continue;

                uint32_t pf_reg = read(segment, b, dev, func, 0x24);
                uint32_t mem_reg = read(segment, b, dev, func, 0x20);
                uint64_t host_end = host_base + host_length - 1U;
                uint64_t window_base = 0, window_end = 0;

                if (pf_reg != 0xffffffffU) {
                    uint32_t pf_lo = pf_reg & 0xffffU;
                    uint32_t pf_lim = pf_reg >> 16;
                    uint64_t pf_base = ((uint64_t)(pf_lo & 0xfff0U)) << 16;
                    uint64_t pf_end =
                        (((uint64_t)(pf_lim & 0xfff0U)) << 16) | 0xfffffU;
                    if ((pf_lo & 0xfU) == 0x1U) { /* 64-bit prefetchable window */
                        pf_base |= (uint64_t)read(segment, b, dev, func, 0x28)
                                   << 32;
                        pf_end |= (uint64_t)read(segment, b, dev, func, 0x2c)
                                  << 32;
                    }
                    if (pf_base && pf_end >= pf_base &&
                        pf_base >= host_base && pf_end <= host_end) {
                        window_base = pf_base;
                        window_end = pf_end;
                    }
                }
                if (!window_base && mem_reg != 0xffffffffU) {
                    uint32_t mem_base = mem_reg & 0xffffU;
                    uint32_t mem_lim = mem_reg >> 16;
                    uint64_t mb = ((uint64_t)(mem_base & 0xfff0U)) << 16;
                    uint64_t me =
                        (((uint64_t)(mem_lim & 0xfff0U)) << 16) | 0xfffffU;
                    if (mb && me >= mb && mb >= host_base && me <= host_end) {
                        window_base = mb;
                        window_end = me;
                    }
                }
                if (!window_base)
                    continue;
                best_base = window_base;
                best_length = window_end - window_base + 1U;
                best_secondary = (int)secondary;
            }
        }
    }
    if (!best_length)
        return -ENODEV;
    *base = best_base;
    *length = best_length;
    return 0;
}

static int pci_bar_is_virtio_shm_cap(const pci_dev_info_t *info, int bar)
{
    if (!info || info->vendor != 0x1AF4U || bar < 0 || bar >= 6)
        return 0;
    uint32_t status =
        pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x04U) >> 16;
    if (!(status & 0x0010U))
        return 0;
    uint8_t ptr = pci_read8(info, PCI_CAPABILITIES_PTR) & 0xFCU;
    for (int limit = 0; ptr && limit < 48; limit++) {
        uint32_t cap = pci_ecam_read_seg(info->segment, info->bus, info->dev,
                                         info->func, ptr);
        uint8_t cap_id = (uint8_t)cap;
        uint8_t next = (uint8_t)(cap >> 8) & 0xFCU;
        if (cap_id == PCI_CAP_ID_VNDR) {
            uint8_t cap_length = (uint8_t)(cap >> 16);
            uint8_t cfg_type = (uint8_t)(cap >> 24);
            uint8_t cap_bar = pci_read8(info, (uint32_t)ptr + 4U);
            if (cfg_type == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG &&
                cap_length >= 24U && cap_bar == (uint8_t)bar)
                return 1;
        }
        ptr = next;
    }
    return 0;
}

static int pci_bar_is_on_demand_virtio_shm(int is_virtio_shm, uint64_t base,
                                           uint64_t size, int is_64, int is_pref)
{
    /* Confirmed VirtIO SHARED_MEMORY_CFG 64-bit prefetchable BARs (e.g.
     * VirtIO-GPU Venus hostmem) are mapped on-demand into userspace via
     * mm_mmap_physical_owned() rather than eagerly mapped into the kernel's
     * fixed MMIO virtual window.  All other PCI BARs keep the normal
     * arch_pci_bar_reachable() check. */
    return is_virtio_shm && is_64 && is_pref &&
           base < (1ULL << 46) && size <= (1ULL << 46) - base;
}

static int pci_allocate_mmio_flags(uint16_t segment, int bus, uint64_t size,
                                   int is_64, int is_pref, int is_virtio_shm,
                                   uint64_t *address)
{
    uint64_t base, length;
    int rc = arch_pci_mmio_window_for_bus(segment, bus, &base, &length);
    if (rc)
        return rc;
    if (!size || !length || length > (~(uint64_t)0) - base)
        return -ERANGE;
    uint64_t cursor = base;
    unsigned attempts = 0;
    for (;;) {
        if (++attempts > g_pci_slot_count * 12U + 64U)
            return -ENOSPC;
        if (cursor > (~(uint64_t)0) - (size - 1U))
            return -ERANGE;
        uint64_t aligned = (cursor + size - 1U) & ~(size - 1U);
        if (aligned < base || aligned > base + length ||
            size > base + length - aligned ||
            (!is_64 && (aligned > (~(uint32_t)0) ||
                        size - 1U > (~(uint32_t)0) - aligned)))
            return -ERANGE;
        uint64_t end = aligned + size - 1U;
        uint64_t busy_end = 0;

        mutex_lock(&g_pci_mmio_lock);
        if (pci_mmio_find_locked(segment, aligned, end, &busy_end)) {
            mutex_unlock(&g_pci_mmio_lock);
            if (busy_end == ~(uint64_t)0)
                return -ERANGE;
            cursor = busy_end + 1U;
            continue;
        }
        /* Avoid every published firmware BAR, even when no driver has bound
         * that function yet.  This keeps firmware routing intact. */
        uint64_t next = end;
        for (unsigned slot = 0; slot < g_pci_slot_count; slot++) {
            if (!g_pci_slots[slot]->in_use)
                continue;
            const pci_dev_info_t *info = &g_pci_slots[slot]->info;
            if (info->segment != segment)
                continue;
            for (int i = 0; i < 6; i++) {
                uint64_t bar = info->bar[i], bar_size = info->bar_size[i];
                if (info->bar_io[i] || !bar || !bar_size)
                    continue;
                if (bar_size - 1U > (~(uint64_t)0) - bar) {
                    mutex_unlock(&g_pci_mmio_lock);
                    return -ERANGE;
                }
                uint64_t bar_end = bar + bar_size - 1U;
                if (aligned <= bar_end && bar <= end) {
                    if (bar_end == (~(uint64_t)0)) {
                        mutex_unlock(&g_pci_mmio_lock);
                        return -ERANGE;
                    }
                    if (bar_end + 1U > next)
                        next = bar_end + 1U;
                }
            }
        }
        mutex_unlock(&g_pci_mmio_lock);
        if (next != end) {
            /* next is already the first byte past the highest published BAR
             * (end is inclusive), so do not skip an extra byte before the
             * alignment step: that both misaligned the result and could walk
             * past a usable 0x1000 slot. */
            cursor = next;
            continue;
        }

        resource_t candidate = {
            .type = RES_MMIO, .start = aligned, .end = end};
        rc = driver_resource_check_range(NULL, &candidate, &busy_end);
        if (rc == -EBUSY) {
            if (busy_end == ~(uint64_t)0)
                return -ERANGE;
            cursor = busy_end + 1U;
            continue;
        }
        if (rc)
            return rc;
        if (!pci_bar_is_on_demand_virtio_shm(is_virtio_shm, aligned, size,
                                             is_64, is_pref) &&
            !arch_pci_bar_reachable(aligned, size))
            return -ERANGE;

        mutex_lock(&g_pci_mmio_lock);
        rc = pci_mmio_reserve_locked(segment, aligned, size);
        mutex_unlock(&g_pci_mmio_lock);
        if (rc)
            return rc;
        *address = aligned;
        return 0;
    }
}

#if defined(CONFIG_PCI_APERTURE_TEST) || !defined(A20_KERNEL_BUILD)
static int pci_allocate_mmio(uint16_t segment, int bus, uint64_t size,
                             int is_64, uint64_t *address)
{
    return pci_allocate_mmio_flags(segment, bus, size, is_64, 0, 0, address);
}

int pci_mmio_allocate_for_test(uint16_t segment, uint64_t size, int is_64,
                               uint64_t *address)
{
    return pci_allocate_mmio(segment, 0, size, is_64, address);
}

void pci_mmio_release_for_test(uint16_t segment, uint64_t address,
                               uint64_t size)
{
    pci_mmio_release(segment, address, size);
}
#endif

static int pci_assign_bars_locked(device_t *dev, int bus_master) {
    pci_dev_info_t *info = dev ? dev->plat_data : NULL;
    if (!info || dev->bus != &pci_bus || !dev->res)
        return -ENODEV;

    unsigned header =
        (pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x0c) >> 16) & 0x7f;
    int bar_count = header == 0 ? 6 : header == 1 ? 2 : 0;
    if (!bar_count)
        return -EOPNOTSUPP;

    /* BAR sizing writes all ones into the BAR.  Disable address decoding
     * while doing that, as required by PCI, then restore it below. */
    uint32_t command =
        pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, 0x04) & 0xffffU;
    uint32_t original_command = command;
    pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04, command & ~0x7U);

    /* Build and validate the entire assignment before moving any BAR or
     * publishing partial metadata. Failed planning may consume the monotonic
     * host cursor, but leaves all BARs/resources and the command unchanged. */
    pci_dev_info_t planned = *info;
    planned.bar_host_mask = info->bar_host_mask;
    memset(planned.bar, 0, sizeof(planned.bar));
    memset(planned.bar_size, 0, sizeof(planned.bar_size));
    memset(planned.bar_io, 0, sizeof(planned.bar_io));
    resource_t resources[7] = {0};
    uint32_t bar_values[6] = {0};
    unsigned rewrite = 0;

    int res_count = 0;
    for (int bar = 0; bar < 6; bar++)
        planned.bar_resource[bar] = -1;
    for (int bar = 0; bar < bar_count; bar++) {
        uint32_t offset = 0x10U + (uint32_t)bar * 4U;
        uint32_t bar_lo =
            pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, offset);
        if (bar_lo == 0xFFFFFFFFU)
            continue;

        uint32_t bar_flags = 0;
        uint64_t size = pci_bar_size(info, bar, bar_lo, &bar_flags);
        if (!size && bar_lo == 0)
            continue;
        if (!size || (size & (size - 1U)) != 0) {
            klog_event(KLOG_ERR, "PCI", "%02x:%02x.%x BAR%d invalid size 0x%lx (raw=0x%x)\n",
                       info->bus, info->dev, info->func, bar, (unsigned long)size,
                       bar_lo);
            pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04,
                           original_command);
            return -1;
        }

        int is_io = (bar_flags & 1U) != 0;
        int is_64 = !is_io && ((bar_flags & 0x6U) == 0x4U);
        int is_pref = !is_io && ((bar_flags & 0x8U) != 0);
        uint64_t addr = is_io ? (bar_lo & ~0x3U)
                              : pci_bar_address(info, bar, bar_lo, is_64);

        /* A platform reachability hook may create a CPU MMIO alias. Reject
         * protected storage/foreign claims BEFORE calling it, including when
         * hardware BAR contents changed since the enumeration snapshot. */
        if (addr) {
            if (size - 1U > (~(uint64_t)0) - addr) {
                pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04,
                               original_command);
                return -ERANGE;
            }
            resource_t existing = {.type = is_io ? RES_IOPORT : RES_MMIO,
                                   .start = addr, .end = addr + size - 1U};
            int rc = driver_resource_check_claims(dev, &existing);
            if (rc) {
                pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04,
                               original_command);
                return rc;
            }
        }

        int is_virtio_shm = !is_io && is_64 && is_pref &&
                            pci_bar_is_virtio_shm_cap(info, bar);

        if (!is_io && (!addr ||
                       (!pci_bar_is_on_demand_virtio_shm(is_virtio_shm, addr,
                                                         size, is_64, is_pref) &&
                        !arch_pci_bar_reachable(addr, size)))) {
            uint64_t aligned;
            int rc = pci_allocate_mmio_flags(info->segment, info->bus, size,
                                             is_64, is_pref, is_virtio_shm,
                                             &aligned);
            if (rc) {
                klog_event(KLOG_ERR, "PCI", "%02x:%02x.%x BAR%d has no usable host MMIO "
                           "allocation: %d\n",
                           info->bus, info->dev, info->func, bar, rc);
                pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04,
                               original_command);
                return rc;
            }
            rewrite |= 1U << bar;
            planned.bar_host_mask |= 1U << bar;
            bar_values[bar] = (uint32_t)(aligned | (bar_flags & 0xFU));
            if (is_64) {
                rewrite |= 1U << (bar + 1);
                planned.bar_host_mask |= 1U << (bar + 1);
                bar_values[bar + 1] = (uint32_t)(aligned >> 32);
            }
            addr = aligned;
        }
        if (size - 1U > (~(uint64_t)0) - addr) {
            pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04,
                           original_command);
            return -ERANGE;
        }

        if (addr && res_count < 6) {
            resources[res_count].type = is_io ? RES_IOPORT : RES_MMIO;
            resources[res_count].start = addr;
            resources[res_count].end = addr + size - 1U;
            resources[res_count].flags =
                is_io
                    ? 0
                    : (is_64 ? IORESOURCE_MMIO_64BIT : IORESOURCE_MMIO_32BIT) |
                          ((bar_flags & 8U) ? IORESOURCE_PREFETCH : 0);
            int rc = driver_resource_check_claims(dev, &resources[res_count]);
            if (rc) {
                pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04,
                               original_command);
                return rc;
            }
            planned.bar_resource[bar] = res_count;
            res_count++;
            if (is_io)
                command |= 1U;
        }
        planned.bar[bar] = addr;
        planned.bar_size[bar] = size;
        planned.bar_io[bar] = is_io;
        if (is_64)
            bar++;
    }

    command |= 0x2U; /* PCI_COMMAND_MEMORY */
    if (bus_master)
        command |= 0x4U;
    else
        command &= ~0x4U;
    /* Only a host-routed driver IRQ is a usable resource. The PCI Interrupt
     * Line byte is firmware metadata, never an architecture IRQ identifier. */
    int irq = pci_intx_irq(dev);
    if (irq >= 0 && res_count < 7) {
        resources[res_count].type = RES_IRQ;
        resources[res_count].start = (uint32_t)irq;
        resources[res_count].end = (uint32_t)irq;
        resources[res_count].flags = IORESOURCE_IRQ_LEVEL;
        res_count++;
    }
    for (int bar = 0; bar < bar_count; bar++)
        if (rewrite & (1U << bar))
            pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x10U + bar * 4U,
                           bar_values[bar]);
    memcpy(dev->res, resources, sizeof(resources));
    *info = planned;
    dev->res_count = res_count;
    pci_ecam_write_seg(info->segment, info->bus, info->dev, info->func, 0x04, command);
    return 0;
}

static int pci_assign_bars(device_t *dev, int bus_master) {
    driver_discovery_begin();
    int ret = pci_assign_bars_locked(dev, bus_master);
    driver_discovery_end();
    return ret;
}

int pci_enable_and_assign_bars(device_t *dev) {
    return pci_assign_bars(dev, 1);
}

resource_t *pci_get_bar_resource(device_t *dev, unsigned int bar) {
    pci_dev_info_t *info = dev ? (pci_dev_info_t *)dev->plat_data : NULL;
    if (!info || bar >= ARRAY_SIZE(info->bar_resource))
        return NULL;
    int resource = info->bar_resource[bar];
    if (resource < 0 || resource >= dev->res_count)
        return NULL;
    return &dev->res[resource];
}

void *pci_map_bar(device_t *dev, unsigned int bar) {
    return device_map_resource(dev, pci_get_bar_resource(dev, bar));
}

static int pci_user_device_populate_locked(struct pci_slot *slot,
                                           pci_user_device_info_t *out)
{
    if (!slot || !slot->in_use || !out)
        return -1;
    pci_dev_info_t *info = &slot->info;
    device_t *native = &slot->dev;
    if (device_is_stopping(native) || !device_is_registered(native))
        return -1;
    /* A lookup must not resize BARs, rewrite resources or clear BME on a
     * live kernel/user binding. Unowned devices retain the legacy setup
     * path until their service explicitly takes ownership. */
    bool owned = native->drv || native->user_owned;
    if ((!owned && pci_assign_bars(native, 0) != 0) ||
        !info->bar[0] || !info->bar_size[0])
        return -1;
    out->vendor = info->vendor;
    out->device = info->device;
    out->devid = ((uint16_t)info->bus << 8) |
                 ((uint16_t)info->dev << 3) | info->func;
    int irq = -1;
    if (owned) {
        for (int r = 0; r < native->res_count; r++)
            if (native->res[r].type == RES_IRQ) { irq = (int)native->res[r].start; break; }
    } else irq = pci_intx_irq(native);
    out->irq = irq < 0 ? 0xffffu : (uint16_t)irq;
    out->bar0_phys = info->bar[0];
    out->bar0_size = info->bar_size[0];
    return 0;
}

static int pci_user_device_find_index_locked(bool any_segment, uint16_t segment,
                               uint16_t vendor, uint16_t device,
                               unsigned index, pci_user_device_info_t *out,
                               uint16_t *out_segment)
{
    if (!out)
        return -1;
    unsigned seen = 0;
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        pci_dev_info_t *info = &g_pci_slots[i]->info;
        if (!g_pci_slots[i]->in_use || device_is_stopping(&g_pci_slots[i]->dev) ||
            !device_is_registered(&g_pci_slots[i]->dev) ||
            !pci_user_function_matches(info->segment, info->vendor,
                                       info->device,
                                       any_segment ? info->segment : segment,
                                       vendor, device))
            continue;
        if (seen++ != index)
            continue;
        if (pci_user_device_populate_locked(g_pci_slots[i], out) != 0)
            return -1;
        if (out_segment)
            *out_segment = info->segment;
        return 0;
    }
    return -1;
}

int pci_user_device_prepare(device_t *dev, pci_user_device_info_t *out)
{
    if (!dev || dev->bus != &pci_bus || !out)
        return -1;
    driver_discovery_begin();
    int ret = -1;
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        if (&g_pci_slots[i]->dev == dev) {
            ret = pci_user_device_populate_locked(g_pci_slots[i], out);
            break;
        }
    }
    driver_discovery_end();
    return ret;
}

int pci_user_device_find_index_segment(uint16_t segment, uint16_t vendor,
                                       uint16_t device, unsigned index,
                                       pci_user_device_info_t *out) {
    driver_discovery_begin();
    int ret = pci_user_device_find_index_locked(false, segment, vendor, device,
                                                index, out, NULL);
    driver_discovery_end();
    return ret;
}

int pci_user_device_find_any(uint16_t vendor, uint16_t device,
                             pci_user_device_info_t *out,
                             uint16_t *out_segment) {
    driver_discovery_begin();
    int ret = pci_user_device_find_index_locked(true, 0, vendor, device, 0,
                                                out, out_segment);
    driver_discovery_end();
    return ret;
}

int pci_user_device_find_index(uint16_t vendor, uint16_t device,
                               unsigned index, pci_user_device_info_t *out) {
    return pci_user_device_find_index_segment(0, vendor, device, index, out);
}

int pci_user_device_find(uint16_t vendor, uint16_t device,
                         pci_user_device_info_t *out)
{
    return pci_user_device_find_index(vendor, device, 0, out);
}

/* The legacy udriver ABI authorizes a BAR by physical address.  Resolve that
 * address back to the owning function instead of keeping a vendor/device or
 * slot table in udriver.c.  A kernel-bound function is not user-mappable; the
 * capability path (device_cap_open_pci) enforces the same rule. */
int pci_user_device_find_bar(uint64_t physical, pci_user_device_info_t *out)
{
    if (!out)
        return -1;
    driver_discovery_begin();
    int ret = -1;
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        pci_dev_info_t *info = &g_pci_slots[i]->info;
        device_t *native = &g_pci_slots[i]->dev;
        /* The legacy udriver ABI carries no segment; never authorize its
         * BAR-by-physical-address path from a different domain. */
        if (!g_pci_slots[i]->in_use || info->segment ||
            device_is_stopping(native) || !device_is_registered(native) ||
            !info->bar[0] || !info->bar_size[0])
            continue;
        if (physical < info->bar[0] ||
            physical - info->bar[0] >= info->bar_size[0])
            continue;
        if (native->drv && !native->user_owned)
            break;
        out->vendor = info->vendor;
        out->device = info->device;
        out->devid = ((uint16_t)info->bus << 8) |
                     ((uint16_t)info->dev << 3) | info->func;
        int irq = -1;
        if (native->drv || native->user_owned) {
            for (int r = 0; r < native->res_count; r++)
                if (native->res[r].type == RES_IRQ) {
                    irq = (int)native->res[r].start;
                    break;
                }
        } else {
            irq = pci_intx_irq(native);
        }
        out->irq = irq < 0 ? 0xffffu : (uint16_t)irq;
        out->bar0_phys = info->bar[0];
        out->bar0_size = info->bar_size[0];
        ret = 0;
        break;
    }
    driver_discovery_end();
    return ret;
}

int pci_user_device_bus_master_segment(uint16_t segment, uint16_t devid,
                                       int enable)
{
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        pci_dev_info_t *info = &g_pci_slots[i]->info;
        if (!g_pci_slots[i]->in_use ||
            !pci_user_requester_matches(info->segment, info->bus, info->dev,
                                        info->func, segment, devid))
            continue;
        uint8_t bus = (uint8_t)(devid >> 8);
        uint8_t dev = (uint8_t)((devid >> 3) & 0x1f);
        uint8_t func = (uint8_t)(devid & 0x7);
        uint32_t command =
            pci_ecam_read_seg(segment, bus, dev, func, 0x04) & 0xffffu;
        if (command == 0xffffu)
            return -1;
        if (enable)
            command |= 0x4u;
        else
            command &= ~0x4u;
        pci_ecam_write_seg(segment, bus, dev, func, 0x04, command);
        return 0;
    }
    return -1;
}

int pci_user_device_bus_master(uint16_t devid, int enable)
{
    return pci_user_device_bus_master_segment(0, devid, enable);
}

static uint32_t pci_virtio_read32(virtio_transport_t *transport, uint32_t off) {
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)transport->priv;
    if (!vt)
        return 0;

    switch (off) {
    case VIRTIO_MMIO_MAGIC: return 0x74726976U;
    case VIRTIO_MMIO_VERSION: return 2U;
    case VIRTIO_MMIO_DEVICE_ID: return vt->type;
    case VIRTIO_MMIO_DEVICE_FEATURES: return readl((const volatile void *)(vt->common + PCOMMON_DEV_FEAT));
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL: return readl((const volatile void *)(vt->common + PCOMMON_DEV_FEAT_SEL));
    case VIRTIO_MMIO_DRIVER_FEATURES: return readl((const volatile void *)(vt->common + PCOMMON_DRV_FEAT));
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL: return readl((const volatile void *)(vt->common + PCOMMON_DRV_FEAT_SEL));
    case VIRTIO_MMIO_QUEUE_NUM_MAX: return readw((const volatile void *)(vt->common + PCOMMON_QUEUE_SIZE));
    case VIRTIO_MMIO_QUEUE_READY: return readw((const volatile void *)(vt->common + PCOMMON_QUEUE_ENABLE));
    case VIRTIO_MMIO_STATUS: return readb((const volatile void *)(vt->common + PCOMMON_STATUS));
    case VIRTIO_MMIO_QUEUE_DESC_LOW: return readl((const volatile void *)(vt->common + PCOMMON_QUEUE_DESC_LO));
    case VIRTIO_MMIO_QUEUE_DESC_HIGH: return readl((const volatile void *)(vt->common + PCOMMON_QUEUE_DESC_HI));
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW: return readl((const volatile void *)(vt->common + PCOMMON_QUEUE_DRV_LO));
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH: return readl((const volatile void *)(vt->common + PCOMMON_QUEUE_DRV_HI));
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW: return readl((const volatile void *)(vt->common + PCOMMON_QUEUE_DEV_LO));
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH: return readl((const volatile void *)(vt->common + PCOMMON_QUEUE_DEV_HI));
    case VIRTIO_MMIO_INTERRUPT_STATUS: return vt->isr ? readb((const volatile void *)vt->isr) : 0;
    default:
        if (off >= VIRTIO_MMIO_CONFIG && vt->config)
            return readl((const volatile void *)(vt->config + off - VIRTIO_MMIO_CONFIG));
        return 0;
    }
}

static uint8_t pci_virtio_read8(virtio_transport_t *transport, uint32_t off) {
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)transport->priv;
    if (!vt)
        return 0;
    if (off >= VIRTIO_MMIO_CONFIG && vt->config)
        return readb((const volatile void *)(vt->config + off - VIRTIO_MMIO_CONFIG));
    return (uint8_t)(pci_virtio_read32(transport, off & ~3U) >> ((off & 3U) * 8U));
}

static void pci_virtio_write8(virtio_transport_t *transport, uint32_t off,
                              uint8_t value) {
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)transport->priv;
    if (!vt)
        return;
    if (off >= VIRTIO_MMIO_CONFIG && vt->config)
        writeb(value, (volatile void *)(vt->config + off - VIRTIO_MMIO_CONFIG));
}

static void pci_virtio_write32(virtio_transport_t *transport, uint32_t off,
                               uint32_t value) {
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)transport->priv;
    if (!vt)
        return;

    switch (off) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL: writel(value, (volatile void *)(vt->common + PCOMMON_DEV_FEAT_SEL)); break;
    case VIRTIO_MMIO_DRIVER_FEATURES: writel(value, (volatile void *)(vt->common + PCOMMON_DRV_FEAT)); break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL: writel(value, (volatile void *)(vt->common + PCOMMON_DRV_FEAT_SEL)); break;
    case VIRTIO_MMIO_STATUS: writeb((uint8_t)value, (volatile void *)(vt->common + PCOMMON_STATUS)); break;
    case VIRTIO_MMIO_QUEUE_SEL: writew((uint16_t)value, (volatile void *)(vt->common + PCOMMON_QUEUE_SEL)); break;
    case VIRTIO_MMIO_QUEUE_NUM: writew((uint16_t)value, (volatile void *)(vt->common + PCOMMON_QUEUE_SIZE)); break;
    case VIRTIO_MMIO_QUEUE_READY: writew((uint16_t)value, (volatile void *)(vt->common + PCOMMON_QUEUE_ENABLE)); break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW: writel(value, (volatile void *)(vt->common + PCOMMON_QUEUE_DESC_LO)); break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH: writel(value, (volatile void *)(vt->common + PCOMMON_QUEUE_DESC_HI)); break;
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW: writel(value, (volatile void *)(vt->common + PCOMMON_QUEUE_DRV_LO)); break;
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH: writel(value, (volatile void *)(vt->common + PCOMMON_QUEUE_DRV_HI)); break;
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW: writel(value, (volatile void *)(vt->common + PCOMMON_QUEUE_DEV_LO)); break;
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH: writel(value, (volatile void *)(vt->common + PCOMMON_QUEUE_DEV_HI)); break;
    case VIRTIO_MMIO_QUEUE_NOTIFY: {
        uint16_t qidx = (uint16_t)value;
        uint16_t notify_off;
        if (qidx < PCI_VIRTIO_NOTIFY_CACHE &&
            (vt->notify_off_cached & (1U << qidx))) {
            notify_off = vt->notify_off_cache[qidx];
        } else {
            /* Select only to discover the immutable per-queue offset. A
             * cached kick needs just the doorbell, which KVM can handle via
             * ioeventfd without emulating the common-config register. */
            writew(qidx, (volatile void *)(vt->common + PCOMMON_QUEUE_SEL));
            notify_off = readw((const volatile void *)(vt->common +
                           PCOMMON_QUEUE_NOTIFY_OFF));
            if (qidx < PCI_VIRTIO_NOTIFY_CACHE) {
                vt->notify_off_cache[qidx] = notify_off;
                vt->notify_off_cached |= 1U << qidx;
            }
        }
        writew((uint16_t)value, (volatile void *)(vt->notify +
               (uintptr_t)notify_off * vt->notify_multiplier));
        break;
    }
    default:
        if (off >= VIRTIO_MMIO_CONFIG && vt->config)
            writel(value, (volatile void *)(vt->config + off - VIRTIO_MMIO_CONFIG));
        break;
    }
}

/* Weak default: platforms without wired PCI INTx routing return -1 and the
 * virtio transports keep completion polling.  Overridden by loongarch64. */
int __attribute__((weak)) arch_pci_intx_irq(int bus, int dev, int func, int pin)
{
    (void)bus;
    (void)dev;
    (void)func;
    (void)pin;
    return -1;
}

int __attribute__((weak)) arch_pci_intx_irq_segment(uint16_t segment, int bus,
                                                    int dev, int func, int pin)
{
    /* Legacy platform INTx routers cover segment 0 only; fail closed instead
     * of aliasing another domain's BDF onto segment 0. */
    if (segment)
        return -1;
    return arch_pci_intx_irq(bus, dev, func, pin);
}

static void pci_virtio_msix_clear_queues(pci_virtio_transport_t *vt)
{
    while (vt->queues_selected) {
        writew((uint16_t)--vt->queues_selected,
               (volatile void *)(vt->common + PCOMMON_QUEUE_SEL));
        writew(UINT16_MAX, (volatile void *)(vt->common + PCOMMON_QUEUE_MSIX_VECTOR));
    }
}

/* Message-signalled interrupts for one virtio function.  Queue i is bound to
 * vector msix_base + i, which is the whole point of MSI-X over a shared INTx
 * line: one queue no longer contends with another for the same line. */
static int pci_virtio_msix_prepare(virtio_transport_t *t, unsigned vectors)
{
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)t->priv;
    device_t *dev = vt->device;
    if (!dev)
        return -EINVAL;

    /* The driver requires one independently deliverable vector per queue. */
    int r = pci_msix_enable(dev, vectors);
    if (r) {
        klog_event(KLOG_INFO, "VIRTIO-PCI", "%s: MSI-X unavailable (%d); using legacy "
                   "interrupts\n", dev->name, r);
        return r;
    }

    int base = 0;
    r = pci_msix_alloc_vectors(dev, vectors, &base);
    if (r < 0) {
        pci_msix_disable(dev);
        return r;
    }

    for (unsigned i = 0; i < vectors; i++) {
        r = pci_msix_program_vector(dev, i, (uint32_t)(base + (int)i));
        if (r)
            goto fail;
        /* queue_msix_vector lives in common config at 0x1A and names which
         * table entry the queue posts through -- it is an index into the
         * table, not the interrupt line's number, so it can only be written
         * with the queue selected.  The line the entry delivers on is the one
         * already programmed into that entry above; putting the line number
         * here instead would point the queue past the end of the table. */
        writew((uint16_t)i, (volatile void *)(vt->common + PCOMMON_QUEUE_SEL));
        writew((uint16_t)i,
               (volatile void *)(vt->common + PCOMMON_QUEUE_MSIX_VECTOR));
        vt->queues_selected++;
        if (readw((const volatile void *)(vt->common + PCOMMON_QUEUE_MSIX_VECTOR)) != i) {
            r = -EIO;
            goto fail;
        }
    }
    /* Leave the device interrupt-free until the driver has handlers on every
     * reserved line. */

    t->msix_base = base;
    t->msix_vectors = (int)vectors;
    klog_event(KLOG_INFO, "VIRTIO-PCI", "%s: MSI-X reserved, vectors %d..%d for %u queue(s)\n",
               dev->name, base, base + (int)vectors - 1, vectors);
    return 0;

fail:
    pci_virtio_msix_clear_queues(vt);
    pci_msix_release(dev);
    return r;
}

static void pci_virtio_msix_arm(virtio_transport_t *t)
{
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)t->priv;
    device_t *dev = vt->device;
    if (!dev || t->msix_vectors <= 0)
        return;

    for (unsigned i = 0; i < vt->queues_selected; i++)
        pci_msix_set_vector_mask(dev, i, 0);
    (void)pci_msix_commit(dev);
}

static void pci_virtio_msix_teardown(virtio_transport_t *t)
{
    pci_virtio_transport_t *vt = (pci_virtio_transport_t *)t->priv;
    device_t *dev = vt->device;
    if (!dev || t->msix_vectors <= 0)
        return;
    pci_virtio_msix_clear_queues(vt);
    pci_msix_release(dev);
    t->msix_base = -1;
    t->msix_vectors = 0;
}

int pci_virtio_transport_init(device_t *dev, int type,
                              virtio_transport_t *transport) {
    pci_dev_info_t *info = dev ? (pci_dev_info_t *)dev->plat_data : NULL;
    if (!info || !transport)
        return -1;
    if (pci_enable_and_assign_bars(dev) != 0) {
        klog_event(KLOG_ERR, "VIRTIO-PCI", "%s: BAR setup failed (type=%d)\n", dev->name, type);
        return -1;
    }
    if (!(pci_read16(info, 0x06) & PCI_STATUS_CAP_LIST)) {
        klog_event(KLOG_ERR, "VIRTIO-PCI", "%s: no PCI capability list (type=%d)\n",
                   dev->name, type);
        return -1;
    }

    pci_virtio_transport_t candidate = { .type = (uint16_t)type, .device = dev };
    virtio_shm_region_t shm_regions[VIRTIO_TRANSPORT_MAX_SHM];
    memset(shm_regions, 0, sizeof(shm_regions));
    unsigned shm_count = 0;
    int found = 0;
    uint8_t ptr = pci_read8(info, PCI_CAPABILITIES_PTR) & 0xFCU;
    for (int limit = 0; ptr && limit < 48; limit++) {
        uint32_t cap = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func, ptr);
        uint8_t next = (uint8_t)(cap >> 8) & 0xFCU;
        if ((uint8_t)cap == PCI_CAP_ID_VNDR) {
            uint8_t cfg_type = (uint8_t)(cap >> 24);
            uint8_t bar = pci_read8(info, (uint32_t)ptr + 4U);
            uint32_t offset = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func,
                                             (uint32_t)ptr + 8U);
            /* Only these types describe MMIO regions used by this transport.
             * PCI_CFG (type 5) is an optional configuration-space access
             * mechanism: its writable BAR/offset/length may initially be zero.
             * SHARED_MEMORY_CFG (type 8) carries a 64-bit BAR physical range
             * mapped on demand rather than through kernel MMIO.
             * Unknown capability types must likewise be skipped. */
            if (cfg_type == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG) {
                uint8_t cap_length = (uint8_t)(cap >> 16);
                uint8_t shm_id = pci_read8(info, (uint32_t)ptr + 5U);
                if (cap_length >= 24U && bar < 6U && !info->bar_io[bar] &&
                    info->bar[bar] && info->bar_size[bar] &&
                    shm_count < VIRTIO_TRANSPORT_MAX_SHM) {
                    uint32_t length_lo = pci_ecam_read_seg(info->segment, info->bus, info->dev,
                                                           info->func, (uint32_t)ptr + 12U);
                    uint32_t offset_hi = pci_ecam_read_seg(info->segment, info->bus, info->dev,
                                                           info->func, (uint32_t)ptr + 16U);
                    uint32_t length_hi = pci_ecam_read_seg(info->segment, info->bus, info->dev,
                                                           info->func, (uint32_t)ptr + 20U);
                    uint64_t shm_off = (uint64_t)offset | ((uint64_t)offset_hi << 32);
                    uint64_t shm_len = (uint64_t)length_lo | ((uint64_t)length_hi << 32);
                    if (shm_len > 0 && shm_off < info->bar_size[bar] &&
                        shm_len <= info->bar_size[bar] - shm_off) {
                        shm_regions[shm_count].paddr = info->bar[bar] + shm_off;
                        shm_regions[shm_count].length = shm_len;
                        shm_regions[shm_count].id = shm_id;
                        shm_regions[shm_count].valid = 1;
                        shm_count++;
                        klog_event(KLOG_INFO, "VIRTIO-PCI",
                                   "%s: shm id=%u bar=%u paddr=0x%lx len=0x%lx\n",
                                   dev->name, shm_id, bar,
                                   (unsigned long)(info->bar[bar] + shm_off),
                                   (unsigned long)shm_len);
                    }
                }
            } else if (cfg_type >= VIRTIO_PCI_CAP_COMMON_CFG &&
                cfg_type <= VIRTIO_PCI_CAP_DEVICE_CFG &&
                bar < 6 && info->bar[bar] && info->bar_size[bar] &&
                (uint64_t)offset < info->bar_size[bar]) {
                uint32_t length = pci_ecam_read_seg(info->segment, info->bus, info->dev, info->func,
                                                  (uint32_t)ptr + 12U);
                uint8_t cap_length = (uint8_t)(cap >> 16);
                if (cap_length < 16 || !length || length > info->bar_size[bar] - offset ||
                    (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG && length < 56) ||
                    (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && (cap_length < 20 || length < 2)))
                    return -EINVAL;
                uintptr_t base = (uintptr_t)pci_map_bar(dev, bar);
                if (!base) return -EIO;
                switch (cfg_type) {
                case VIRTIO_PCI_CAP_COMMON_CFG: candidate.common = base + offset; found |= 1; break;
                case VIRTIO_PCI_CAP_NOTIFY_CFG:
                    candidate.notify = base + offset;
                    candidate.notify_multiplier = pci_ecam_read_seg(
                        info->segment, info->bus, info->dev, info->func,
                        (uint32_t)ptr + 16U);
                    found |= 2;
                    break;
                case VIRTIO_PCI_CAP_ISR_CFG: candidate.isr = base + offset; break;
                case VIRTIO_PCI_CAP_DEVICE_CFG: candidate.config = base + offset; found |= 4; break;
                default: break;
                }
            }
        }
        if (next == ptr)
            break;
        ptr = next;
    }
    if ((found & 7) != 7 || !candidate.notify_multiplier) {
        kerr("[VIRTIO-PCI] %s: incomplete capabilities type=%d found=0x%x notify-mult=%u cap-ptr=0x%x\n",
             dev->name, type, found, candidate.notify_multiplier,
             pci_read8(info, PCI_CAPABILITIES_PTR));
        return -1;
    }

    /* Binding storage follows the driver-core remove -> devres ordering.
     * Repeated remove/reprobe must not consume a permanent transport slot. */
    pci_virtio_transport_t *owned = kmalloc(sizeof(*owned));
    if (!owned)
        return -ENOMEM;
    *owned = candidate;
    int ret = device_add_resource_action(dev, kfree, owned);
    if (ret) {
        kfree(owned);
        return ret;
    }
    transport->read32 = pci_virtio_read32;
    transport->write32 = pci_virtio_write32;
    transport->read8 = pci_virtio_read8;
    transport->write8 = pci_virtio_write8;
    transport->priv = owned;
    transport->legacy = 0;
    transport->shared_irq = 1;
    transport->msix_prepare = pci_virtio_msix_prepare;
    transport->msix_arm = pci_virtio_msix_arm;
    transport->msix_teardown = pci_virtio_msix_teardown;
    transport->msix_base = -1;
    transport->msix_vectors = 0;
    memcpy(transport->shm, shm_regions, sizeof(transport->shm));
    transport->irq = pci_intx_irq(dev);
    klog_event(KLOG_INFO, "VIRTIO-PCI", "%s: common=0x%lx notify=0x%lx isr=0x%lx config=0x%lx mult=%u\n",
               dev->name, (unsigned long)candidate.common,
               (unsigned long)candidate.notify, (unsigned long)candidate.isr,
               (unsigned long)candidate.config, candidate.notify_multiplier);
    return 0;
}

static int pci_slot_for_bdf(uint16_t segment, int bus, int dev, int func)
{
    for (unsigned i = 0; i < g_pci_slot_count; i++) {
        struct pci_slot *slot = g_pci_slots[i];
        if (slot->in_use && slot->segment == segment &&
            slot->info.bus == (uint8_t)bus &&
            slot->info.dev == (uint8_t)dev &&
            slot->info.func == (uint8_t)func)
            return (int)i;
    }
    /* The static creator keeps reference one. Retired records can still be
     * held by progress snapshots or open class devices; reserve() only reuses
     * a record once those references drop. */
    return pci_slot_reserve();
}

/* Publish one BDF.  Returns 1 when the function is a header-type-1
 * bridge, so the caller also walks the buses behind it. */
static int pci_publish_bdf(uint16_t segment, int bus, int dev, int func,
                           uint32_t epoch, int *found)
{
        uint32_t id = pci_ecam_read_seg(segment, bus, dev, func, 0);
        uint16_t vendor = (uint16_t)(id & 0xFFFF);
        /* Both all-ones and all-zeros mean "nothing is plugged in here", but
         * they mean it for different machines.  0xffff is the answer from a
         * window that decodes the address and finds no device behind it; 0x0000
         * is the answer from a window that is not there at all, which is what
         * reading ECAM off a machine with no ECAM (i440fx, say) gives.  Filtering
         * only 0xffff published one phantom device per slot on such a machine --
         * 128 of them, all id=0000:0000, none matching a driver -- and the
         * failure surfaced much later as "no init program found" with nothing
         * pointing at PCI. */
        if (vendor == 0xFFFF || vendor == 0x0000)
            return 0;

        /* Header type is 0x0E (bits 23:16 of dword 0x0C); 1 is a PCI-to-PCI
         * bridge.  Decide before any early return and read dword-aligned so
         * strict ECAM hosts do not reject unaligned offsets. */
        uint32_t hdr = pci_ecam_read_seg(segment, bus, dev, func, 0x0C);
        int is_bridge = ((hdr >> 16) & 0x7F) == 1;

        uint16_t device_id = (uint16_t)((id >> 16) & 0xFFFF);
        int slot = pci_slot_for_bdf(segment, bus, dev, func);
        if (slot < 0) {
            klog_event(KLOG_ERR, "BUS", "pci: device slots exhausted for %02x:%02x.%x (error=%d)\n",
                       bus, dev, func, -ENOSPC);
            return is_bridge;
        }
        if (g_pci_slots[slot]->in_use &&
            (!device_is_registered(&g_pci_slots[slot]->dev) ||
             g_pci_slots[slot]->info.vendor != vendor ||
             g_pci_slots[slot]->info.device != device_id)) {
            int ret = device_is_registered(&g_pci_slots[slot]->dev)
                          ? device_hotplug(&g_pci_slots[slot]->dev, BUS_EVENT_REMOVE) : 0;
            if (ret) {
                klog_event(KLOG_WARN, "BUS", "pci: replacement retained %02x:%02x.%x: %d\n",
                           bus, dev, func, ret);
                return 0; /* Do not traverse an unadmitted replacement bridge. */
            }
            pci_mmio_release_bars(&g_pci_slots[slot]->info);
            g_pci_slots[slot]->in_use = 0;
            /* Unregister drops the registry pin, not external references.
             * Find a safe record again before writing a replacement identity. */
            slot = pci_slot_for_bdf(segment, bus, dev, func);
            if (slot < 0) {
                klog_event(KLOG_ERR, "BUS", "pci: replacement slots exhausted for %02x:%02x.%x (error=%d)\n",
                           bus, dev, func, -ENOSPC);
                return is_bridge;
            }
        }
        if (g_pci_slots[slot]->in_use) {
            g_pci_slots[slot]->seen_epoch = epoch;
            (*found)++;
            return is_bridge;
        }

        pci_dev_info_t *info = &g_pci_slots[slot]->info;
        memset(info, 0, sizeof(*info));
        g_pci_slots[slot]->segment = segment;
        g_pci_slots[slot]->seen_epoch = epoch;
        info->segment = segment;
        info->vendor = vendor;
        info->device = device_id;
        info->bus    = (uint8_t)bus;
        info->dev   = (uint8_t)dev;
        info->func  = (uint8_t)func;

        uint32_t subsystem = pci_ecam_read_seg(segment, bus, dev, func, 0x2C);
        info->subvendor = (uint16_t)subsystem;
        info->subdevice = (uint16_t)(subsystem >> 16);

        uint32_t irq_line = pci_ecam_read_seg(segment, bus, dev, func, 0x3C);
        info->irq = (uint8_t)(irq_line & 0xFF);

        uint32_t class_rev = pci_ecam_read_seg(segment, bus, dev, func, 0x08);

        resource_t *res = g_pci_slots[slot]->resources;
        memset(res, 0, sizeof(g_pci_slots[slot]->resources));
        int resource_count = 0;
        for (int b = 0; b < 6; b++) info->bar_resource[b] = -1;
        /* Size assigned BARs before binding so unknown devices reserve their
         * apertures too. Type-1 bridge bus/window registers are not BARs. */
        unsigned header_type = (hdr >> 16) & 0x7f;
        int bars = header_type == 0 ? 6 : header_type == 1 ? 2 : 0;
        uint32_t command = pci_ecam_read_seg(segment, bus, dev, func, 0x04) & 0xffffU;
        pci_ecam_write_seg(segment, bus, dev, func, 0x04, command & ~3U);
        for (int b = 0; b < bars; b++) {
            uint32_t raw = pci_ecam_read_seg(segment, bus, dev, func, 0x10 + b * 4), flags;
            if (raw == 0xffffffffU) continue;
            uint64_t size = pci_bar_size(info, b, raw, &flags);
            if (!size || (size & (size - 1U))) continue;
            int io = flags & 1U;
            int wide = !io && ((flags & 6U) == 4U);
            uint64_t address = io ? raw & ~3U : pci_bar_address(info, b, raw, wide);
            info->bar[b] = address;
            info->bar_size[b] = size;
            info->bar_io[b] = io;
            if (address && size && !(size & (size - 1U)) &&
                size - 1U <= (~(uint64_t)0) - address) {
                info->bar_resource[b] = resource_count;
                res[resource_count++] = (resource_t){
                    .type = io ? RES_IOPORT : RES_MMIO,
                    .start = address, .end = address + size - 1U,
                    .flags = io ? 0 : (wide ? IORESOURCE_MMIO_64BIT : IORESOURCE_MMIO_32BIT) |
                                ((flags & 8U) ? IORESOURCE_PREFETCH : 0)};
            }
            if (wide) b++;
        }
        pci_ecam_write_seg(segment, bus, dev, func, 0x04, command);

        snprintf(g_pci_slots[slot]->name, sizeof(g_pci_slots[slot]->name),
                 "pci-%04x:%04x-%d", vendor, device_id, slot);

        device_t *pdev     = &g_pci_slots[slot]->dev;
        memset(pdev, 0, sizeof(*pdev));
        pdev->name          = g_pci_slots[slot]->name;
        pdev->bus           = &pci_bus;
        pdev->plat_data     = info;
        pdev->res           = res;
        pdev->res_count     = resource_count;
        pdev->state         = DEV_STATE_UNINIT;
        int routed_irq = pci_intx_irq(pdev);
        if (routed_irq >= 0) {
            res[pdev->res_count++] = (resource_t){
                .type = RES_IRQ, .start = (uint32_t)routed_irq,
                .end = (uint32_t)routed_irq, .flags = IORESOURCE_IRQ_LEVEL};
        }

        if (device_hotplug(pdev, BUS_EVENT_ADD) < 0)
            return is_bridge;
        g_pci_slots[slot]->in_use = 1;
        klog_event(KLOG_INFO, "BUS",
                   "pci %02x:%02x.%x id=%04x:%04x sub=%04x:%04x class=%02x:%02x:%02x irq=%u\n",
                   bus, dev, func, vendor, device_id,
                   info->subvendor, info->subdevice,
                   (unsigned int)(class_rev >> 24),
                   (unsigned int)((class_rev >> 16) & 0xffU),
                   (unsigned int)((class_rev >> 8) & 0xffU), info->irq);
        for (int b = 0; b < 6; b++) {
            if (info->bar[b])
                klog_event(KLOG_INFO, "BUS", "  BAR%d: phys=0x%lx\n", b,
                           (unsigned long)info->bar[b]);
        }
        (*found)++;

    return is_bridge;
}

static uint32_t pci_scan_epoch_next(void)
{
    uint32_t epoch = __atomic_add_fetch(&g_pci_scan_epoch, 1, __ATOMIC_RELAXED);
    if (!epoch)
        epoch = __atomic_add_fetch(&g_pci_scan_epoch, 1, __ATOMIC_RELAXED);
    return epoch;
}

static int pci_scan_segment(const pci_segment_data_t *segment_data,
                            uint32_t epoch)
{
    int found = 0;

    /*
     * Walk buses from a worklist instead of the preconfigured
     * [bus_start, bus_end) range.  A flat range cannot see anything behind a
     * PCIe switch: on the riscv64 board the range is (0, 1), so only bus 0 is
     * ever probed and a device behind a bridge is invisible.  Following header
     * type 1 bridges is what real root complexes require.
     */
    uint8_t visited[PCI_MAX_BUS] = {0};
    int pending[PCI_MAX_BUS];
    int npending = 0;
    for (int b = segment_data->bus_start; b < segment_data->bus_end; b++)
        if (b >= 0 && b < PCI_MAX_BUS && !visited[b]) {
            visited[b] = 1;
            pending[npending++] = b;
        }

    while (npending > 0) {
        int bus = pending[--npending];
        for (int dev = 0; dev < PCI_MAX_DEV; dev++) {
            for (int func = 0; func < PCI_MAX_FUNC; func++) {
                if (!pci_publish_bdf(segment_data->segment, bus, dev, func,
                                     epoch, &found))
                    continue;
                /* Bridge: enqueue every bus in [secondary, subordinate]. */
                uint32_t br = pci_ecam_read_seg(segment_data->segment, bus, dev,
                                                func, 0x18);
                int secondary = (br >> 8) & 0xFF;
                int subordinate = (br >> 16) & 0xFF;
                if (secondary == 0 || subordinate < secondary)
                    continue;
                for (int b = secondary; b <= subordinate; b++) {
                    if (b <= 0 || b >= PCI_MAX_BUS || visited[b])
                        continue;
                    visited[b] = 1;
                    pending[npending++] = b;
                }
            }
        }
    }

    klog_event(KLOG_INFO, "BUS", "pci: segment %u found %d devices (ecam=0x%lx, bus %d-%d, bridges walked)\n",
               segment_data->segment, found,
               (unsigned long)segment_data->ecam_base,
               segment_data->bus_start, segment_data->bus_end);
    return found;
}

static void pci_scan_all(int remove_missing)
{
    uint32_t epoch = pci_scan_epoch_next();
    for (unsigned i = 0; i < g_pci_segment_count; i++)
        if (g_pci_segments[i].in_use)
            (void)pci_scan_segment(&g_pci_segments[i], epoch);

    /* Removal is a whole-platform decision: a slot seen by any segment scan
     * is present, so this must run after every registered segment was walked. */
    if (remove_missing) {
        for (unsigned i = 0; i < g_pci_slot_count; i++) {
            if (g_pci_slots[i]->in_use && g_pci_slots[i]->seen_epoch != epoch) {
                int ret = device_is_registered(&g_pci_slots[i]->dev)
                              ? device_hotplug(&g_pci_slots[i]->dev, BUS_EVENT_REMOVE) : 0;
                if (!ret) {
                    pci_mmio_release_bars(&g_pci_slots[i]->info);
                    g_pci_slots[i]->in_use = 0;
                } else {
                    klog_event(KLOG_WARN, "BUS", "pci: missing function retained: %d\n", ret);
                }
            }
        }
    }
}

void pci_enumerate_segment(uint16_t segment, uintptr_t ecam_base,
                           int bus_start, int bus_end) {
    if (bus_start < 0 || bus_end > 256 || bus_start >= bus_end)
        return;
    pci_segment_data_t *entry =
        pci_segment_register(segment, ecam_base, bus_start, bus_end);
    if (!entry) {
        klog_event(KLOG_ERR, "PCI", "segment %u dropped: segment table full\n", segment);
        return;
    }

    arch_pci_segment_init(segment, ecam_base);
    if (!segment)
        arch_pci_host_init(ecam_base);

    int registered = bus_register(&pci_bus);
    if (registered < 0 && registered != -EEXIST)
        return;
    g_pci_initialized = 1;
    driver_discovery_begin();
    (void)pci_scan_segment(entry, pci_scan_epoch_next());
    driver_discovery_end();
}

void pci_enumerate(uintptr_t ecam_base, int bus_start, int bus_end) {
    pci_enumerate_segment(0, ecam_base, bus_start, bus_end);
}

void pci_rescan(void)
{
    if (!g_pci_initialized)
        return;
    driver_discovery_begin();
    pci_scan_all(1);
    driver_discovery_end();
    driver_retry_deferred();
}

/* Strong implementation of the firmware/ACPI notify hook.  A notification on
 * a PCI root complex or bridge means config space may have changed, so reuse
 * the post-boot rescan path that removes vanished functions as well. */
void acpi_pci_hotplug_event(void)
{
    pci_rescan();
}
