/*
 * A20OS Native ABI — user-space driver (udriver) syscalls.
 *
 * Design reference: docs/zh/hybrid-kernel/00-design.md §3.2.
 * The kernel authorizes device windows and delivers IRQs to event
 * queues; device logic lives in user tasks.
 */
#include "core/types.h"
#include "proc/proc.h"
#include "mm/mm.h"
#include "mm/vm.h"
#include "mm/slab.h"
#include "sys/usercopy.h"
#include "core/errno.h"

#include "abi/native/types.h"
#include "abi/native/device_open_validate.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/syscall_entry.h"
#include "abi/native/vmo.h"
#include "sys_validate.h"
#include "abi/native/ipc_internal.h"
#include "drivers/udriver/udriver.h"
#include "drivers/udriver/device_cap.h"
#include "drivers/core/driver_core.h"
#include "proc/userns.h"
#include "mm/frame.h"

#define A20_ARG(n) (args->arg[(n)])

extern struct a20_ht_internal *task_get_a20_ht(task_t *t);
extern int64_t a20_handle_lookup_ref_internal(struct a20_ht_internal *ht,
                                               a20_handle_t h,
                                               uint16_t expected_type,
                                               a20_rights_t required_rights,
                                               a20_handle_entry_t *out);
extern void a20_object_release(void *object, uint16_t type);
extern void a20_object_ref(void *object, uint16_t type);
extern int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                                  uint16_t type, a20_rights_t rights);

int64_t sys_a20_device_map_mmio(const a20_syscall_args_t *args)
{
    a20_device_map_mmio_args_t *uargs =
        (a20_device_map_mmio_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_device_map_mmio_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    if (!kargs.length || (kargs.phys_base & (PAGE_SIZE - 1)) ||
        kargs.length > UINT64_MAX - (PAGE_SIZE - 1) ||
        !kargs.prot || (kargs.prot & ~3U))
        return -A20_ERR_INVALID_ARGUMENT;
    /* Authorize the complete hardware page span: the page table cannot
     * enforce a byte-sized window once its containing page is mapped. */
    uint64_t length = (kargs.length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (kargs.phys_base > UINT64_MAX - length)
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    if (!cur || !cur->mm) return -A20_ERR_BAD_HANDLE;
    /* Mapping a physical device window is raw hardware access.  The board
     * allow-list bounds where it may point, but it does not say who may point
     * it: any task that reached this syscall could claim an unclaimed device
     * before its real driver and drive the hardware. */
    if (!proc_has_cap(cur, CAP_SYS_RAWIO))
        return -A20_ERR_PERM;

    extern int udriver_mmio_user_owned(uint64_t phys);
    extern int udriver_claim_owner(uint64_t phys);
    if (udriver_mmio_user_owned(kargs.phys_base) &&
        udriver_claim_owner(kargs.phys_base) != cur->pid)
        return -A20_ERR_ACCESS;

    uint64_t va = 0;
    if (udriver_map_mmio(cur->mm, kargs.phys_base, length,
                         kargs.prot, &va) < 0)
        return -A20_ERR_ACCESS;

    kargs.out_addr = va;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0) {
        mm_munmap(cur->mm, va, (size_t)length);
        return -A20_ERR_FAULT;
    }
    return A20_OK;
}

int64_t sys_a20_device_irq_listen(const a20_syscall_args_t *args)
{
    a20_device_irq_listen_args_t *uargs =
        (a20_device_irq_listen_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_device_irq_listen_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;
    if (!proc_has_cap(cur, CAP_SYS_RAWIO))
        return -A20_ERR_PERM;

    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.queue,
                                               A20_OBJ_EVENT_QUEUE,
                                               A20_RIGHT_READ, &entry);
    if (r < 0) return r;

    a20_eventq_t *eq = (a20_eventq_t *)entry.object;
    if (udriver_irq_listen(kargs.irq, eq, kargs.user_data, cur->pid) < 0) {
        a20_object_release(entry.object, entry.type);
        return -A20_ERR_ACCESS;
    }

    /* Registration remains masked until the queue can receive SIGNALED.
     * A restarted device may already have a pending level interrupt. */
    int64_t wr = a20_eventq_watch(eq, (a20_handle_t)kargs.irq,
                                  (void *)(uintptr_t)kargs.irq,
                                  A20_OBJ_DEVICE,
                                  A20_EVENT_MASK(A20_EVENT_SIGNALED),
                                  kargs.user_data, 0);
    if (wr >= 0 && udriver_irq_ack(kargs.irq) < 0) {
        a20_eventq_cancel(eq, (a20_handle_t)kargs.irq);
        wr = -A20_ERR_BAD_HANDLE;
    }
    if (wr < 0) {
        udriver_irq_unlisten(kargs.irq);
        a20_object_release(entry.object, entry.type);
        return wr;
    }
    a20_object_release(entry.object, entry.type);
    return A20_OK;
}

int64_t sys_a20_device_irq_ack(const a20_syscall_args_t *args)
{
    uint32_t irq = (uint32_t)A20_ARG(0);
    if (udriver_irq_ack(irq) < 0)
        return -A20_ERR_BAD_HANDLE;
    return A20_OK;
}

int64_t sys_a20_device_irq_unlisten(const a20_syscall_args_t *args)
{
    uint32_t irq = (uint32_t)A20_ARG(0);
    if (udriver_irq_unlisten(irq) < 0)
        return -A20_ERR_BAD_HANDLE;
    return A20_OK;
}

/*
 * Return the device-visible addresses of a DMA allocation. Isolated
 * requesters receive IOVAs. The legacy heap exposes only contiguous DMA VMOs.
 */
int64_t sys_a20_device_vmo_phys(const a20_syscall_args_t *args)
{
    a20_device_vmo_phys_args_t *uargs =
        (a20_device_vmo_phys_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_device_vmo_phys_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    if (!proc_has_cap(cur, CAP_SYS_RAWIO))
        return -A20_ERR_PERM;

    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.vmo,
                                               A20_OBJ_MEMORY,
                                               A20_RIGHT_STAT | A20_RIGHT_CONTROL, &entry);
    if (r < 0) return r;

    struct vmo *v = (struct vmo *)entry.object;
    if (v->type != VMO_CONTIGUOUS && v->type != VMO_RESIDENT) {
        a20_object_release(entry.object, entry.type);
        return -A20_ERR_ACCESS;
    }
    uint32_t n = v->page_count;
    if (n > kargs.max_pages)
        n = kargs.max_pages;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t pa = 0;
        int dr = udriver_dma_address(v, cur->pid, i, &pa);
        if (dr < 0) {
            a20_object_release(entry.object, entry.type);
            return -A20_ERR_ACCESS;
        }
        if (dr > 0) {
            pfn_t pfn = vmo_peek_page(v, i);
            pa = (pfn == PFN_NONE) ? 0 : (uint64_t)pfn_to_phys(pfn);
        }
        if (copy_to_user((void *)(uintptr_t)(kargs.out_paddrs +
                                  (uint64_t)i * sizeof(uint64_t)),
                         &pa, sizeof(pa)) < 0) {
            a20_object_release(entry.object, entry.type);
            return -A20_ERR_FAULT;
        }
    }
    kargs.out_count = n;
    a20_object_release(entry.object, entry.type);
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

typedef struct a20_device_block_attach_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   ring_vmo;      /* one-page MEMORY handle */
    uint32_t       _pad;
    uint64_t       capacity;      /* sectors */
    uint64_t       out_doorbell;  /* out: channel endpoint handle */
    uint32_t       out_instance;  /* out: instance id for completion routing */
    uint32_t       _pad2;
    a20_handle_t   device_cap;    /* optional IOMMU-backed device capability */
    uint32_t       flags;         /* reserved, zero */
} a20_device_block_attach_args_t;

struct a20_device_cap;
extern int udisk_attach(struct vmo *vmo, uint64_t capacity,
                        a20_channel_ep_t **out_doorbell, uint32_t *out_instance,
                        struct a20_device_cap *device_cap, int owner_pid);

int64_t sys_a20_device_block_attach(const a20_syscall_args_t *args)
{
    a20_device_block_attach_args_t *uargs =
        (a20_device_block_attach_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_device_block_attach_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;
    if (!proc_has_cap(cur, CAP_SYS_RAWIO))
        return -A20_ERR_PERM;

    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.ring_vmo,
                                               A20_OBJ_MEMORY,
                                               A20_RIGHT_READ | A20_RIGHT_WRITE,
                                               &entry);
    if (r < 0) return r;
    struct vmo *vmo = (struct vmo *)entry.object;

    struct a20_device_cap *device_cap = NULL;
    if (kargs.device_cap != A20_HANDLE_NULL) {
        a20_handle_entry_t cap_entry;
        int64_t cap_r = a20_handle_lookup_ref_internal(
            ht, kargs.device_cap, A20_OBJ_DEVICE_CAP, A20_RIGHT_CONTROL,
            &cap_entry);
        if (cap_r < 0) {
            a20_object_release(entry.object, entry.type);
            return cap_r;
        }
        device_cap = cap_entry.object; /* reference released after attach */
    }
    a20_channel_ep_t *ubd_ep = NULL;
    r = udisk_attach(vmo, kargs.capacity, &ubd_ep, &kargs.out_instance,
                     device_cap, cur->pid);
    if (device_cap)
        device_cap_put(device_cap);
    a20_object_release(entry.object, entry.type);
    if (r < 0 || !ubd_ep)
        return -A20_ERR_ACCESS;

    /* Hand the driver its doorbell endpoint (a new handle + ref). */
    a20_object_ref(ubd_ep, A20_OBJ_CHANNEL_ENDPOINT);
    int64_t h = a20_handle_install(ht, ubd_ep, A20_OBJ_CHANNEL_ENDPOINT,
                                   A20_RIGHT_READ | A20_RIGHT_WRITE);
    if (h < 0) {
        a20_object_release(ubd_ep, A20_OBJ_CHANNEL_ENDPOINT);
        return h;
    }
    kargs.out_doorbell = (uint64_t)h;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

extern int udisk_complete(int pid, uint32_t n_done);

int64_t sys_a20_device_block_complete(const a20_syscall_args_t *args)
{
    uint32_t n_done = (uint32_t)A20_ARG(0);
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    return udisk_complete(cur->pid, n_done) < 0
        ? -A20_ERR_BAD_HANDLE : A20_OK;
}

extern int udisk_complete_instance(int pid, uint32_t instance, uint32_t n_done);

/* Completion for a specific instance, so a second user block backend never
 * consumes the first backend's in-flight credits. */
int64_t sys_a20_device_block_complete_instance(const a20_syscall_args_t *args)
{
    uint32_t instance = (uint32_t)A20_ARG(0);
    uint32_t n_done = (uint32_t)A20_ARG(1);
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    return udisk_complete_instance(cur->pid, instance, n_done) < 0
        ? -A20_ERR_BAD_HANDLE : A20_OK;
}

int64_t sys_a20_device_claim(const a20_syscall_args_t *args)
{
    uint64_t phys = A20_ARG(0);
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    if (!proc_has_cap(cur, CAP_SYS_RAWIO))
        return -A20_ERR_PERM;
    extern int udriver_claim(uint64_t phys, int pid);
    int r = udriver_claim(phys, cur->pid);
    if (r == -2)
        return -A20_ERR_ACCESS;      /* not a user-claimable window */
    if (r < 0)
        return -A20_ERR_BUSY;        /* claimed by another task */
    return A20_OK;
}

int64_t sys_a20_device_release(const a20_syscall_args_t *args)
{
    uint64_t phys = A20_ARG(0);
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    int owner = udriver_claim_owner(phys);
    if (owner != cur->pid && owner != -cur->pid)
        return -A20_ERR_PERM;
    /* Revoke register access before disabling and detaching the device. */
    udriver_revoke_mmio(cur->mm, phys);
    extern int udriver_release(uint64_t phys, int pid);
    int r = udriver_release(phys, cur->pid);
    if (r == -2)
        return -A20_ERR_ACCESS;
    if (r < 0)
        return -A20_ERR_PERM;        /* not the owner */
    return A20_OK;
}

/* Isolated requesters inherit contiguous IOVA backed by resident RAM.
 * Legacy physical-DMA services keep a physically contiguous extent. */
int64_t sys_a20_device_alloc_dma(const a20_syscall_args_t *args)
{
    uint64_t size = A20_ARG(0);
    if (size == 0 || size > 64 * PAGE_SIZE)
        return -A20_ERR_INVALID_ARGUMENT;
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    if (!proc_has_cap(cur, CAP_SYS_RAWIO))
        return -A20_ERR_PERM;
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;
    struct vmo *vmo = NULL;
    int allocation = udriver_dma_requires_iommu(cur->pid)
                     ? vmo_create_resident((size_t)size, NULL, &vmo)
                     : vmo_create_contiguous((size_t)size, &vmo);
    if (allocation)
        return -A20_ERR_NO_MEMORY;
    uint64_t iova = 0;
    int dma_map = udriver_dma_map(vmo, cur->pid, &iova);
    if (dma_map < 0) {
        vmo_release(vmo);
        return -A20_ERR_ACCESS;
    }
    int64_t h = a20_handle_install(ht, vmo, A20_OBJ_MEMORY,
                                   A20_RIGHT_READ | A20_RIGHT_WRITE |
                                   A20_RIGHT_MAP | A20_RIGHT_STAT | A20_RIGHT_DUP |
                                   A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL);
    if (h < 0) {
        if (dma_map == 0)
            udriver_dma_unmap(vmo, cur->pid);
        vmo_release(vmo);
    }
    return h;
}

int64_t sys_a20_device_free_dma(const a20_syscall_args_t *args)
{
    a20_handle_t handle = (a20_handle_t)A20_ARG(0);
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;
    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, handle, A20_OBJ_MEMORY,
                                                A20_RIGHT_CONTROL, &entry);
    if (r < 0)
        return r;
    r = udriver_dma_unmap((struct vmo *)entry.object, cur->pid);
    a20_object_release(entry.object, entry.type);
    return r < 0 ? -A20_ERR_ACCESS : A20_OK;
}

int64_t sys_a20_device_get_info(const a20_syscall_args_t *args)
{
    a20_device_info_args_t *uargs =
        (a20_device_info_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_device_info_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    task_t *cur = proc_current();
    if (!cur)
        return -A20_ERR_BAD_HANDLE;
    udriver_device_info_t info;
    if (udriver_device_get_info(kargs.bus, kargs.vendor, kargs.device,
                                kargs.index, cur->pid, &info) < 0)
        return -A20_ERR_NOT_FOUND;
    kargs.out_flags = info.flags;
    kargs.out_devid = info.devid;
    kargs.out_irq = info.irq;
    kargs.out_fault_cause = info.fault_cause;
    kargs.out_mmio_base = info.mmio_base;
    kargs.out_mmio_size = info.mmio_size;
    kargs.out_fault_count = info.fault_count;
    kargs.out_fault_iova = info.fault_iova;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

/* ---- Capability-bound device handles (device_open and friends) ---- */

static int a20_device_cap_error(int error)
{
    switch (error) {
    case 0: return A20_OK;
    case -EACCES: return -A20_ERR_ACCESS;
    case -ENODEV:
    case -ENOENT: return -A20_ERR_NOT_FOUND;
    case -EBUSY: return -A20_ERR_BUSY;
    case -EOPNOTSUPP: return -A20_ERR_NOT_SUPPORTED;
    case -E2BIG: return -A20_ERR_NO_MEMORY;
    default: return -A20_ERR_INVALID_ARGUMENT;
    }
}

int64_t sys_a20_device_open(const a20_syscall_args_t *args)
{
    a20_device_open_args_t *uargs =
        (a20_device_open_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_device_open_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    if (!a20_device_open_args_valid(&kargs))
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    if (!cur || !cur->mm)
        return -A20_ERR_BAD_HANDLE;
    /* Device capabilities are the raw-hardware grant, as for the legacy
     * device_claim path: require CAP_SYS_RAWIO in the initial namespace. */
    if (!userns_capable(cur, userns_init_ns(), 17))
        return -A20_ERR_PERM;
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;

    struct a20_device_cap *cap = NULL;
    int ret;
    if (kargs.bus == A20_DEVICE_BUS_PCI) {
        ret = device_cap_open_pci((uint16_t)kargs.segment,
                                  (uint16_t)kargs.vendor,
                                  (uint16_t)kargs.device, kargs.index,
                                  kargs.rights, cur->pid, &cap);
    } else if (kargs.bus == A20_DEVICE_BUS_MMIO) {
        ret = device_cap_open_mmio(kargs.phys_base, kargs.length,
                                   kargs.rights, cur->pid, &cap);
    } else {
        return -A20_ERR_INVALID_ARGUMENT;
    }
    if (ret < 0 || !cap)
        return a20_device_cap_error(ret);

    int64_t handle = a20_handle_install(ht, cap, A20_OBJ_DEVICE_CAP,
                                        A20_RIGHT_READ | A20_RIGHT_WRITE |
                                        A20_RIGHT_MAP | A20_RIGHT_STAT |
                                        A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                        A20_RIGHT_CONTROL);
    if (handle < 0) {
        device_cap_put(cap);
        return handle;
    }
    kargs.out_handle = (a20_handle_t)handle;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0) {
        (void)a20_handle_remove(ht, (a20_handle_t)handle);
        return -A20_ERR_FAULT;
    }
    return A20_OK;
}

int64_t sys_a20_device_get_resource(const a20_syscall_args_t *args)
{
    a20_device_resource_args_t *uargs =
        (a20_device_resource_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_device_resource_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    if (kargs.size != sizeof(kargs) || kargs.version != 1)
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;
    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.device,
                                               A20_OBJ_DEVICE_CAP,
                                               A20_RIGHT_READ, &entry);
    if (r < 0)
        return r;
    resource_t res;
    int ret = device_cap_get_resource(entry.object, kargs.type,
                                      (int)kargs.index, &res);
    a20_object_release(entry.object, entry.type);
    if (ret < 0)
        return a20_device_cap_error(ret);
    kargs.out_type = (uint32_t)res.type;
    kargs.out_flags = res.flags;
    kargs.out_start = res.start;
    kargs.out_size = res.end >= res.start ? res.end - res.start + 1U : 0;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

int64_t sys_a20_device_map_resource(const a20_syscall_args_t *args)
{
    a20_device_map_resource_args_t *uargs =
        (a20_device_map_resource_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_device_map_resource_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    if (kargs.size != sizeof(kargs) || kargs.version != 1)
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;
    a20_handle_entry_t entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.device,
                                               A20_OBJ_DEVICE_CAP,
                                               A20_RIGHT_MAP, &entry);
    if (r < 0)
        return r;
    uint64_t va = 0;
    int ret = device_cap_map_resource(entry.object, cur->mm, (int)kargs.index,
                                      kargs.prot, cur->pid, &va);
    a20_object_release(entry.object, entry.type);
    if (ret < 0)
        return a20_device_cap_error(ret);
    kargs.out_addr = va;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

int64_t sys_a20_device_bind_irq(const a20_syscall_args_t *args)
{
    a20_device_bind_irq_args_t *uargs =
        (a20_device_bind_irq_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_device_bind_irq_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    if (kargs.size != sizeof(kargs) || kargs.version != 1)
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;
    a20_handle_entry_t cap_entry, queue_entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.device,
                                               A20_OBJ_DEVICE_CAP,
                                               A20_RIGHT_CONTROL, &cap_entry);
    if (r < 0)
        return r;
    r = a20_handle_lookup_ref_internal(ht, kargs.queue, A20_OBJ_EVENT_QUEUE,
                                       A20_RIGHT_READ, &queue_entry);
    if (r < 0) {
        a20_object_release(cap_entry.object, cap_entry.type);
        return r;
    }
    int ret = device_cap_bind_irq(cap_entry.object, (int)kargs.index,
                                  (a20_eventq_t *)queue_entry.object,
                                  kargs.user_data, cur->pid);
    a20_object_release(queue_entry.object, queue_entry.type);
    a20_object_release(cap_entry.object, cap_entry.type);
    return a20_device_cap_error(ret);
}

int64_t sys_a20_device_map_dma(const a20_syscall_args_t *args)
{
    a20_device_map_dma_args_t *uargs =
        (a20_device_map_dma_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_device_map_dma_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);
    if (kargs.size != sizeof(kargs) || kargs.version != 1)
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;
    a20_handle_entry_t cap_entry, vmo_entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, kargs.device,
                                               A20_OBJ_DEVICE_CAP,
                                               A20_RIGHT_CONTROL, &cap_entry);
    if (r < 0)
        return r;
    r = a20_handle_lookup_ref_internal(ht, kargs.vmo, A20_OBJ_MEMORY,
                                       A20_RIGHT_READ | A20_RIGHT_WRITE,
                                       &vmo_entry);
    if (r < 0) {
        a20_object_release(cap_entry.object, cap_entry.type);
        return r;
    }
    struct vmo *vmo = (struct vmo *)vmo_entry.object;
    uint64_t iova = 0;
    uint64_t flags = spin_lock_irqsave(&vmo->lock);
    uint32_t npages = vmo->page_count;
    spin_unlock_irqrestore(&vmo->lock, flags);
    int ret = device_cap_map_dma(cap_entry.object, vmo, cur->pid, &iova);
    a20_object_release(vmo_entry.object, vmo_entry.type);
    a20_object_release(cap_entry.object, cap_entry.type);
    if (ret < 0)
        return a20_device_cap_error(ret);
    kargs.out_iova = iova;
    kargs.out_npages = npages;
    if (a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}
