/* SPDX-License-Identifier: Apache-2.0
 *
 * Capability-bound device objects for native user-space drivers.
 *
 * A device handle is a first-class object, not a bare physical address plus
 * an IRQ number.  The kernel creates it from a published device_t, records
 * the authority the holder negotiated, and tears down every MMIO/IRQ/DMA
 * grant when the last handle reference goes away.  The legacy raw
 * device_map_mmio()/device_irq_listen() calls remain for existing services,
 * but new drivers can start from device_open() and never learn a physical
 * address that was not first authorized here.
 */
#include "core/types.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "core/string.h"
#include "mm/frame.h"
#include "mm/mm.h"
#include "mm/slab.h"
#include "mm/vm.h"
#include "mm/vmo.h"
#include "ipc/ipc.h"
#include "drivers/iommu.h"
#include "drivers/udriver/device_cap.h"
#include "drivers/core/driver_core.h"
#include "drivers/udriver/udriver.h"
#include "drivers/bus/pci_bus.h"
#include "firmware/irq.h"

#define DEVICE_CAP_MAGIC 0x44455643U /* "DEVC" */

struct device_cap_dma {
    struct device_cap_dma *next;
    struct vmo *vmo;
    uint64_t iova;
    uint32_t npages;
};

struct device_cap_irq {
    struct device_cap_irq *next;
    uint32_t irq;
    a20_eventq_t *queue;   /* referenced by the IRQ listener until unlisten */
};

struct a20_device_cap {
    uint32_t magic;
    refcount_t refs;
    mutex_t lock;
    device_t *dev;
    uint16_t segment;
    uint16_t requester;
    uint32_t rights;
    int owner_pid;
    const struct iommu_ops *ops;
    int iommu_attached;
    int bus_master;
    struct device_cap_dma *dma;
    struct device_cap_irq *irqs;
    struct a20_device_cap *next;
};

static struct a20_device_cap *g_device_caps;
static mutex_t g_device_caps_lock = MUTEX_INIT;

static int device_cap_is_pci(const device_t *dev)
{
    return dev && dev->bus == &pci_bus;
}

static int device_cap_lookup_pci(const device_t *dev, uint16_t *segment,
                                 uint16_t *requester)
{
    unsigned bus, slot, function;
    uint16_t found_segment = 0;
    if (!device_cap_is_pci(dev) ||
        pci_device_location_segment(dev, &found_segment, &bus, &slot,
                                    &function) < 0)
        return -ENODEV;
    if (segment)
        *segment = found_segment;
    if (requester)
        *requester = (uint16_t)((bus << 8) | (slot << 3) | function);
    return 0;
}

/* Providers key routes and requesters by the full 32-bit segment/requester
 * identity; passing the bare 16-bit requester would silently select segment
 * zero on a segment-aware SMMU. */
static uint32_t device_cap_pci_id(const struct a20_device_cap *cap)
{
    return iommu_pci_id(cap->segment, cap->requester);
}

static void device_cap_unlink_locked(struct a20_device_cap *cap)
{
    for (struct a20_device_cap **at = &g_device_caps; *at; at = &(*at)->next) {
        if (*at == cap) {
            *at = cap->next;
            break;
        }
    }
}

void device_cap_get(void *object)
{
    struct a20_device_cap *cap = object;
    if (cap && cap->magic == DEVICE_CAP_MAGIC)
        refcount_inc(&cap->refs);
}

static void device_cap_teardown(struct a20_device_cap *cap)
{
    while (cap->dma) {
        struct device_cap_dma *entry = cap->dma;
        cap->dma = entry->next;
        if (cap->ops && cap->iommu_attached)
            (void)cap->ops->unmap_pages(device_cap_pci_id(cap), cap->owner_pid,
                                        entry->iova, entry->npages);
        vmo_release(entry->vmo);
        kfree(entry);
    }
    while (cap->irqs) {
        struct device_cap_irq *entry = cap->irqs;
        cap->irqs = entry->next;
        /* Hold our own queue reference across cancel and unlisten so an earlier
         * udriver_task_cleanup() cannot free @entry->queue before cancel runs. */
        (void)a20_eventq_cancel(entry->queue, (a20_handle_t)entry->irq);
        (void)udriver_irq_unlisten(entry->irq);
        a20_eventq_release(entry->queue);
        kfree(entry);
    }
    if (cap->bus_master)
        (void)pci_user_device_bus_master_segment(cap->segment,
                                                 cap->requester, 0);
    if (cap->ops && cap->iommu_attached)
        (void)cap->ops->detach_device(device_cap_pci_id(cap), cap->owner_pid);
    if (cap->dev)
        device_put(cap->dev);
    cap->magic = 0;
    kfree(cap);
}

void device_cap_put(void *object)
{
    struct a20_device_cap *cap = object;
    if (!cap || cap->magic != DEVICE_CAP_MAGIC)
        return;
    if (!refcount_dec_and_test(&cap->refs))
        return;
    mutex_lock(&g_device_caps_lock);
    device_cap_unlink_locked(cap);
    mutex_unlock(&g_device_caps_lock);
    device_cap_teardown(cap);
}

struct a20_device_cap *device_cap_create(device_t *dev, uint32_t rights,
                                         int owner_pid)
{
    if (!dev || !owner_pid || !rights || (rights & ~A20_DEVICE_CAP_ALL))
        return NULL;
    /* One owner per function: a live kernel driver excludes a user-service
     * capability unless the firmware/board explicitly handed the device to
     * user space.  device_cap_open_pci() applies the same rule. */
    if (dev->drv && !dev->user_owned)
        return NULL;
    struct a20_device_cap *cap = kcalloc(1, sizeof(*cap));
    if (!cap)
        return NULL;
    cap->magic = DEVICE_CAP_MAGIC;
    refcount_set(&cap->refs, 1);
    cap->lock = (mutex_t)MUTEX_INIT;
    cap->dev = device_get(dev);
    cap->rights = rights;
    cap->owner_pid = owner_pid;
    if (!cap->dev) {
        kfree(cap);
        return NULL;
    }
    if (device_cap_is_pci(dev)) {
        if (device_cap_lookup_pci(dev, &cap->segment, &cap->requester) < 0) {
            device_put(cap->dev);
            kfree(cap);
            return NULL;
        }
        cap->ops = iommu_pci_provider(cap->segment, cap->requester);
    }

    mutex_lock(&g_device_caps_lock);
    for (struct a20_device_cap *other = g_device_caps; other;
         other = other->next) {
        if (other->dev != dev)
            continue;
        mutex_unlock(&g_device_caps_lock);
        device_put(cap->dev);
        kfree(cap);
        return NULL; /* one owner per function while a handle is live */
    }
    /* Do not let firmware or a previous owner keep bus mastering enabled:
     * the capability is not allowed to DMA until map_dma() attaches an IOMMU
     * domain and explicitly re-enables it.  Only after the duplicate check so
     * a rejected second open cannot disturb the live owner. */
    if (device_cap_is_pci(dev))
        (void)pci_user_device_bus_master_segment(cap->segment,
                                                 cap->requester, 0);
    cap->next = g_device_caps;
    g_device_caps = cap;
    mutex_unlock(&g_device_caps_lock);
    return cap;
}

int device_cap_open_pci(uint16_t segment, uint16_t vendor, uint16_t device,
                        unsigned index, uint32_t rights, int owner_pid,
                        struct a20_device_cap **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    /* The lookup is segment-keyed; the returned devid is segment-local, so
     * keep @segment with the capability for config/IOMMU/bus-master calls.
     * A segment the platform cannot access has no published records and
     * therefore fails closed as -ENODEV rather than aliasing segment zero. */
    pci_user_device_info_t info;
    if (pci_user_device_find_index_segment(segment, vendor, device, index,
                                           &info) < 0)
        return -ENODEV;
    device_t *dev = NULL;
    int ret = pci_device_find_get(segment, info.devid, &dev);
    if (ret < 0)
        return ret;
    if (dev->drv && !dev->user_owned) {
        device_put(dev);
        return -EBUSY;
    }
    struct a20_device_cap *cap =
        device_cap_create(dev, rights, owner_pid);
    device_put(dev);
    if (!cap)
        return -EBUSY;
    *out = cap;
    return 0;
}

int device_cap_open_mmio(uint64_t phys, uint64_t length, uint32_t rights,
                         int owner_pid, struct a20_device_cap **out)
{
    if (!out || !length || phys + length < phys)
        return -EINVAL;
    *out = NULL;
    device_t *dev = device_find_get_by_mmio(phys);
    if (!dev)
        return -ENODEV;
    if (!dev->user_owned && !udriver_mmio_user_owned(phys)) {
        device_put(dev);
        return -EACCES;
    }
    struct a20_device_cap *cap =
        device_cap_create(dev, rights, owner_pid);
    device_put(dev);
    if (!cap)
        return -EBUSY;
    *out = cap;
    return 0;
}

/* IRQ resources are materialized when a kernel driver probes a firmware
 * device.  A user-owned device intentionally has no such driver, so resolve
 * its firmware interrupt description on demand instead of exposing an empty
 * resource slot. */
static int device_cap_firmware_irq(device_t *dev, int index, resource_t *out)
{
    if (!dev || !fw_node_valid(&dev->firmware_node))
        return -ENOENT;
    fw_reference_t reference;
    int rc = fw_node_irq(&dev->firmware_node, (size_t)index, &reference);
    if (rc)
        return rc;
    uint32_t irq = 0, flags = 0;
    rc = fw_irq_resolve(&reference, &irq, &flags);
    if (rc)
        return rc;
    *out = (resource_t){.type = RES_IRQ, .start = irq, .end = irq,
                        .flags = flags};
    return 0;
}

int device_cap_get_resource(struct a20_device_cap *cap, uint32_t type,
                            int index, resource_t *out)
{
    if (!cap || cap->magic != DEVICE_CAP_MAGIC || !out || index < 0 ||
        device_is_stopping(cap->dev))
        return -EINVAL;
    int seen = 0;
    for (int i = 0; i < cap->dev->res_count; i++) {
        resource_t *res = &cap->dev->res[i];
        if ((uint32_t)res->type != type)
            continue;
        if (seen++ == index) {
            *out = *res;
            return 0;
        }
    }
    if (type == RES_IRQ)
        return device_cap_firmware_irq(cap->dev, index, out);
    return -ENOENT;
}

int device_cap_map_resource(struct a20_device_cap *cap, struct mm_struct *mm,
                            int index, uint32_t prot, int owner_pid,
                            uint64_t *out_va)
{
    if (!cap || cap->magic != DEVICE_CAP_MAGIC || !mm || !out_va ||
        !prot || (prot & ~3U) || index < 0 ||
        index >= cap->dev->res_count ||
        !(cap->rights & A20_DEVICE_CAP_MMIO) ||
        owner_pid != cap->owner_pid ||
        device_is_stopping(cap->dev))
        return -EINVAL;
    resource_t *res = &cap->dev->res[index];
    if (res->type != RES_MMIO || res->end < res->start)
        return -EINVAL;
    uint64_t size = res->end - res->start + 1U;
    if (res->start & (PAGE_SIZE - 1) ||
        size > SIZE_MAX - (PAGE_SIZE - 1))
        return -EINVAL;
    size = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (!device_cap_is_pci(cap->dev) &&
        !udriver_mmio_user_owned(res->start))
        return -EACCES;
    vaddr_t mapped = mm_mmap_physical(mm, 0, (size_t)size, prot, MAP_SHARED,
                                      res->start, PTE_DEVICE);
    if (mm_addr_is_error(mapped))
        return -ENOMEM;
    *out_va = mapped;
    return 0;
}

int device_cap_bind_irq(struct a20_device_cap *cap, int index,
                        struct a20_eventq *queue, uint64_t user_data,
                        int owner_pid)
{
    if (!cap || cap->magic != DEVICE_CAP_MAGIC || !queue ||
        !(cap->rights & A20_DEVICE_CAP_IRQ) || index < 0 ||
        owner_pid != cap->owner_pid || device_is_stopping(cap->dev))
        return -EINVAL;
    resource_t res;
    if (device_cap_get_resource(cap, RES_IRQ, index, &res) < 0)
        return -ENOENT;
    struct device_cap_irq *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    mutex_lock(&cap->lock);
    int ret = udriver_irq_listen((uint32_t)res.start, queue, user_data,
                                 owner_pid);
    if (ret < 0) {
        mutex_unlock(&cap->lock);
        kfree(entry);
        return -EBUSY;
    }
    refcount_inc(&queue->refcount);
    entry->irq = (uint32_t)res.start;
    entry->queue = queue;
    /* The IRQ path is masked until the event queue can observe SIGNALED, so
     * install the watch first and then acknowledge the line.  This mirrors
     * the raw device_irq_listen contract; without the ack a level IRQ would
     * remain disabled forever. */
    int64_t watch = a20_eventq_watch(
        queue, (a20_handle_t)res.start, (void *)(uintptr_t)res.start,
        A20_OBJ_DEVICE, A20_EVENT_MASK(A20_EVENT_SIGNALED), user_data, 0);
    if (watch >= 0 &&
        udriver_irq_ack((uint32_t)res.start) < 0) {
        (void)a20_eventq_cancel(queue, (a20_handle_t)res.start);
        watch = -EBUSY;
    }
    if (watch < 0) {
        (void)udriver_irq_unlisten((uint32_t)res.start);
        mutex_unlock(&cap->lock);
        a20_eventq_release(queue);
        kfree(entry);
        return -EBUSY;
    }
    entry->next = cap->irqs;
    cap->irqs = entry;
    mutex_unlock(&cap->lock);
    return 0;
}

static struct device_cap_dma *device_cap_find_dma(struct a20_device_cap *cap,
                                                  struct vmo *vmo)
{
    for (struct device_cap_dma *entry = cap->dma; entry; entry = entry->next)
        if (entry->vmo == vmo)
            return entry;
    return NULL;
}

int device_cap_map_dma(struct a20_device_cap *cap, struct vmo *vmo,
                       int owner_pid, uint64_t *out_iova)
{
    if (!cap || cap->magic != DEVICE_CAP_MAGIC || !vmo || !out_iova ||
        !(cap->rights & A20_DEVICE_CAP_DMA) ||
        owner_pid != cap->owner_pid || device_is_stopping(cap->dev))
        return -EINVAL;
    if (!cap->ops)
        return -EOPNOTSUPP; /* no IOMMU route: never expose a raw PA */

    if (vmo->type != VMO_RESIDENT && vmo->type != VMO_CONTIGUOUS)
        return -EACCES;
    uint64_t flags = spin_lock_irqsave(&vmo->lock);
    uint32_t count = vmo->page_count;
    spin_unlock_irqrestore(&vmo->lock, flags);
    if (!count || count > VMO_PIN_MAX_PAGES)
        return -E2BIG;

    mutex_lock(&cap->lock);
    struct device_cap_dma *existing = device_cap_find_dma(cap, vmo);
    if (existing) {
        *out_iova = existing->iova;
        mutex_unlock(&cap->lock);
        return 0;
    }

    if (!cap->iommu_attached) {
        int ret = cap->ops->attach_device(device_cap_pci_id(cap),
                                          cap->owner_pid);
        if (ret && ret != -EINPROGRESS) {
            mutex_unlock(&cap->lock);
            return -EIO;
        }
        if (ret == 0) {
            if (pci_user_device_bus_master_segment(cap->segment,
                                                   cap->requester, 1) < 0) {
                (void)cap->ops->detach_device(device_cap_pci_id(cap),
                                              cap->owner_pid);
                mutex_unlock(&cap->lock);
                return -EIO;
            }
            cap->bus_master = 1;
            cap->iommu_attached = 1;
        }
    }
    if (!cap->iommu_attached) {
        mutex_unlock(&cap->lock);
        return -EAGAIN;
    }

    struct device_cap_dma *entry = kcalloc(1, sizeof(*entry));
    pfn_t *pages = kmalloc((size_t)count * sizeof(*pages));
    if (!entry || !pages) {
        mutex_unlock(&cap->lock);
        kfree(entry);
        kfree(pages);
        return -ENOMEM;
    }
    uint64_t iova = 0;
    int ret = vmo_pin_pages(vmo, 0, count, pages);
    if (!ret) {
        ret = cap->ops->map_pages(device_cap_pci_id(cap), cap->owner_pid, pages,
                                  count, &iova);
        frame_put_many(pages, count);
    }
    kfree(pages);
    if (ret) {
        mutex_unlock(&cap->lock);
        kfree(entry);
        return -EIO;
    }
    vmo_ref(vmo);
    entry->vmo = vmo;
    entry->iova = iova;
    entry->npages = count;
    entry->next = cap->dma;
    cap->dma = entry;
    mutex_unlock(&cap->lock);
    *out_iova = iova;
    return 0;
}

/* Strong definitions for the IPC object-lifetime hooks.  The weak no-ops in
 * kernel/ipc/a20_object.c keep configurations without the driver model
 * linkable. */
void a20_device_cap_get(void *object)
{
    device_cap_get(object);
}

void a20_device_cap_put(void *object)
{
    device_cap_put(object);
}

int device_cap_unmap_dma(struct a20_device_cap *cap, struct vmo *vmo)
{
    if (!cap || cap->magic != DEVICE_CAP_MAGIC || !vmo)
        return -EINVAL;
    mutex_lock(&cap->lock);
    struct device_cap_dma **link = &cap->dma;
    while (*link && (*link)->vmo != vmo)
        link = &(*link)->next;
    struct device_cap_dma *dead = *link;
    if (!dead) {
        mutex_unlock(&cap->lock);
        return -ENOENT;
    }
    int ret = 0;
    if (cap->ops && cap->iommu_attached)
        ret = cap->ops->unmap_pages(device_cap_pci_id(cap), cap->owner_pid,
                                    dead->iova, dead->npages);
    if (ret) {
        mutex_unlock(&cap->lock);
        return -EIO; /* retain the record so a retry can finish invalidation */
    }
    *link = dead->next;
    mutex_unlock(&cap->lock);
    vmo_release(dead->vmo);
    kfree(dead);
    return 0;
}

int device_cap_owner_pid(const struct a20_device_cap *cap)
{
    return cap && cap->magic == DEVICE_CAP_MAGIC ? cap->owner_pid : 0;
}

bool device_cap_has_iommu(const struct a20_device_cap *cap)
{
    return cap && cap->magic == DEVICE_CAP_MAGIC && cap->ops != NULL;
}
