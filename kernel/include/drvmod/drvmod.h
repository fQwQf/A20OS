#ifndef _DRVMOD_DRVMOD_H
#define _DRVMOD_DRVMOD_H

/*
 * A20OS kernel driver modules (drvmod).
 *
 * A driver module is an ELF relocatable object (ET_REL) loaded into the
 * kernel direct-map.  Its external symbols resolve ONLY against the driver
 * framework export table (kernel/drvmod/framework.c).  There is no second
 * driver model: a module registers the SAME unified `driver_t` that built-in
 * drivers use (via drv_driver_register), so probe/remove/class binding and
 * devfs publication all run through the driver core.
 *
 * The module's `.a20drv` ELF descriptor section (a20_driver_descriptor_t,
 * kernel/include/drivers/driver_descriptor.h) is the only driver metadata.
 *
 * Driver source model:
 *   uintptr_t DriverEntry(void);
 *     - registers a unified driver_t with drv_driver_register()
 *     - returns 0 on success (non-zero = keep module unbound)
 *
 * Binding: the driver core matches the registered driver_t against every
 * device the bus/board enumerated (device_register triggers the probe), so
 * a module never does its own matching.  The kernel driver manager loads
 * modules from the DriverStore; no per-module device table exists.
 */

#include "core/types.h"
#include "drivers/driver_descriptor.h"

/* Bound both the ELF on disk and its executable/data layout, including BSS. */
#define DRV_MOD_MAX_FILE_SIZE  (4U * 1024 * 1024)
#define DRV_MOD_MAX_IMAGE_SIZE (4U * 1024 * 1024)
#define DRV_MOD_MAX_NAME       64

/* ---- loader ---- */

/* Load an ELF driver module from an already-open file.  Returns a module
 * id (>= 0) or a negative errno.  Does not run DriverEntry yet. */
int drvmod_load(int fd, const char *name);

/* Load and run this module's entry in one lifecycle transaction. */
int drvmod_load_and_init(int fd, const char *name);

/* Withdraw opted-in SDK registrations and reclaim the image. A failed
 * withdrawal retains the module for retry. Resident modules return EBUSY. */
int drvmod_unload(int id);

/* Unload by the descriptor name or the requested load name. */
int drvmod_unload_by_name(const char *name);

/* Run DriverEntry for every loaded module.  Each module registers its
 * unified driver_t with the driver core. */
void drvmod_init_all(void);

/* ---- framework API (the only symbols driver modules may link) ---- */

void *drv_alloc(size_t size);
void  drv_free(void *ptr);
void  drv_log(const char *fmt, ...);

/* MMIO: maps phys range into the module's kernel window with validation.
 * Returns the direct-map VA (0 on failure); the mapping is cached on the
 * device token for drv_read32/drv_write32. */
uintptr_t drv_map_mmio(void *dev, uintptr_t phys, size_t size);
void  drv_unmap_mmio(void *dev);
uint32_t drv_read32(void *dev, uintptr_t off);
void  drv_write32(void *dev, uintptr_t off, uint32_t val);

/* Port-mapped I/O (x86). */
uint8_t drv_in8(uint16_t port);
void  drv_out8(uint16_t port, uint8_t value);

/* DMA: coherent, zeroed allocation with a stable device address.
 *
 * Unconstrained by design: the drv_env contract is byte-identical across the
 * kernel, user and module placements and none of them carries a device_t, so
 * this entry point always allocates from the full 64-bit window.  A driver that
 * owns a device_t must instead call the exported dma_set_mask() to declare the
 * window and dma_alloc_coherent(dev, ...) / dma_alloc_coherent_aligned(dev,
 * ...) to allocate inside it; all three are in the framework export table. */
void *drv_dma_alloc_coherent(size_t size, uint64_t *dma_handle);
void  drv_dma_free_coherent(void *vaddr, size_t size, uint64_t dma_handle);
/* End address of the RAM range containing @pa, or 0.  Modules use this to
 * decide whether a direct-map buffer is physically contiguous without
 * reaching into the frame allocator's global state. */
uint64_t drv_dma_range_end(uint64_t pa);

/* Delay / time. */
void  drv_udelay(unsigned usecs);
void  drv_mdelay(unsigned msecs);
uint64_t drv_clock_ticks(void);

/* Check raw I/O authority in the initial user namespace. */
bool drv_current_can_access_raw_io(void);

/* Interrupts: register a framework ISR on a physical IRQ vector. */
int   drv_register_isr(uint32_t irq, void (*isr)(void *ctx), void *ctx);
void  drv_unregister_isr(uint32_t irq, void *ctx);

/* ---- unified driver core bridge (module class drivers) ----
 * A module registers a full driver_t (kernel/include/drivers/core/driver_core.h)
 * into the kernel's unified driver model; probe/remove/class_ops live in
 * module memory and are called through the core like built-in drivers. */
int   drv_driver_register(void *drv);
int   drv_driver_unregister(void *drv);
void *drv_device_get_resource(void *dev, int type, int index);
void  drv_driver_probe_all(void);
/* Pick the devfs node name for a class device this module publishes (e.g.
 * /dev/vport0 instead of the generated /dev/charN).  Callable from probe()
 * only: publication copies the name when probe returns 0. */
int   drv_device_set_devfs_name(void *dev, const char *name);
/* Instance-aware variant: the first published device gets @base unchanged,
 * later ones get the first free "<base>-N".  Selection happens atomically
 * with class publication under the class registry lock. */
int   drv_device_set_devfs_name_indexed(void *dev, const char *base);

/* Arch hook (kernel/arch/<arch>/platform/arch_hooks.c): validates that the
 * physical range lies inside the platform's direct-map window.  Returns 0
 * to reject the mapping. */
int arch_drv_mmio_window_ok(uintptr_t phys, size_t size);

#endif /* _DRVMOD_DRVMOD_H */
