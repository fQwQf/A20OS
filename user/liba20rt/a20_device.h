/*
 * A20OS Native SDK — user-space driver support.
 *
 * Maps whitelisted device MMIO windows and delivers device IRQs to an
 * event queue (docs/zh/hybrid-kernel/00-design.md §3.2).
 */
#ifndef _A20_DEVICE_H
#define _A20_DEVICE_H

#include "a20_types.h"
#include "a20_syscall.h"

static inline a20_status_t a20_device_map_mmio(uint64_t phys_base,
                                               uint64_t length,
                                               uint32_t prot,
                                               uint64_t *out_addr)
{
    a20_device_map_mmio_args_t args;
    args.size      = sizeof(args);
    args.version   = 1;
    args.prot      = prot;
    args._pad      = 0;
    args.phys_base = phys_base;
    args.length    = length;
    args.out_addr  = 0;

    a20_status_t r = a20_syscall6(A20_SYS_device_map_mmio,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_addr)
        *out_addr = args.out_addr;
    return r;
}

static inline a20_status_t a20_device_irq_listen(uint32_t irq,
                                                 a20_handle_t queue,
                                                 uint64_t user_data)
{
    a20_device_irq_listen_args_t args;
    args.size      = sizeof(args);
    args.version   = 1;
    args.irq       = irq;
    args.queue     = queue;
    args.user_data = user_data;
    return a20_syscall6(A20_SYS_device_irq_listen,
                        (uint64_t)&args, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_irq_ack(uint32_t irq)
{
    return a20_syscall6(A20_SYS_device_irq_ack, irq, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_irq_unlisten(uint32_t irq)
{
    return a20_syscall6(A20_SYS_device_irq_unlisten, irq, 0, 0, 0, 0, 0);
}

/* DMA contract: this returns device-visible addresses.  They are IOVAs for
 * an IOMMU-isolated owner and physical addresses for legacy devices. */
static inline a20_status_t a20_device_vmo_phys(a20_handle_t vmo,
                                               uint64_t *out_paddrs,
                                               uint32_t max_pages,
                                               uint32_t *out_count)
{
    a20_device_vmo_phys_args_t args;
    args.size       = sizeof(args);
    args.version    = 1;
    args.vmo        = vmo;
    args._pad       = 0;
    args.out_paddrs = (uint64_t)out_paddrs;
    args.max_pages  = max_pages;
    args.out_count  = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_vmo_phys,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_count)
        *out_count = args.out_count;
    return r;
}

/* Attach a one-page ring VMO to the kernel block proxy (M4).  Returns the
 * doorbell channel endpoint handle via *out_doorbell. */
static inline a20_status_t a20_device_block_attach(a20_handle_t ring_vmo,
                                                   uint64_t capacity,
                                                   a20_handle_t *out_doorbell)
{
    a20_device_block_attach_args_t args;
    args.size         = sizeof(args);
    args.version      = 1;
    args.ring_vmo     = ring_vmo;
    args._pad         = 0;
    args.capacity     = capacity;
    args.out_doorbell = 0;
    args.out_instance = 0;
    args._pad2        = 0;
    args.device_cap   = A20_HANDLE_NULL;
    args.flags        = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_block_attach,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_doorbell)
        *out_doorbell = (a20_handle_t)args.out_doorbell;
    return r;
}

static inline a20_status_t a20_device_block_attach_instance(
    a20_handle_t ring_vmo, uint64_t capacity, a20_handle_t *out_doorbell,
    uint32_t *out_instance)
{
    a20_device_block_attach_args_t args;
    args.size         = sizeof(args);
    args.version      = 1;
    args.ring_vmo     = ring_vmo;
    args._pad         = 0;
    args.capacity     = capacity;
    args.out_doorbell = 0;
    args.out_instance = 0;
    args._pad2        = 0;
    args.device_cap   = A20_HANDLE_NULL;
    args.flags        = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_block_attach,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r)) {
        if (out_doorbell)
            *out_doorbell = (a20_handle_t)args.out_doorbell;
        if (out_instance)
            *out_instance = args.out_instance;
    }
    return r;
}

static inline a20_status_t a20_device_block_attach_instance_cap(
    a20_handle_t ring_vmo, uint64_t capacity, a20_handle_t device_cap,
    a20_handle_t *out_doorbell, uint32_t *out_instance)
{
    a20_device_block_attach_args_t args;
    args.size         = sizeof(args);
    args.version      = 1;
    args.ring_vmo     = ring_vmo;
    args._pad         = 0;
    args.capacity     = capacity;
    args.out_doorbell = 0;
    args.out_instance = 0;
    args._pad2        = 0;
    args.device_cap   = device_cap;
    args.flags        = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_block_attach,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r)) {
        if (out_doorbell)
            *out_doorbell = (a20_handle_t)args.out_doorbell;
        if (out_instance)
            *out_instance = args.out_instance;
    }
    return r;
}

static inline a20_status_t a20_device_block_complete(uint32_t n_done)
{
    return a20_syscall6(A20_SYS_device_block_complete, n_done, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_block_complete_instance(uint32_t instance,
                                                              uint32_t n_done)
{
    return a20_syscall6(A20_SYS_device_block_complete_instance,
                        instance, n_done, 0, 0, 0, 0);
}

/* Exclusive ownership claim on a whitelisted user-owned device window
 * (docs/zh/hybrid-kernel/04-dual-placement.md).  Claims are auto-released
 * at task death; a second claimant gets -A20_ERR_BUSY. */
static inline a20_status_t a20_device_claim(uint64_t phys_base)
{
    return a20_syscall6(A20_SYS_device_claim, phys_base, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_release(uint64_t phys_base)
{
    return a20_syscall6(A20_SYS_device_release, phys_base, 0, 0, 0, 0, 0);
}

/* Return a pre-materialized, physically contiguous MEMORY handle. */
static inline a20_status_t a20_device_alloc_dma(uint64_t size)
{
    return a20_syscall6(A20_SYS_device_alloc_dma, size, 0, 0, 0, 0, 0);
}

/* Remove the device mapping before closing the VMO handle. */
static inline a20_status_t a20_device_free_dma(a20_handle_t vmo)
{
    return a20_syscall6(A20_SYS_device_free_dma, vmo, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_get_info(a20_device_info_args_t *info)
{
    if (!info)
        return -A20_ERR_INVALID_ARGUMENT;
    info->size = sizeof(*info);
    info->version = 1;
    return a20_syscall6(A20_SYS_device_get_info,
                        (uint64_t)info, 0, 0, 0, 0, 0);
}

/* ---- Capability-bound device handles ---- */

/* Open a PCI function or an MMIO device.  Success returns a handle whose
 * authority is limited to @rights; every mapping, IRQ and DMA translation is
 * torn down when the handle or the process goes away. */
static inline a20_status_t a20_device_open(uint32_t bus, uint32_t vendor,
                                           uint32_t device, uint32_t index,
                                           uint32_t rights,
                                           a20_handle_t *out_handle)
{
    a20_device_open_args_t args;
    args.size = sizeof(args);
    args.version = 1;
    args.bus = bus;
    args.rights = rights;
    args.vendor = vendor;
    args.device = device;
    args.index = index;
    args.segment = 0;
    args.phys_base = 0;
    args.length = 0;
    args.out_handle = A20_HANDLE_NULL;
    args._pad2 = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_open,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_handle)
        *out_handle = args.out_handle;
    return r;
}

/* PCI-only variant with an explicit segment/domain.  The segment must be
 * carried with the handle for config, IRQ and DMA operations; it is never
 * inferred from a bus/dev/func that could repeat in another domain. */
static inline a20_status_t a20_device_open_pci_segment(uint16_t segment,
                                                       uint32_t vendor,
                                                       uint32_t device,
                                                       uint32_t index,
                                                       uint32_t rights,
                                                       a20_handle_t *out_handle)
{
    a20_device_open_args_t args;
    args.size = sizeof(args);
    args.version = 1;
    args.bus = A20_DEVICE_BUS_PCI;
    args.rights = rights;
    args.vendor = vendor;
    args.device = device;
    args.index = index;
    args.segment = segment;
    args.phys_base = 0;
    args.length = 0;
    args.out_handle = A20_HANDLE_NULL;
    args._pad2 = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_open,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_handle)
        *out_handle = args.out_handle;
    return r;
}

static inline a20_status_t a20_device_open_mmio(uint64_t phys_base,
                                                uint64_t length,
                                                uint32_t rights,
                                                a20_handle_t *out_handle)
{
    a20_device_open_args_t args;
    args.size = sizeof(args);
    args.version = 1;
    args.bus = A20_DEVICE_BUS_MMIO;
    args.rights = rights;
    args.vendor = 0;
    args.device = 0;
    args.index = 0;
    args.segment = 0;
    args.phys_base = phys_base;
    args.length = length;
    args.out_handle = A20_HANDLE_NULL;
    args._pad2 = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_open,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_handle)
        *out_handle = args.out_handle;
    return r;
}

static inline a20_status_t a20_device_get_resource(a20_handle_t device,
                                                   uint32_t type,
                                                   uint32_t index,
                                                   a20_device_resource_args_t *out)
{
    if (!out)
        return -A20_ERR_INVALID_ARGUMENT;
    out->size = sizeof(*out);
    out->version = 1;
    out->device = device;
    out->type = type;
    out->index = index;
    out->out_type = 0;
    out->out_flags = 0;
    out->out_start = 0;
    out->out_size = 0;
    out->_pad = 0;
    return a20_syscall6(A20_SYS_device_get_resource,
                        (uint64_t)out, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_map_resource(a20_handle_t device,
                                                   uint32_t index,
                                                   uint32_t prot,
                                                   uint64_t *out_addr)
{
    a20_device_map_resource_args_t args;
    args.size = sizeof(args);
    args.version = 1;
    args.device = device;
    args.index = index;
    args.prot = prot;
    args.out_addr = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_map_resource,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r) && out_addr)
        *out_addr = args.out_addr;
    return r;
}

static inline a20_status_t a20_device_bind_irq(a20_handle_t device,
                                               uint32_t index,
                                               a20_handle_t queue,
                                               uint64_t user_data)
{
    a20_device_bind_irq_args_t args;
    args.size = sizeof(args);
    args.version = 1;
    args.device = device;
    args.queue = queue;
    args.index = index;
    args._pad = 0;
    args.user_data = user_data;
    return a20_syscall6(A20_SYS_device_bind_irq,
                        (uint64_t)&args, 0, 0, 0, 0, 0);
}

static inline a20_status_t a20_device_map_dma(a20_handle_t device,
                                              a20_handle_t vmo,
                                              uint32_t flags,
                                              uint64_t *out_iova,
                                              uint32_t *out_npages)
{
    a20_device_map_dma_args_t args;
    args.size = sizeof(args);
    args.version = 1;
    args.device = device;
    args.vmo = vmo;
    args.flags = flags;
    args.out_npages = 0;
    args.out_iova = 0;
    a20_status_t r = a20_syscall6(A20_SYS_device_map_dma,
                                  (uint64_t)&args, 0, 0, 0, 0, 0);
    if (a20_status_is_ok(r)) {
        if (out_iova)
            *out_iova = args.out_iova;
        if (out_npages)
            *out_npages = args.out_npages;
    }
    return r;
}

#endif
