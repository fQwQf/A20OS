/* Host test for the native device_open segment ABI and capability lookup.
 *
 * It links the production device_cap.c with stubbed PCI/registry entry
 * points, so the test observes the exact segment and requester values the
 * capability layer passes to discovery and lookup.
 */
#include "abi/native/device_open_validate.h"
#include "abi/native/types.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/udriver/device_cap.h"
#include "drivers/iommu.h"
#include "ipc/ipc.h"
#include "mm/mm.h"
#include "mm/vmo.h"
#include "core/errno.h"
#include "core/klog.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint16_t lookup_segment, lookup_vendor, lookup_device;
static unsigned lookup_index;
static uint16_t find_segment, find_requester;
static int g_use_real_cap_stubs;
static int g_unmap_fail_once;
static int g_vmo_refs, g_vmo_releases, g_eq_releases, g_cancel_saw_live;
static uint16_t g_bm_segment, g_bm_requester;
static int g_bm_enable;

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

/* Stubs supporting both lookup-failure and full capability lifetime tests. */
bus_type_t pci_bus;
void *kmalloc(size_t size) { return g_use_real_cap_stubs ? malloc(size) : NULL; }
void *kcalloc(size_t count, size_t size)
{
    return g_use_real_cap_stubs ? calloc(count, size) : NULL;
}
void kfree(void *ptr)
{
    if (g_use_real_cap_stubs)
        free(ptr);
}
device_t *device_get(device_t *dev) { return dev; }
void device_put(device_t *dev) { (void)dev; }
int pci_device_location_segment(const device_t *dev, uint16_t *segment,
                                unsigned *bus, unsigned *slot,
                                unsigned *function)
{
    if (!g_use_real_cap_stubs || !dev || dev->bus != &pci_bus)
        return -ENODEV;
    if (segment) *segment = 3;
    if (bus) *bus = 0x12;
    if (slot) *slot = 4;
    if (function) *function = 1;
    return 0;
}

static bool test_iommu_routes(uint32_t pci_id) { (void)pci_id; return true; }
static int test_iommu_attach(uint32_t pci_id, int owner)
{
    (void)pci_id; (void)owner;
    return 0;
}
static int test_iommu_detach(uint32_t pci_id, int owner)
{
    (void)pci_id; (void)owner;
    return 0;
}
static int test_iommu_map(uint32_t pci_id, int owner, const pfn_t *pages,
                          uint32_t count, uint64_t *iova)
{
    (void)pci_id; (void)owner; (void)pages; (void)count;
    *iova = 0x400000ULL;
    return 0;
}
static int test_iommu_unmap(uint32_t pci_id, int owner, uint64_t iova,
                            uint32_t count)
{
    (void)pci_id; (void)owner; (void)iova; (void)count;
    if (g_unmap_fail_once) {
        g_unmap_fail_once = 0;
        return -EIO;
    }
    return 0;
}
static int test_iommu_fault(uint32_t pci_id, int owner,
                            struct iommu_fault *fault)
{
    (void)pci_id; (void)owner; (void)fault;
    return 0;
}

static const struct iommu_ops g_test_iommu_ops = {
    .name = "test-iommu",
    .routes = test_iommu_routes,
    .attach_device = test_iommu_attach,
    .detach_device = test_iommu_detach,
    .map_pages = test_iommu_map,
    .unmap_pages = test_iommu_unmap,
    .fault_poll = test_iommu_fault,
};

const struct iommu_ops *iommu_pci_provider(uint16_t segment,
                                           uint16_t requester)
{
    (void)segment; (void)requester;
    return g_use_real_cap_stubs ? &g_test_iommu_ops : NULL;
}
void mutex_lock(mutex_t *lock) { (void)lock; }
void mutex_unlock(mutex_t *lock) { (void)lock; }
int pci_user_device_bus_master_segment(uint16_t segment, uint16_t devid,
                                       int enable)
{
    g_bm_segment = segment;
    g_bm_requester = devid;
    g_bm_enable = enable;
    return g_use_real_cap_stubs ? 0 : -1;
}
device_t *device_find_get_by_mmio(uint64_t phys) { (void)phys; return NULL; }
int udriver_mmio_user_owned(uint64_t phys) { (void)phys; return 0; }
vaddr_t mm_mmap_physical(struct mm_struct *mm, vaddr_t addr, size_t size,
                         uint32_t prot, uint32_t flags, paddr_t phys,
                         uint64_t mem_flags)
{
    (void)mm; (void)addr; (void)size; (void)prot; (void)flags; (void)mem_flags;
    return (vaddr_t)(0x70000000ULL + phys);
}
int fw_node_valid(const fw_node_t *node) { (void)node; return 0; }
int fw_node_irq(const fw_node_t *node, size_t index, fw_reference_t *out)
{
    (void)node; (void)index; (void)out;
    return -ENOENT;
}
int fw_irq_resolve(const fw_reference_t *ref, uint32_t *out_irq,
                   uint32_t *out_flags)
{
    (void)ref; (void)out_irq; (void)out_flags;
    return -ENOENT;
}
int udriver_irq_listen(uint32_t irq, a20_eventq_t *queue, uint64_t user_data,
                       int owner_pid)
{
    (void)irq; (void)user_data; (void)owner_pid;
    refcount_inc(&queue->refcount);
    return 0;
}
int udriver_irq_ack(uint32_t irq) { (void)irq; return 0; }
int udriver_irq_unlisten(uint32_t irq) { (void)irq; return 0; }
int64_t a20_eventq_watch(a20_eventq_t *eq, a20_handle_t target_h,
                         void *target_obj, uint16_t target_type,
                         uint64_t event_mask, uint64_t user_data,
                         uint16_t watch_flags)
{
    (void)eq; (void)target_h; (void)target_obj; (void)target_type;
    (void)event_mask; (void)user_data; (void)watch_flags;
    return 0;
}
int64_t a20_eventq_cancel(a20_eventq_t *eq, a20_handle_t target_h)
{
    (void)target_h;
    if (eq && refcount_read(&eq->refcount) > 0)
        g_cancel_saw_live = 1;
    return 0;
}
void a20_eventq_release(a20_eventq_t *eq)
{
    if (!eq)
        return;
    g_eq_releases++;
    (void)refcount_dec_and_test(&eq->refcount);
}
void vmo_ref(struct vmo *v) { (void)v; g_vmo_refs++; }
void vmo_release(struct vmo *v) { (void)v; g_vmo_releases++; }
int vmo_pin_pages(struct vmo *v, uint32_t first, uint32_t count, pfn_t *out)
{
    (void)v; (void)first;
    for (uint32_t i = 0; i < count; i++)
        out[i] = (pfn_t)(0x10 + i);
    return 0;
}
void frame_put_many(const pfn_t *pfns, size_t count)
{
    (void)pfns; (void)count;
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

    /* Lifecycle checks for device_cap: eventq refcount across teardown,
     * owner_pid validation on MMIO/IRQ, and DMA unmap retry retention. */
    g_use_real_cap_stubs = 1;
    device_t dev;
    resource_t dev_res[2];
    memset(&dev, 0, sizeof(dev));
    memset(dev_res, 0, sizeof(dev_res));
    dev.bus = &pci_bus;
    dev.user_owned = 1;
    dev.res = dev_res;
    dev.res_count = 2;
    dev_res[0] = (resource_t){.type = RES_MMIO, .start = 0x10000000ULL,
                              .end = 0x10000fffULL};
    dev_res[1] = (resource_t){.type = RES_IRQ, .start = 42, .end = 42};

    cap = device_cap_create(&dev, A20_DEVICE_CAP_ALL, 123);
    assert(cap != NULL);
    assert(g_bm_segment == 3 && g_bm_requester == 0x1221 && g_bm_enable == 0);

    struct mm_struct *fake_mm = (struct mm_struct *)&dev;
    uint64_t mapped_va = 0;
    assert(device_cap_map_resource(cap, fake_mm, 0, 3, 999, &mapped_va) ==
           -EINVAL);
    assert(device_cap_map_resource(cap, fake_mm, 0, 3, 123, &mapped_va) == 0);
    assert(mapped_va == 0x80000000ULL);

    a20_eventq_t eq;
    memset(&eq, 0, sizeof(eq));
    refcount_set(&eq.refcount, 1); /* handle ref */
    assert(device_cap_bind_irq(cap, 0, &eq, 0x99, 999) == -EINVAL);
    assert(device_cap_bind_irq(cap, 0, &eq, 0x99, 123) == 0);
    assert(refcount_read(&eq.refcount) == 3); /* handle + listener + device_cap */

    /* Simulate handle close + udriver_task_cleanup running before device_cap_put. */
    a20_eventq_release(&eq);
    a20_eventq_release(&eq);
    assert(refcount_read(&eq.refcount) == 1);

    struct vmo fake_vmo;
    memset(&fake_vmo, 0, sizeof(fake_vmo));
    fake_vmo.type = VMO_RESIDENT;
    fake_vmo.page_count = 2;
    uint64_t iova = 0;
    assert(device_cap_map_dma(cap, &fake_vmo, 123, &iova) == 0);
    assert(iova == 0x400000ULL);
    assert(g_vmo_refs == 1 && g_bm_segment == 3 && g_bm_enable == 1);

    g_unmap_fail_once = 1;
    assert(device_cap_unmap_dma(cap, &fake_vmo) == -EIO);
    assert(g_vmo_releases == 0); /* retained for retry */
    assert(device_cap_unmap_dma(cap, &fake_vmo) == 0);
    assert(g_vmo_releases == 1);
    assert(device_cap_unmap_dma(cap, &fake_vmo) == -ENOENT);

    device_cap_put(cap);
    assert(g_cancel_saw_live == 1);
    assert(refcount_read(&eq.refcount) == 0);

    printf("PCI_SEGMENT_TEST: PASS\n");
    return 0;
}
