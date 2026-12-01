/* SPDX-License-Identifier: Apache-2.0
 *
 * Stable Driver SDK v2: opaque wrappers over the kernel's DMA, IRQ, PCI,
 * workqueue and fence primitives.  These symbols are resolved through
 * drv_export_table; a module never includes a struct whose layout can move.
 */
#include "drivers/core/driver_core.h"
#include "driver-sdk/a20_drv_sdk_v2.h"
#include "drivers/core/dma_mapping.h"
#include "drivers/core/dma_buffer.h"
#include "drivers/core/workqueue.h"
#include "drivers/core/fence.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/iommu.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/pci_msix.h"
#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)
#include "ipc/handle_table.h"
#endif
#include "mm/vmo.h"
#include "proc/proc.h"
#include "core/errno.h"
#include "core/defs.h"
#include "mm/slab.h"

static device_t *sdk_v2_device(a20_sdk_dev_t dev)
{
    return (device_t *)dev;
}

static struct driver_dma_domain *sdk_v2_domain(a20_sdk_dma_domain_t domain)
{
    return (struct driver_dma_domain *)domain;
}

int drv_sdk_v2_dma_domain_create(a20_sdk_dev_t dev,
                                 a20_sdk_dma_domain_t *out)
{
    if (!dev || !out)
        return -EINVAL;
    *out = NULL;
    device_t *device = sdk_v2_device(dev);
    uint16_t segment = 0;
    unsigned bus, slot, function;
    if (pci_device_location_segment(device, &segment, &bus, &slot,
                                    &function) < 0)
        return -ENODEV;
    uint16_t requester = (uint16_t)((bus << 8) | (slot << 3) | function);
    const struct iommu_ops *ops = iommu_pci_provider(segment, requester);
    if (!ops || !ops->domain_alloc)
        return -EOPNOTSUPP;
    struct driver_dma_domain *domain = NULL;
    int ret = ops->domain_alloc(device, &domain);
    if (!ret)
        *out = (a20_sdk_dma_domain_t)domain;
    return ret;
}

int drv_sdk_v2_dma_domain_create_direct(a20_sdk_dev_t dev,
                                        a20_sdk_dma_domain_t *out)
{
    if (!dev || !out)
        return -EINVAL;
    *out = NULL;
    struct driver_dma_domain *domain = NULL;
    int ret = driver_dma_domain_create_direct(sdk_v2_device(dev), &domain);
    if (!ret)
        *out = (a20_sdk_dma_domain_t)domain;
    return ret;
}

void drv_sdk_v2_dma_domain_destroy(a20_sdk_dma_domain_t domain)
{
    struct driver_dma_domain *d = sdk_v2_domain(domain);
    if (!d)
        return;
    (void)driver_dma_domain_shutdown(d);
    driver_dma_domain_put(d);
}

int drv_sdk_v2_dma_map_pages(a20_sdk_dma_domain_t domain,
                             const uint64_t *pages, unsigned count,
                             uint32_t direction,
                             a20_sdk_dma_mapping_t *out)
{
    if (!domain || !pages || !count || !out || direction > A20_SDK_DMA_BIDIRECTIONAL)
        return -EINVAL;
    *out = NULL;
    pfn_t *pfns = kmalloc((size_t)count * sizeof(*pfns));
    if (!pfns)
        return -ENOMEM;
    for (unsigned i = 0; i < count; i++) {
        if (pages[i] & (PAGE_SIZE - 1U)) {
            kfree(pfns);
            return -EINVAL;
        }
        pfns[i] = phys_to_pfn(pages[i]);
        if (pfns[i] == PFN_NONE) {
            kfree(pfns);
            return -EINVAL;
        }
    }
    struct driver_dma_mapping *mapping = NULL;
    int ret = driver_dma_map_pages(sdk_v2_domain(domain), pfns, count,
                                   (enum driver_dma_direction)direction,
                                   &mapping);
    kfree(pfns);
    if (!ret)
        *out = (a20_sdk_dma_mapping_t)mapping;
    return ret;
}

int drv_sdk_v2_dma_map_vmo(a20_sdk_dma_domain_t domain, a20_handle_t vmo,
                           unsigned first, unsigned count, uint32_t direction,
                           a20_sdk_dma_mapping_t *out)
{
    if (!domain || vmo == (a20_handle_t)0xFFFFFFFFU || !count || !out ||
        direction > A20_SDK_DMA_BIDIRECTIONAL)
        return -EINVAL;
    *out = NULL;
#if !defined(CONFIG_ABI_NATIVE) && !defined(CONFIG_ABI_BOTH)
    /* A VMO handle is a native-ABI object; a Linux-ABI-only kernel has no
     * handle table to resolve it against. */
    (void)first;
    return -EOPNOTSUPP;
#else
    task_t *task = proc_current();
    struct a20_ht_internal *ht = task ? task_get_a20_ht(task) : NULL;
    if (!ht)
        return -EINVAL;
    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, vmo, A20_OBJ_MEMORY,
                                               A20_RIGHT_READ | A20_RIGHT_WRITE,
                                               &entry);
    if (r < 0)
        return (int)r;
    struct driver_dma_mapping *mapping = NULL;
    int ret = driver_dma_map_vmo(sdk_v2_domain(domain),
                                 (struct vmo *)entry.object, first, count,
                                 (enum driver_dma_direction)direction,
                                 &mapping);
    a20_object_release(entry.object, entry.type);
    if (!ret)
        *out = (a20_sdk_dma_mapping_t)mapping;
    return ret;
#endif
}

unsigned drv_sdk_v2_dma_mapping_count(a20_sdk_dma_mapping_t mapping)
{
    return (unsigned)driver_dma_mapping_count(
        (const struct driver_dma_mapping *)mapping);
}

int drv_sdk_v2_dma_page_address(a20_sdk_dma_mapping_t mapping, unsigned page,
                                uint64_t *out_address)
{
    return driver_dma_page_address(
        (const struct driver_dma_mapping *)mapping, page, out_address);
}

int drv_sdk_v2_dma_sync_for_device(a20_sdk_dma_mapping_t mapping)
{
    return driver_dma_mapping_sync_for_device(
        (struct driver_dma_mapping *)mapping);
}

int drv_sdk_v2_dma_sync_for_cpu(a20_sdk_dma_mapping_t mapping)
{
    return driver_dma_mapping_sync_for_cpu(
        (struct driver_dma_mapping *)mapping);
}

void drv_sdk_v2_dma_unmap(a20_sdk_dma_mapping_t *mapping)
{
    if (!mapping)
        return;
    struct driver_dma_mapping *m = (struct driver_dma_mapping *)*mapping;
    driver_dma_unmap_pages(&m);
    *mapping = (a20_sdk_dma_mapping_t)m;
}

int drv_sdk_v2_dma_buffer_create(a20_sdk_dev_t dev, size_t size,
                                 size_t alignment, a20_sdk_dma_buffer_t *out)
{
    if (!dev || !out || !size)
        return -EINVAL;
    *out = NULL;
    struct driver_dma_buffer *buffer = NULL;
    int ret = driver_dma_buffer_create(sdk_v2_device(dev), size, alignment,
                                       &buffer);
    if (!ret)
        *out = (a20_sdk_dma_buffer_t)buffer;
    return ret;
}

void drv_sdk_v2_dma_buffer_destroy(a20_sdk_dma_buffer_t buffer)
{
    driver_dma_buffer_put((struct driver_dma_buffer *)buffer);
}

void *drv_sdk_v2_dma_buffer_data(a20_sdk_dma_buffer_t buffer)
{
    return driver_dma_buffer_data((const struct driver_dma_buffer *)buffer);
}

uint64_t drv_sdk_v2_dma_buffer_address(a20_sdk_dma_buffer_t buffer)
{
    return driver_dma_buffer_address((const struct driver_dma_buffer *)buffer);
}

size_t drv_sdk_v2_dma_buffer_size(a20_sdk_dma_buffer_t buffer)
{
    return driver_dma_buffer_size((const struct driver_dma_buffer *)buffer);
}

int drv_sdk_v2_irq_sync(unsigned irq)
{
    return synchronize_irq(irq);
}

int drv_sdk_v2_pci_read8(a20_sdk_dev_t dev, uint32_t offset, uint8_t *out)
{
    if (!dev || !out)
        return -EINVAL;
    *out = pci_cfg_read8(sdk_v2_device(dev), offset);
    return 0;
}

int drv_sdk_v2_pci_read16(a20_sdk_dev_t dev, uint32_t offset, uint16_t *out)
{
    if (!dev || !out)
        return -EINVAL;
    *out = pci_cfg_read16(sdk_v2_device(dev), offset);
    return 0;
}

int drv_sdk_v2_pci_read32(a20_sdk_dev_t dev, uint32_t offset, uint32_t *out)
{
    if (!dev || !out)
        return -EINVAL;
    *out = pci_cfg_read32(sdk_v2_device(dev), offset);
    return 0;
}

int drv_sdk_v2_pci_write16(a20_sdk_dev_t dev, uint32_t offset, uint16_t value)
{
    if (!dev)
        return -EINVAL;
    pci_cfg_write16(sdk_v2_device(dev), offset, value);
    return 0;
}

int drv_sdk_v2_pci_write32(a20_sdk_dev_t dev, uint32_t offset, uint32_t value)
{
    if (!dev)
        return -EINVAL;
    pci_cfg_write32(sdk_v2_device(dev), offset, value);
    return 0;
}

int drv_sdk_v2_pci_find_capability(a20_sdk_dev_t dev, uint8_t cap_id,
                                   uint8_t *out_offset)
{
    if (!dev || !out_offset)
        return -EINVAL;
    uint8_t offset = pci_find_capability(sdk_v2_device(dev), cap_id);
    if (!offset)
        return -ENOENT;
    *out_offset = offset;
    return 0;
}

int drv_sdk_v2_pci_msix_vectors_alloc(a20_sdk_dev_t dev, unsigned count,
                                      uint32_t *base_out)
{
    if (!dev || !base_out || !count)
        return -EINVAL;
    int base = 0;
    int ret = pci_msix_alloc_vectors(sdk_v2_device(dev), count, &base);
    if (!ret)
        *base_out = (uint32_t)base;
    return ret;
}

void drv_sdk_v2_pci_msix_release(a20_sdk_dev_t dev)
{
    if (dev)
        pci_msix_release(sdk_v2_device(dev));
}

int drv_sdk_v2_pci_msix_enable(a20_sdk_dev_t dev, unsigned vectors)
{
    return dev ? pci_msix_enable(sdk_v2_device(dev), vectors) : -EINVAL;
}

int drv_sdk_v2_pci_msix_program(a20_sdk_dev_t dev, unsigned index,
                                uint32_t vector)
{
    return dev ? pci_msix_program_vector(sdk_v2_device(dev), index, vector)
               : -EINVAL;
}

int drv_sdk_v2_pci_msix_commit(a20_sdk_dev_t dev)
{
    return dev ? pci_msix_commit(sdk_v2_device(dev)) : -EINVAL;
}

void drv_sdk_v2_pci_msix_disable(a20_sdk_dev_t dev)
{
    if (dev)
        pci_msix_disable(sdk_v2_device(dev));
}

a20_sdk_workqueue_t drv_sdk_v2_workqueue_create(void)
{
    return (a20_sdk_workqueue_t)driver_workqueue_create();
}

a20_sdk_work_t drv_sdk_v2_work_create(a20_sdk_workqueue_t queue,
                                      void (*callback)(void *), void *context)
{
    return (a20_sdk_work_t)driver_work_create(
        (struct driver_workqueue *)queue, callback, context);
}

void drv_sdk_v2_work_get(a20_sdk_work_t work)
{
    driver_work_get((struct driver_work *)work);
}

void drv_sdk_v2_work_put(a20_sdk_work_t work)
{
    driver_work_put((struct driver_work *)work);
}

int drv_sdk_v2_work_schedule(a20_sdk_work_t work, uint64_t deadline)
{
    return driver_work_schedule((struct driver_work *)work, deadline);
}

int drv_sdk_v2_work_cancel_sync(a20_sdk_work_t work, uint64_t deadline)
{
    return driver_work_cancel_sync((struct driver_work *)work, deadline);
}

int drv_sdk_v2_workqueue_flush(a20_sdk_workqueue_t queue, uint64_t deadline)
{
    return driver_workqueue_flush((struct driver_workqueue *)queue, deadline);
}

int drv_sdk_v2_workqueue_destroy(a20_sdk_workqueue_t *queue, uint64_t deadline)
{
    if (!queue)
        return -EINVAL;
    struct driver_workqueue *q = (struct driver_workqueue *)*queue;
    int ret = driver_workqueue_destroy(&q, deadline);
    *queue = (a20_sdk_workqueue_t)q;
    return ret;
}

a20_sdk_fence_t drv_sdk_v2_fence_create(void)
{
    return (a20_sdk_fence_t)driver_fence_create();
}

void drv_sdk_v2_fence_get(a20_sdk_fence_t fence)
{
    driver_fence_get((struct driver_fence *)fence);
}

void drv_sdk_v2_fence_put(a20_sdk_fence_t fence)
{
    driver_fence_put((struct driver_fence *)fence);
}

int drv_sdk_v2_fence_signal(a20_sdk_fence_t fence, int error)
{
    return driver_fence_signal((struct driver_fence *)fence, error);
}

int drv_sdk_v2_fence_status(a20_sdk_fence_t fence)
{
    return driver_fence_status((struct driver_fence *)fence);
}

int drv_sdk_v2_fence_wait(a20_sdk_fence_t fence, uint64_t deadline,
                          int interruptible)
{
    return driver_fence_wait((struct driver_fence *)fence, deadline,
                             interruptible != 0);
}

int drv_sdk_v2_fence_watch_create(a20_sdk_fence_t fence,
                                  void (*notify)(void *, int), void *context,
                                  a20_sdk_fence_watch_t *out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    struct driver_fence_watch *watch = NULL;
    int ret = driver_fence_watch_create((struct driver_fence *)fence, notify,
                                        context, &watch);
    if (!ret)
        *out = (a20_sdk_fence_watch_t)watch;
    return ret;
}

int drv_sdk_v2_fence_watch_remove(a20_sdk_fence_watch_t *watch)
{
    if (!watch)
        return -EINVAL;
    struct driver_fence_watch *w = (struct driver_fence_watch *)*watch;
    int ret = driver_fence_watch_try_remove(&w);
    *watch = (a20_sdk_fence_watch_t)w;
    return ret;
}
