/* Host test for the native device_open segment ABI and capability lookup.
 *
 * It links the production device_cap.c with stubbed PCI/registry entry
 * points, so the test observes the exact segment and requester values the
 * capability layer passes to discovery and lookup.
 */
#include "abi/native/device_open_validate.h"
#include "abi/native/types.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/core/device_cap.h"
#include "drivers/iommu.h"
#include "core/errno.h"
#include "core/klog.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static uint16_t lookup_segment, lookup_vendor, lookup_device;
static unsigned lookup_index;
static uint16_t find_segment, find_requester;

int pci_user_device_find_index_segment(uint16_t segment, uint16_t vendor,
                                       uint16_t device, unsigned index,
                                       pci_user_device_info_t *out)
{
    lookup_segment = segment;
    lookup_vendor = vendor;
    lookup_device = device;
    lookup_index = index;
    if (out) {
        memset(out, 0, sizeof(*out));
        out->devid = 0x1238;
    }
    return 0;
}

int pci_device_find_get(uint16_t segment, uint16_t requester, device_t **out)
{
    find_segment = segment;
    find_requester = requester;
    if (out)
        *out = NULL;
    return -ENODEV;
}

/* Link-only stubs for the retained device_cap_create() section. */
bus_type_t pci_bus;
void *kcalloc(size_t count, size_t size) { (void)count; (void)size; return NULL; }
void kfree(void *ptr) { (void)ptr; }
device_t *device_get(device_t *dev) { return dev; }
void device_put(device_t *dev) { (void)dev; }
int pci_device_location_segment(const device_t *dev, uint16_t *segment,
                                unsigned *bus, unsigned *slot,
                                unsigned *function)
{
    (void)dev; (void)segment; (void)bus; (void)slot; (void)function;
    return -ENODEV;
}
const struct iommu_ops *iommu_pci_provider(uint16_t segment,
                                           uint16_t requester)
{
    (void)segment; (void)requester;
    return NULL;
}
void mutex_lock(mutex_t *lock) { (void)lock; }
void mutex_unlock(mutex_t *lock) { (void)lock; }
int pci_user_device_bus_master_segment(uint16_t segment, uint16_t devid,
                                       int enable)
{
    (void)segment; (void)devid; (void)enable;
    return -1;
}

static a20_device_open_args_t open_args(uint32_t bus)
{
    a20_device_open_args_t args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.version = 1;
    args.bus = bus;
    args.rights = A20_DEVICE_RIGHT_MMIO;
    args.vendor = 0x1af4;
    args.device = 0x1044;
    return args;
}

int main(void)
{
    /* The former reserved word is now the PCI segment field.  Keeping the
     * offset and total size stable preserves the version-1 ABI. */
    assert(offsetof(a20_device_open_args_t, segment) == 28);
    assert(sizeof(a20_device_open_args_t) == 56);

    a20_device_open_args_t args = open_args(A20_DEVICE_BUS_PCI);
    args.segment = 7;
    assert(a20_device_open_args_valid(&args));
    args.segment = 0xffffU;
    args.vendor = 0xffffU;
    args.device = 0xffffU;
    assert(a20_device_open_args_valid(&args));
    args.segment = 0x10000U;
    assert(!a20_device_open_args_valid(&args));
    args = open_args(A20_DEVICE_BUS_PCI);
    args = open_args(A20_DEVICE_BUS_PCI);
    args.vendor = 0x10000U;
    assert(!a20_device_open_args_valid(&args));
    args.vendor = 0x1af4;
    args.device = 0x10000U;
    assert(!a20_device_open_args_valid(&args));

    args = open_args(A20_DEVICE_BUS_MMIO);
    assert(a20_device_open_args_valid(&args));
    args.segment = 1;
    assert(!a20_device_open_args_valid(&args));

    args = open_args(99);
    assert(!a20_device_open_args_valid(&args));
    args = open_args(A20_DEVICE_BUS_PCI);
    args.rights = 0;
    assert(!a20_device_open_args_valid(&args));
    args.rights = A20_DEVICE_RIGHT_MMIO | (1U << 31);
    assert(!a20_device_open_args_valid(&args));
    args = open_args(A20_DEVICE_BUS_PCI);
    args.version = 2;
    assert(!a20_device_open_args_valid(&args));
    args.version = 1;
    args.size = 0;
    assert(!a20_device_open_args_valid(&args));

    assert(pci_user_function_matches(1, 0x1af4, 0x1044, 1, 0x1af4, 0x1044));
    assert(!pci_user_function_matches(0, 0x1af4, 0x1044, 1, 0x1af4, 0x1044));
    assert(!pci_user_function_matches(1, 0x1af4, 0x1043, 1, 0x1af4, 0x1044));
    assert(pci_user_requester_matches(1, 0x20, 3, 0, 1, 0x2018));
    assert(!pci_user_requester_matches(0, 0x20, 3, 0, 1, 0x2018));
    assert(!pci_user_requester_matches(1, 0x20, 4, 0, 1, 0x2018));

    assert(iommu_pci_id(0x1234, 0xabcd) == 0x1234abcdU);

    /* device_cap_open_pci() must pass the same segment to both the
     * vendor/device/index lookup and the segment-keyed requester lookup. */
    struct a20_device_cap *cap = (void *)1;
    assert(device_cap_open_pci(7, 0x1af4, 0x1044, 3,
                               A20_DEVICE_RIGHT_MMIO, 123, &cap) == -ENODEV);
    assert(cap == NULL);
    assert(lookup_segment == 7 && lookup_vendor == 0x1af4 &&
           lookup_device == 0x1044 && lookup_index == 3);
    assert(find_segment == 7 && find_requester == 0x1238);

    printf("PCI_SEGMENT_TEST: PASS\n");
    return 0;
}
