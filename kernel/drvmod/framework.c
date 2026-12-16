/*
 * A20OS kernel driver framework.
 *
 * The ONLY kernel API surface available to driver modules (see the
 * drv_export_table below — the loader resolves driver symbols exclusively
 * against this table).  Framework objects: devices with validated MMIO
 * mappings and interrupt registrations, plus a curated bridge into the
 * unified driver core (driver_register & friends) and the hwapi layer
 * (ioport/DMA/IRQ/delay) so that module drivers can implement full class
 * devices (block/net/audio/...) with the same driver_t model as built-in
 * drivers.
 *
 * MMIO: every supported architecture maps physical memory at
 * PAGE_OFFSET + phys in the kernel direct map; the framework validates the
 * range against the platform's mapped window before handing the VA out.
 *
 * Interrupt handling: drv_register_isr() bridges to the hwapi IRQ table
 * (request_irq), which is fed by the arch IRQ dispatch
 * (driver_irq_dispatch).  Vector numbers are validated against the
 * hwapi line limit.
 */

#include "drvmod/export.h"
#include "drivers/dma/dma_mapping.h"
#include "mm/vmo.h"
#include "drivers/iommu/riscv_iommu.h"
#include "drivers/iommu/amd_iommu.h"
#include "drivers/core/fence.h"
#include "drivers/core/queue.h"
#include "drivers/core/protocol.h"
#include "drivers/core/workqueue.h"
#include "drivers/firmware/firmware.h"
#include "drvmod/drvmod.h"
#include "drvmod/lifecycle.h"
#include "driver-sdk/a20_drv_sdk.h"

#include "drivers/gpio/firmware_input.h"
#include "drivers/iommu.h"
#include "drivers/clk.h"
#include "drivers/reset.h"
#include "drivers/gpio.h"
#include "drivers/pinctrl.h"
#include "drivers/i2c/i2c.h"
#include "net/stack.h"
#include "proc/userns.h"
#include "core/bootargs.h"
#ifdef CONFIG_SHARED_DEVICE_CALL
#include "core/shared_device_call.h"
#include "core/shared_mmio.h"
#endif
#include "core/klog.h"
#include "core/string.h"
#include "core/stdio.h"
#include "core/panic.h"
#include "core/lock.h"
#include "core/cpu.h"
#include "core/perf.h"
#include "core/diagnostics.h"
#include "core/trace.h"
#include "core/progress.h"
#include "core/random.h"
#include "proc/proc.h"
#include "proc/signal.h"
#include "sys/usercopy.h"
#include "drivers/core/driver_core.h"
#include "driver-sdk/a20_drv_sdk_v2.h"
#include "drivers/dma/memory.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/pci_msix.h"
#include "drivers/bus/pci_msi.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/bus/virtio_transport.h"
#include "drivers/char/uart.h"
#include "drivers/char/fbcon.h"
#include "core/timekeeping.h"
#ifdef CONFIG_X86_64
#include "firmware/irq.h"
#include "drivers/core/user_mapping.h"
#include "mm/vm.h"
#include "platform.h"
#endif
extern void input_mux_wake(void);
/* GCC may lower a module's bit scan to this libgcc ABI helper on targets
 * without a native count-trailing-zeros instruction (notably RV64G). The
 * kernel links the same compiler runtime, but modules resolve only exports. */
extern int __ctzdi2(uint64_t value);
#include "core/sync.h"
#include "core/timer.h"
#include "proc/park.h"
#include "mm/frame.h"
#include "mm/mm.h"
#include "mm/slab.h"
#include "drivers/gpu/gpu_core.h"
#include "drivers/usb/usb.h"
#include "net/stack.h"

#define DRV_MAX_IRQ_VECTOR 255   /* hwapi IRQ line limit (0..255) */
#define DRV_MAX_ISRS 64

typedef struct drv_isr_entry {
    int used;
    uint32_t irq;
    void (*isr)(void *ctx);
    void *ctx;
} drv_isr_entry_t;

/* Per-device MMIO mapping cache for drv_map_mmio/drv_read32/drv_write32.
 * Keyed by the unified device_t the module bound to. */
typedef struct drv_mmio_entry {
    struct drv_mmio_entry *next;
    void *dev;
    uintptr_t va;
    uint64_t size;
} drv_mmio_entry_t;

static spinlock_t drv_framework_lock = SPINLOCK_INIT;
static drv_isr_entry_t drv_isr_table[DRV_MAX_ISRS];
/* Module MMIO mappings grow with the number of bound devices; the old
 * eight-entry array silently refused the ninth driver. */
static drv_mmio_entry_t *drv_mmio_cache;

/* ---- allocation ---- */

void *drv_alloc(size_t size)
{
    return kmalloc(size);
}

void drv_free(void *ptr)
{
    if (ptr)
        kfree(ptr);
}

void drv_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    klog_write("%s", buf);
}

/* ---- MMIO ---- */

static drv_mmio_entry_t *drv_mmio_find(void *dev)
{
    for (drv_mmio_entry_t *entry = drv_mmio_cache; entry; entry = entry->next)
        if (entry->dev == dev)
            return entry;
    return NULL;
}

uintptr_t drv_map_mmio(void *dev, uintptr_t phys, size_t size)
{
    if (!dev || size == 0 || size > 64 * 1024 * 1024)
        return 0;
    drv_mmio_entry_t *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return 0;
    void *mapping = arch_device_map_mmio(phys, size, 0);
    if (!mapping) {
        kfree(entry);
        return 0;
    }
    entry->dev = dev;
    entry->va = (uintptr_t)mapping;
    entry->size = size;
    uint64_t flags = spin_lock_irqsave(&drv_framework_lock);
    if (drv_mmio_find(dev)) {
        spin_unlock_irqrestore(&drv_framework_lock, flags);
        arch_device_unmap_mmio(mapping, size);
        kfree(entry);
        return 0;
    }
    entry->next = drv_mmio_cache;
    drv_mmio_cache = entry;
    spin_unlock_irqrestore(&drv_framework_lock, flags);
    return entry->va;
}

void drv_unmap_mmio(void *dev)
{
    if (!dev)
        return;
    uint64_t flags = spin_lock_irqsave(&drv_framework_lock);
    drv_mmio_entry_t *dead = NULL;
    for (drv_mmio_entry_t **at = &drv_mmio_cache; *at; at = &(*at)->next) {
        if ((*at)->dev != dev)
            continue;
        dead = *at;
        *at = dead->next;
        break;
    }
    spin_unlock_irqrestore(&drv_framework_lock, flags);
    if (!dead)
        return;
    arch_device_unmap_mmio((void *)dead->va, (size_t)dead->size);
    kfree(dead);
}

uint32_t drv_read32(void *dev, uintptr_t off)
{
    if (!dev)
        return 0;
    uint64_t flags = spin_lock_irqsave(&drv_framework_lock);
    drv_mmio_entry_t *e = drv_mmio_find(dev);
    uint32_t v = 0;
    if (e && e->va && off + 4 <= e->size)
        v = *(volatile uint32_t *)((char *)e->va + off);
    spin_unlock_irqrestore(&drv_framework_lock, flags);
    return v;
}

void drv_write32(void *dev, uintptr_t off, uint32_t val)
{
    if (!dev)
        return;
    uint64_t flags = spin_lock_irqsave(&drv_framework_lock);
    drv_mmio_entry_t *e = drv_mmio_find(dev);
    if (e && e->va && off + 4 <= e->size)
        *(volatile uint32_t *)((char *)e->va + off) = val;
    spin_unlock_irqrestore(&drv_framework_lock, flags);
}

/* ---- port-mapped I/O (x86) ---- */

uint8_t drv_in8(uint16_t port)
{
    return ioport_read8(port);
}

void drv_out8(uint16_t port, uint8_t value)
{
    ioport_write8(port, value);
}

/* ---- DMA ---- */

/* The drv_env contract is identical on the kernel, user and module placements
 * and none of them carries a device_t, so this entry point is the unconstrained
 * one: it allocates from the full 64-bit window.  A module driver that owns a
 * device_t must call dma_set_mask() and dma_alloc_coherent(dev, ...) instead,
 * both of which the framework exports. */
void *drv_dma_alloc_coherent(size_t size, uint64_t *dma_handle)
{
    return dma_alloc_coherent(NULL, size, dma_handle);
}

void drv_dma_free_coherent(void *vaddr, size_t size, uint64_t dma_handle)
{
    dma_free_coherent(vaddr, size, dma_handle);
}

uint64_t drv_dma_range_end(uint64_t pa)
{
    const pfa_range_t *range = pfa_range_for_pa(pa);
    return range ? range->end : 0;
}

/* ---- interrupts (bridged to hwapi) ---- */

static int drv_isr_trampoline(int irq, void *priv)
{
    (void)irq;
    drv_isr_entry_t *e = (drv_isr_entry_t *)priv;
    if (!e || !e->isr)
        return 0;
    e->isr(e->ctx);
    return 1;
}

int drv_register_isr(uint32_t irq, void (*isr)(void *ctx), void *ctx)
{
    if (!isr || irq == 0)
        return -EINVAL;
    if (irq > DRV_MAX_IRQ_VECTOR) {
        klog_event(KLOG_ERR, "DRV", "irq %u out of range\n", irq);
        return -ERANGE;
    }
    uint64_t flags = spin_lock_irqsave(&drv_framework_lock);
    for (int i = 0; i < DRV_MAX_ISRS; i++) {
        if (drv_isr_table[i].used && drv_isr_table[i].irq == irq) {
            spin_unlock_irqrestore(&drv_framework_lock, flags);
            return -EBUSY;
        }
        if (!drv_isr_table[i].used) {
            drv_isr_table[i].used = 1;
            drv_isr_table[i].irq = irq;
            drv_isr_table[i].isr = isr;
            drv_isr_table[i].ctx = ctx;
            spin_unlock_irqrestore(&drv_framework_lock, flags);
            return request_irq(irq, drv_isr_trampoline, 0, &drv_isr_table[i]);
        }
    }
    spin_unlock_irqrestore(&drv_framework_lock, flags);
    return -ENOSPC;
}

void drv_unregister_isr(uint32_t irq, void *ctx)
{
    (void)ctx;
    uint64_t flags = spin_lock_irqsave(&drv_framework_lock);
    for (int i = 0; i < DRV_MAX_ISRS; i++) {
        if (drv_isr_table[i].used && drv_isr_table[i].irq == irq) {
            drv_isr_table[i].used = 0;
            spin_unlock_irqrestore(&drv_framework_lock, flags);
            free_irq(irq, &drv_isr_table[i]);
            return;
        }
    }
    spin_unlock_irqrestore(&drv_framework_lock, flags);
}

/* ---- delay / time ---- */

void drv_udelay(unsigned usecs)
{
    udelay(usecs);
}

void drv_mdelay(unsigned msecs)
{
    mdelay(msecs);
}

uint64_t drv_clock_ticks(void)
{
    return clock_get_ticks();
}

bool drv_current_can_access_raw_io(void)
{
    return userns_capable(proc_current(), userns_init_ns(), CAP_SYS_RAWIO);
}

/* ---- unified driver core bridge ---- */

int drv_driver_register(void *drv)
{
    return driver_register((driver_t *)drv);
}

int drv_driver_unregister(void *drv)
{
    return driver_unregister((driver_t *)drv);
}

void *drv_device_get_resource(void *dev, int type, int index)
{
    return (void *)device_get_resource((device_t *)dev,
                                       (enum resource_type)type, index);
}

int drv_device_set_devfs_name(void *dev, const char *name)
{
    return device_set_devfs_name((device_t *)dev, name);
}

int drv_device_set_devfs_name_indexed(void *dev, const char *base)
{
    return device_set_devfs_name_indexed((device_t *)dev, base);
}

void drv_driver_probe_all(void)
{
    driver_probe_all();
}

/* ---- Stable Binary Driver SDK v1 bridge ---- */

typedef struct sdk_v1_binding {
    driver_t drv;
    struct sdk_v1_binding *next;
    struct drvmod_registration registration;
    const a20_sdk_driver_v1_t *spec;
    device_id_t *id_table;
    firmware_device_id_t *firmware_ids;
    char_dev_ops_t char_ops;
    net_dev_ops_t net_ops;
    block_dev_ops_t block_ops;
    input_dev_ops_t input_ops;
} sdk_v1_binding_t;

static sdk_v1_binding_t *sdk_v1_bindings;

static sdk_v1_binding_t *sdk_v1_from_dev(device_t *dev)
{
    if (!dev || !dev->drv)
        return NULL;
    return (sdk_v1_binding_t *)dev->drv;
}

static int sdk_v1_probe(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !drvmod_registration_admits_probe(&b->registration))
        return -ENODEV;
    if (b->registration.owner) {
        int ret = device_probe_use_remove(dev);
        if (ret)
            return ret;
    }
    if (!b->spec->probe)
        return 0;
    return b->spec->probe((a20_sdk_dev_t)dev);
}

static int sdk_v1_remove(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->remove)
        return 0;
    return b->spec->remove((a20_sdk_dev_t)dev);
}

static void sdk_v1_quiesce(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (b && b->spec && b->spec->quiesce)
        b->spec->quiesce((a20_sdk_dev_t)dev);
}

static int sdk_v1_char_read(device_t *dev, void *buf, size_t count)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->char_ops || !b->spec->char_ops->read)
        return -ENOSYS;
    return b->spec->char_ops->read((a20_sdk_dev_t)dev, buf, count);
}

static int sdk_v1_char_write(device_t *dev, const void *buf, size_t count)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->char_ops || !b->spec->char_ops->write)
        return -ENOSYS;
    return b->spec->char_ops->write((a20_sdk_dev_t)dev, buf, count);
}

static int sdk_v1_char_ioctl(device_t *dev, unsigned long req, void *arg)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->char_ops || !b->spec->char_ops->ioctl)
        return -ENOTTY;
    return b->spec->char_ops->ioctl((a20_sdk_dev_t)dev, req, arg);
}

static int sdk_v1_char_poll(device_t *dev, short events)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->char_ops || !b->spec->char_ops->poll)
        return 0;
    return b->spec->char_ops->poll((a20_sdk_dev_t)dev, events);
}

static int sdk_v1_net_open(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->open)
        return 0;
    return b->spec->net_ops->open((a20_sdk_dev_t)dev);
}

static int sdk_v1_net_stop(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->stop)
        return 0;
    return b->spec->net_ops->stop((a20_sdk_dev_t)dev);
}

static int sdk_v1_net_send(device_t *dev, const void *pkt, size_t len)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->send)
        return -ENOSYS;
    return b->spec->net_ops->send((a20_sdk_dev_t)dev, pkt, len);
}

static int sdk_v1_net_recv(device_t *dev, void *buf, size_t maxlen)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->recv)
        return -EAGAIN;
    return b->spec->net_ops->recv((a20_sdk_dev_t)dev, buf, maxlen);
}

static const uint8_t *sdk_v1_net_mac(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->mac)
        return NULL;
    return b->spec->net_ops->mac((a20_sdk_dev_t)dev);
}

static void sdk_v1_net_poll(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (b && b->spec && b->spec->net_ops && b->spec->net_ops->poll)
        b->spec->net_ops->poll((a20_sdk_dev_t)dev);
}

static int sdk_v1_net_ioctl(device_t *dev, unsigned long req, void *arg)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->ioctl)
        return -ENOTTY;
    return b->spec->net_ops->ioctl((a20_sdk_dev_t)dev, req, arg);
}

static int sdk_v1_net_link_up(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->net_ops || !b->spec->net_ops->link_up)
        return 1;
    return b->spec->net_ops->link_up((a20_sdk_dev_t)dev);
}

static int sdk_v1_block_read(device_t *dev, uint64_t lba, void *buf, size_t sectors)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->block_ops || !b->spec->block_ops->read)
        return -ENOSYS;
    return b->spec->block_ops->read((a20_sdk_dev_t)dev, lba, buf, sectors);
}

static int sdk_v1_block_write(device_t *dev, uint64_t lba, const void *buf, size_t sectors)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->block_ops || !b->spec->block_ops->write)
        return -ENOSYS;
    return b->spec->block_ops->write((a20_sdk_dev_t)dev, lba, buf, sectors);
}

static int sdk_v1_block_flush(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->block_ops || !b->spec->block_ops->flush)
        return 0;
    return b->spec->block_ops->flush((a20_sdk_dev_t)dev);
}

static int sdk_v1_block_ioctl(device_t *dev, unsigned long req, void *arg)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->block_ops || !b->spec->block_ops->ioctl)
        return -ENOTTY;
    return b->spec->block_ops->ioctl((a20_sdk_dev_t)dev, req, arg);
}

static uint64_t sdk_v1_block_capacity(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->block_ops || !b->spec->block_ops->capacity)
        return 0;
    return b->spec->block_ops->capacity((a20_sdk_dev_t)dev);
}

static uint32_t sdk_v1_block_sector_size(device_t *dev)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->block_ops || !b->spec->block_ops->sector_size)
        return 512;
    return b->spec->block_ops->sector_size((a20_sdk_dev_t)dev);
}

static int sdk_v1_input_read(device_t *dev, void *buf, size_t count)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->input_ops || !b->spec->input_ops->read)
        return -ENOSYS;
    return b->spec->input_ops->read((a20_sdk_dev_t)dev, buf, count);
}

static int sdk_v1_input_ioctl(device_t *dev, unsigned long req, void *arg)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->input_ops || !b->spec->input_ops->ioctl)
        return -ENOTTY;
    return b->spec->input_ops->ioctl((a20_sdk_dev_t)dev, req, arg);
}

static int sdk_v1_input_poll(device_t *dev, short events)
{
    sdk_v1_binding_t *b = sdk_v1_from_dev(dev);
    if (!b || !b->spec || !b->spec->input_ops || !b->spec->input_ops->poll)
        return 0;
    return b->spec->input_ops->poll((a20_sdk_dev_t)dev, events);
}

static void sdk_v1_binding_free(sdk_v1_binding_t *binding)
{
    drvmod_untrack_registration(&binding->registration);
    kfree(binding->id_table);
    kfree(binding->firmware_ids);
    kfree(binding);
}

static int sdk_v1_withdraw(struct drvmod_registration *registration)
{
    sdk_v1_binding_t *binding = (void *)((char *)registration -
                                       offsetof(sdk_v1_binding_t, registration));
    int ret = driver_unregister(&binding->drv);
    if (ret)
        return ret;
    sdk_v1_binding_t **link = &sdk_v1_bindings;
    while (*link != binding)
        link = &(*link)->next;
    *link = binding->next;
    sdk_v1_binding_free(binding);
    return 0;
}

static int sdk_bind_tables(sdk_v1_binding_t *b, const a20_sdk_driver_v1_t *spec)
{
    if (spec->id_table) {
        size_t n = 0;
        while (spec->id_table[n].vendor != 0 || spec->id_table[n].device != 0)
            n++;
        b->id_table = kcalloc(n + 1, sizeof(device_id_t));
        if (!b->id_table)
            return -ENOMEM;
        for (size_t i = 0; i < n; i++) {
            /* SDK match entries leave subsystem fields zero when they mean
             * "any"; the core uses VENDOR_ANY/DEVICE_ANY, not zero. */
            b->id_table[i].vendor = spec->id_table[i].vendor;
            b->id_table[i].device = spec->id_table[i].device;
            b->id_table[i].subvendor = spec->id_table[i].subvendor
                                           ? spec->id_table[i].subvendor
                                           : VENDOR_ANY;
            b->id_table[i].subdevice = spec->id_table[i].subdevice
                                           ? spec->id_table[i].subdevice
                                           : DEVICE_ANY;
        }
        b->drv.id_table = b->id_table;
    }

    if (spec->firmware_ids) {
        size_t n = 0;
        while (spec->firmware_ids[n])
            n++;
        b->firmware_ids = kcalloc(n + 1, sizeof(firmware_device_id_t));
        if (!b->firmware_ids)
            return -ENOMEM;
        for (size_t i = 0; i < n; i++)
            b->firmware_ids[i].id = spec->firmware_ids[i];
        b->drv.firmware_ids = b->firmware_ids;
    }
    return 0;
}

static int sdk_bind_class_ops(sdk_v1_binding_t *b, const a20_sdk_driver_v1_t *spec,
                              uint32_t class_type)
{
    if (class_type == DEV_CLASS_CHAR && spec->char_ops) {
        if (spec->char_ops->struct_size < sizeof(*spec->char_ops))
            return -EINVAL;
        b->char_ops = (char_dev_ops_t){
            .read = sdk_v1_char_read, .write = sdk_v1_char_write,
            .ioctl = sdk_v1_char_ioctl, .poll = sdk_v1_char_poll,
        };
        b->drv.class_ops = &b->char_ops;
    } else if (class_type == DEV_CLASS_NET && spec->net_ops) {
        if (spec->net_ops->struct_size < sizeof(*spec->net_ops))
            return -EINVAL;
        b->net_ops = (net_dev_ops_t){
            .open = sdk_v1_net_open, .stop = sdk_v1_net_stop,
            .send = sdk_v1_net_send, .recv = sdk_v1_net_recv,
            .mac = sdk_v1_net_mac, .poll = sdk_v1_net_poll,
            .ioctl = sdk_v1_net_ioctl, .link_up = sdk_v1_net_link_up,
        };
        b->drv.class_ops = &b->net_ops;
    } else if (class_type == DEV_CLASS_BLOCK &&
               spec->struct_size >= sizeof(*spec) && spec->block_ops) {
        if (spec->block_ops->struct_size < sizeof(*spec->block_ops))
            return -EINVAL;
        b->block_ops = (block_dev_ops_t){
            .read = sdk_v1_block_read, .write = sdk_v1_block_write,
            .flush = sdk_v1_block_flush, .ioctl = sdk_v1_block_ioctl,
            .capacity = sdk_v1_block_capacity,
            .sector_size = sdk_v1_block_sector_size,
        };
        b->drv.class_ops = &b->block_ops;
    } else if (class_type == DEV_CLASS_INPUT &&
               spec->struct_size >= sizeof(*spec) && spec->input_ops) {
        if (spec->input_ops->struct_size < sizeof(*spec->input_ops))
            return -EINVAL;
        b->input_ops = (input_dev_ops_t){
            .read = sdk_v1_input_read, .ioctl = sdk_v1_input_ioctl,
            .poll = sdk_v1_input_poll,
        };
        b->drv.class_ops = &b->input_ops;
    }
    return 0;
}

static int sdk_register_locked(const a20_sdk_driver_v1_t *spec, uint32_t abi)
{
    if (!spec || spec->struct_size < offsetof(a20_sdk_driver_v1_t, block_ops) ||
        spec->sdk_abi != abi || !spec->name || !spec->name[0])
        return -EINVAL;
    for (sdk_v1_binding_t *at = sdk_v1_bindings; at; at = at->next)
        if (at->spec == spec)
            return -EEXIST;

    bus_type_t *bus = NULL;
    if (spec->bus == A20_SDK_BUS_PLATFORM) bus = &platform_bus;
    else if (spec->bus == A20_SDK_BUS_PCI) bus = &pci_bus;
    else if (spec->bus != A20_SDK_BUS_NONE) return -EINVAL;

    static const uint32_t k_class_map[] = {
        [A20_SDK_CLASS_NONE]  = DEV_CLASS_NONE,
        [A20_SDK_CLASS_CHAR]  = DEV_CLASS_CHAR,
        [A20_SDK_CLASS_BLOCK] = DEV_CLASS_BLOCK,
        [A20_SDK_CLASS_NET]   = DEV_CLASS_NET,
        [A20_SDK_CLASS_INPUT] = DEV_CLASS_INPUT,
    };
    if (spec->class_type >= sizeof(k_class_map) / sizeof(k_class_map[0]))
        return -EINVAL;
    uint32_t class_type = k_class_map[spec->class_type];

    sdk_v1_binding_t *b = kcalloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;

    b->registration.withdraw = sdk_v1_withdraw;
    size_t spec_bytes = spec->struct_size < sizeof(*spec) ? spec->struct_size : sizeof(*spec);
    int rc = drvmod_track_registration(spec, spec_bytes, &b->registration);
    if (rc || (b->registration.owner && !spec->remove)) {
        sdk_v1_binding_free(b);
        return rc ? rc : -EINVAL;
    }
    b->spec = spec;
    b->drv.name = spec->name;
    b->drv.bus = bus;
    b->drv.class_type = class_type;
    b->drv.irq_optional = spec->irq_optional ? 1 : 0;
    b->drv.probe = sdk_v1_probe;
    b->drv.remove = sdk_v1_remove;
    b->drv.quiesce = spec->quiesce ? sdk_v1_quiesce : NULL;

    rc = sdk_bind_tables(b, spec);
    if (!rc) rc = sdk_bind_class_ops(b, spec, class_type);
    if (!rc) rc = driver_register(&b->drv);
    if (rc) {
        sdk_v1_binding_free(b);
        return rc;
    }
    b->next = sdk_v1_bindings;
    sdk_v1_bindings = b;
    return 0;
}

int drv_sdk_register_v1(const a20_sdk_driver_v1_t *spec)
{
    driver_lifecycle_begin();
    int ret = sdk_register_locked(spec, A20_DRIVER_ABI_SDK_V1);
    driver_lifecycle_end();
    return ret;
}

/* SDK v2 keeps the v1 registration record layout: the stable class vtables
 * remain the only way to publish a device, while the v2 primitives are
 * resolved as individual exported functions.  A separate entry point makes
 * the ABI declaration explicit instead of silently accepting a v2 spec
 * through the v1 symbol. */
int drv_sdk_register_v2(const a20_sdk_driver_v1_t *spec)
{
    driver_lifecycle_begin();
    int ret = sdk_register_locked(spec, A20_DRIVER_ABI_SDK_V2);
    driver_lifecycle_end();
    return ret;
}

int drv_sdk_unregister_v1(const a20_sdk_driver_v1_t *spec)
{
    if (!spec)
        return -EINVAL;
    int ret = -ENOENT;
    driver_lifecycle_begin();
    for (sdk_v1_binding_t *b = sdk_v1_bindings; b; b = b->next) {
        if (b->spec != spec)
            continue;
        ret = sdk_v1_withdraw(&b->registration);
        break;
    }
    driver_lifecycle_end();
    return ret;
}

int drv_sdk_dev_get_resource(a20_sdk_dev_t dev, uint32_t type, int index,
                             a20_sdk_resource_t *out)
{
    if (!dev || !out)
        return -EINVAL;
    enum resource_type rtype = RES_UNUSED;
    switch (type) {
    case A20_SDK_RES_IRQ:    rtype = RES_IRQ; break;
    case A20_SDK_RES_MMIO:   rtype = RES_MMIO; break;
    case A20_SDK_RES_DMA:    rtype = RES_DMA; break;
    case A20_SDK_RES_MEM:    rtype = RES_MEM; break;
    case A20_SDK_RES_IOPORT: rtype = RES_IOPORT; break;
    default: return -EINVAL;
    }
    resource_t *r = device_get_resource((device_t *)dev, rtype, index);
    if (!r)
        return -ENOENT;
    out->type = type;
    out->flags = r->flags;
    out->start = r->start;
    out->end = r->end;
    return 0;
}

int drv_sdk_dev_set_devfs_name(a20_sdk_dev_t dev, const char *name)
{
    return device_set_devfs_name((device_t *)dev, name);
}

int drv_sdk_dev_map_mmio(a20_sdk_dev_t dev, int index, void **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    device_t *device = (device_t *)dev;
    int ret = device_probe_use_remove(device);
    if (ret)
        return ret;
    resource_t *resource = device_get_resource(device, RES_MMIO, index);
    if (!resource)
        return -ENOENT;
    return device_map_resource_exclusive(device, resource, out);
}

struct sdk_v1_irq {
    int (*handler)(void *);
    void *context;
    uint32_t number;
    bool installed;
};

static int sdk_v1_irq_dispatch(int irq, void *opaque)
{
    struct sdk_v1_irq *action = opaque;
    (void)irq;
    return action->handler(action->context) != 0;
}

static int sdk_v1_irq_stop(void *opaque)
{
    struct sdk_v1_irq *action = opaque;
    if (action->installed) {
        free_irq(action->number, action);
        action->installed = false;
    }
    return 0;
}

static void sdk_v1_irq_release(void *opaque)
{
    sdk_v1_irq_stop(opaque);
    kfree(opaque);
}

int drv_sdk_dev_request_irq(a20_sdk_dev_t dev, int index,
                            int (*handler)(void *), void *context)
{
    if (!dev || !handler)
        return -EINVAL;
    device_t *device = (device_t *)dev;
    resource_t *resource = device_get_resource(device, RES_IRQ, index);
    if (!resource || resource->start > UINT32_MAX || resource->start != resource->end)
        return -ENOENT;
    struct sdk_v1_irq *action = kcalloc(1, sizeof(*action));
    if (!action)
        return -ENOMEM;
    *action = (struct sdk_v1_irq){.handler = handler, .context = context,
                                 .number = (uint32_t)resource->start};
    int ret = device_add_execution_action(device, sdk_v1_irq_stop,
                                          sdk_v1_irq_release, action);
    if (ret) {
        kfree(action);
        return ret;
    }
    ret = request_irq(action->number, sdk_v1_irq_dispatch, 0, action);
    if (ret) {
        (void)device_release_resource_action(device, sdk_v1_irq_release, action);
        return ret;
    }
    action->installed = true;
    return 0;
}

void *drv_sdk_dev_get_priv(a20_sdk_dev_t dev)
{
    return dev ? ((device_t *)dev)->drv_priv : NULL;
}

void drv_sdk_dev_set_priv(a20_sdk_dev_t dev, void *priv)
{
    if (dev)
        ((device_t *)dev)->drv_priv = priv;
}

const char *drv_sdk_dev_name(a20_sdk_dev_t dev)
{
    return dev ? ((device_t *)dev)->name : NULL;
}

/* ---- export table (the loader's symbol whitelist) ---- */

/* Ports without module-specific symbols need no additional exports.  A
 * one-entry sentinel keeps bounds-based diagnostics valid in builds whose
 * architecture does not provide drvmod_exports.c. */
__attribute__((weak)) const struct drv_export arch_drv_export_table[] = {
    { "", NULL },
};
__attribute__((weak)) const unsigned arch_drv_export_count = 1;

struct drv_export_runtime {
    struct drv_export_runtime *next;
    const struct drv_export *table;
    unsigned count;
};
static struct drv_export_runtime *g_drv_exports;
static spinlock_t g_drv_exports_lock = SPINLOCK_INIT;

#define DRV_EXPORT_HASH_BITS 11u
#define DRV_EXPORT_HASH_SIZE (1u << DRV_EXPORT_HASH_BITS)
#define DRV_EXPORT_HASH_MASK (DRV_EXPORT_HASH_SIZE - 1u)
static uint16_t g_drv_export_hash[DRV_EXPORT_HASH_SIZE];
static uint8_t g_drv_export_hash_ready;

static uint32_t drv_export_hash_name(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static void drv_export_hash_init(void)
{
    uint64_t flags = spin_lock_irqsave(&g_drv_exports_lock);
    if (!g_drv_export_hash_ready && drv_export_count < DRV_EXPORT_HASH_SIZE - 1u) {
        for (unsigned i = 0; i < drv_export_count; i++) {
            uint32_t slot = drv_export_hash_name(drv_export_table[i].name) &
                            DRV_EXPORT_HASH_MASK;
            while (g_drv_export_hash[slot])
                slot = (slot + 1u) & DRV_EXPORT_HASH_MASK;
            g_drv_export_hash[slot] = (uint16_t)(i + 1u);
        }
        __atomic_store_n(&g_drv_export_hash_ready, 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_drv_exports_lock, flags);
}

int drv_export_register(const struct drv_export *table, unsigned count)
{
    if (!table || !count)
        return -EINVAL;
    struct drv_export_runtime *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return -ENOMEM;
    entry->table = table;
    entry->count = count;
    uint64_t flags = spin_lock_irqsave(&g_drv_exports_lock);
    for (struct drv_export_runtime *at = g_drv_exports; at; at = at->next) {
        if (at->table == table) {
            spin_unlock_irqrestore(&g_drv_exports_lock, flags);
            kfree(entry);
            return -EEXIST;
        }
    }
    entry->next = g_drv_exports;
    __atomic_store_n(&g_drv_exports, entry, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g_drv_exports_lock, flags);
    return 0;
}

void drv_export_unregister(const struct drv_export *table)
{
    if (!table)
        return;
    uint64_t flags = spin_lock_irqsave(&g_drv_exports_lock);
    for (struct drv_export_runtime **at = &g_drv_exports; *at;
         at = &(*at)->next) {
        if ((*at)->table != table)
            continue;
        struct drv_export_runtime *dead = *at;
        __atomic_store_n(at, dead->next, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&g_drv_exports_lock, flags);
        kfree(dead);
        return;
    }
    spin_unlock_irqrestore(&g_drv_exports_lock, flags);
}

const void *drv_export_resolve(const char *name)
{
    if (!name)
        return NULL;
    if (!__atomic_load_n(&g_drv_export_hash_ready, __ATOMIC_ACQUIRE))
        drv_export_hash_init();
    if (__atomic_load_n(&g_drv_export_hash_ready, __ATOMIC_ACQUIRE)) {
        uint32_t slot = drv_export_hash_name(name) & DRV_EXPORT_HASH_MASK;
        while (g_drv_export_hash[slot]) {
            const struct drv_export *e = &drv_export_table[g_drv_export_hash[slot] - 1u];
            if (strcmp(e->name, name) == 0)
                return e->addr;
            slot = (slot + 1u) & DRV_EXPORT_HASH_MASK;
        }
    } else {
        for (unsigned i = 0; i < drv_export_count; i++)
            if (strcmp(drv_export_table[i].name, name) == 0)
                return drv_export_table[i].addr;
    }
    if (__atomic_load_n(&g_drv_exports, __ATOMIC_ACQUIRE)) {
        uint64_t flags = spin_lock_irqsave(&g_drv_exports_lock);
        for (struct drv_export_runtime *at = g_drv_exports; at; at = at->next)
            for (unsigned i = 0; i < at->count; i++)
                if (strcmp(at->table[i].name, name) == 0) {
                    const void *addr = at->table[i].addr;
                    spin_unlock_irqrestore(&g_drv_exports_lock, flags);
                    return addr;
                }
        spin_unlock_irqrestore(&g_drv_exports_lock, flags);
    }
    for (unsigned i = 0; i < arch_drv_export_count; i++)
        if (arch_drv_export_table[i].name &&
            strcmp(arch_drv_export_table[i].name, name) == 0)
            return arch_drv_export_table[i].addr;
    return NULL;
}
extern bus_type_t platform_bus;

const struct drv_export drv_export_table[] = {
#ifdef CONFIG_SHARED_DEVICE_CALL
    { "shared_device_poll", (void *)shared_device_poll },
    { "shared_mmio_read",   (void *)shared_mmio_read },
    { "shared_mmio_write",  (void *)shared_mmio_write },
#endif
    { "strncpy",             strncpy },
    { "memset",              memset },
    { "memcpy",              memcpy },
    { "__ctzdi2",            __ctzdi2 },
    { "memcmp",              memcmp },
    { "strcmp",              strcmp },
    { "strlen",              strlen },
    { "strstr",              strstr },
    { "drv_alloc",           drv_alloc },
    { "drv_free",            drv_free },
    { "drv_log",             drv_log },
    /* Native asynchronous driver runtime. Providers and producers retain
     * their module until domain disposal / final fence signal has returned. */
    { "driver_dma_domain_create", driver_dma_domain_create },
    { "driver_dma_domain_create_checked", driver_dma_domain_create_checked },
    { "driver_dma_domain_create_managed", driver_dma_domain_create_managed },
    { "driver_dma_domain_create_managed_policy", driver_dma_domain_create_managed_policy },
    { "driver_dma_policy_create", driver_dma_policy_create },
    { "driver_dma_policy_get", driver_dma_policy_get },
    { "driver_dma_policy_put", driver_dma_policy_put },
    { "driver_dma_policy_check", driver_dma_policy_check },
    { "driver_dma_domain_shutdown", driver_dma_domain_shutdown },
    { "riscv_iommu_dma_domain_create", riscv_iommu_dma_domain_create },
    { "riscv_iommu_dma_fault_poll", riscv_iommu_dma_fault_poll },
    { "riscv_iommu_dma_watch_start", riscv_iommu_dma_watch_start },
    { "riscv_iommu_dma_watch_stop", riscv_iommu_dma_watch_stop },
    { "iommu_stream_provider_register", (void *)iommu_stream_provider_register },
    { "iommu_stream_provider_unregister", (void *)iommu_stream_provider_unregister },
    { "iommu_stream_attach", (void *)iommu_stream_attach },
    { "iommu_stream_activate", (void *)iommu_stream_activate },
    { "iommu_stream_fault_poll", (void *)iommu_stream_fault_poll },
    { "iommu_stream_dma_info", (void *)iommu_stream_dma_info },
    { "iommu_stream_detach", (void *)iommu_stream_detach },
    { "driver_dma_domain_create_direct", driver_dma_domain_create_direct },
    { "driver_dma_domain_get", driver_dma_domain_get },
    { "driver_dma_domain_put", driver_dma_domain_put },
    { "driver_dma_map_pages", driver_dma_map_pages },
    { "driver_dma_map_buffer", driver_dma_map_buffer },
    { "driver_dma_map_vmo", driver_dma_map_vmo },
    { "driver_dma_map_owned_vmo", (void *)driver_dma_map_owned_vmo },
    { "driver_dma_mapping_count", driver_dma_mapping_count },
    { "driver_dma_page_address", driver_dma_page_address },
    { "driver_dma_mapping_sync_for_device", driver_dma_mapping_sync_for_device },
    { "driver_dma_mapping_sync_for_cpu", driver_dma_mapping_sync_for_cpu },
    { "driver_dma_unmap_pages", driver_dma_unmap_pages },
    { "driver_dma_try_unmap_pages", driver_dma_try_unmap_pages },
    { "device_add_protocol", (void *)device_add_protocol },
    { "device_endpoint_get", (void *)device_endpoint_get },
    { "driver_endpoint_get", (void *)driver_endpoint_get },
    { "driver_endpoint_put", (void *)driver_endpoint_put },
    { "driver_endpoint_protocol_count", (void *)driver_endpoint_protocol_count },
    { "driver_endpoint_protocol_info", (void *)driver_endpoint_protocol_info },
    { "driver_protocol_begin", (void *)driver_protocol_begin },
    { "driver_protocol_end", (void *)driver_protocol_end },
    { "class_net_read_stats", (void *)class_net_read_stats },
    { "driver_queue_create", driver_queue_create },
    { "driver_queue_get", driver_queue_get },
    { "driver_queue_put", driver_queue_put },
    { "driver_queue_start", driver_queue_start },
    { "driver_queue_run", driver_queue_run },
    { "driver_queue_stop", driver_queue_stop },
    { "driver_queue_status", driver_queue_status },
    { "driver_request_create", driver_request_create },
    { "driver_request_get", driver_request_get },
    { "driver_request_put", driver_request_put },
    { "driver_request_submit", driver_request_submit },
    { "driver_request_complete", driver_request_complete },
    { "driver_request_cancel", driver_request_cancel },
    { "driver_request_command", driver_request_command },
    { "driver_request_memory", driver_request_memory },
    { "driver_request_fence", driver_request_fence },
    { "driver_request_private", driver_request_private },
    { "driver_request_set_private", driver_request_set_private },
    { "driver_fence_create", driver_fence_create },
    { "driver_fence_get", driver_fence_get },
    { "driver_fence_put", driver_fence_put },
    { "driver_fence_signal", driver_fence_signal },
    { "driver_fence_status", driver_fence_status },
    { "driver_fence_wait", driver_fence_wait },
    { "driver_fence_watch_create", driver_fence_watch_create },
    { "driver_fence_watch_try_remove", driver_fence_watch_try_remove },
    { "driver_workqueue_create", driver_workqueue_create },
    { "driver_work_create", driver_work_create },
    { "driver_work_get", driver_work_get },
    { "driver_work_put", driver_work_put },
    { "driver_work_schedule", driver_work_schedule },
    { "driver_work_reschedule", driver_work_reschedule },
    { "driver_work_cancel_sync", driver_work_cancel_sync },
    { "driver_workqueue_flush", driver_workqueue_flush },
    { "driver_workqueue_destroy", driver_workqueue_destroy },
    { "driver_firmware_source_create", driver_firmware_source_create },
    { "driver_firmware_source_create_vfs", driver_firmware_source_create_vfs },
    { "driver_firmware_source_open_directory", driver_firmware_source_open_directory },
    { "driver_firmware_source_get", driver_firmware_source_get },
    { "driver_firmware_source_put", driver_firmware_source_put },
    { "driver_firmware_load", driver_firmware_load },
    { "driver_firmware_from_memory", driver_firmware_from_memory },
    { "driver_firmware_get", driver_firmware_get },
    { "driver_firmware_put", driver_firmware_put },
    { "driver_firmware_data", driver_firmware_data },
    { "driver_firmware_size", driver_firmware_size },
    { "drv_map_mmio",        drv_map_mmio },
    { "device_map_mmio",     device_map_mmio },
    { "device_map_resource", device_map_resource },
    { "device_map_resource_exclusive", device_map_resource_exclusive },
    { "device_claim_resource", device_claim_resource },
    { "driver_resource_request", driver_resource_request },
    { "driver_resource_request_checked", driver_resource_request_checked },
    { "driver_resource_check_range", driver_resource_check_range },
    { "driver_resource_check_claims", driver_resource_check_claims },
    { "driver_resource_release", driver_resource_release },
    { "driver_memory_reserve", driver_memory_reserve },
    { "driver_memory_release", driver_memory_release },
    { "arch_device_map_mmio", arch_device_map_mmio },
    { "arch_device_unmap_mmio", arch_device_unmap_mmio },
    { "device_add_resource_action", device_add_resource_action },
    { "fw_node_match_id", fw_node_match_id },
    { "fw_node_has_property", fw_node_has_property },
    { "fw_node_read_u32", fw_node_read_u32 },
    { "fw_node_read_u64", fw_node_read_u64 },
    { "fw_node_read_string", fw_node_read_string },
    { "device_find_get_by_firmware_id", device_find_get_by_firmware_id },
    { "device_find_get_by_mmio", device_find_get_by_mmio },
    { "device_add_dependency", device_add_dependency },
    { "clk_provider_register", (void *)clk_provider_register },
    { "clk_provider_unregister", (void *)clk_provider_unregister },
    { "clk_get", (void *)clk_get },
    { "clk_enable", (void *)clk_enable },
    { "clk_disable", (void *)clk_disable },
    { "clk_read", (void *)clk_read },
    { "clk_put", (void *)clk_put },
    { "reset_controller_register", (void *)reset_controller_register },
    { "reset_controller_unregister", (void *)reset_controller_unregister },
    { "reset_control_get", (void *)reset_control_get },
    { "reset_control_assert", (void *)reset_control_assert },
    { "reset_control_deassert", (void *)reset_control_deassert },
    { "reset_control_status", (void *)reset_control_status },
    { "reset_control_put", (void *)reset_control_put },
    { "gpio_chip_register", (void *)gpio_chip_register },
    { "gpio_chip_unregister", (void *)gpio_chip_unregister },
    { "gpio_get", (void *)gpio_get },
    { "gpio_get_value", (void *)gpio_get_value },
    { "gpio_get_output", (void *)gpio_get_output },
    { "gpio_set_value", (void *)gpio_set_value },
    { "gpio_direction_input", (void *)gpio_direction_input },
    { "gpio_direction_output", (void *)gpio_direction_output },
    { "gpio_put", (void *)gpio_put },
    { "pinctrl_controller_register", (void *)pinctrl_controller_register },
    { "pinctrl_controller_unregister", (void *)pinctrl_controller_unregister },
    { "pinctrl_get", (void *)pinctrl_get },
    { "pinctrl_pin_read", (void *)pinctrl_pin_read },
    { "pinctrl_pin_write", (void *)pinctrl_pin_write },
    { "pinctrl_pin_update", (void *)pinctrl_pin_update },
    { "pinctrl_put", (void *)pinctrl_put },
    { "device_get", device_get },
    { "device_put", device_put },
    { "drv_unmap_mmio",      drv_unmap_mmio },
    { "drv_read32",          drv_read32 },
    { "drv_write32",         drv_write32 },
    { "drv_in8",             drv_in8 },
    { "drv_out8",            drv_out8 },
    { "drv_dma_alloc_coherent",       drv_dma_alloc_coherent },
    { "drv_dma_free_coherent",        drv_dma_free_coherent },
    { "drv_dma_range_end",            drv_dma_range_end },
    { "drv_register_isr",    drv_register_isr },
    { "drv_unregister_isr",  drv_unregister_isr },
    { "drv_udelay",          drv_udelay },
    { "drv_mdelay",          drv_mdelay },
    { "drv_clock_ticks",     drv_clock_ticks },
    /* unified driver core bridge */
    { "drv_driver_register", drv_driver_register },
    { "drv_driver_unregister", drv_driver_unregister },
    { "drv_device_get_resource", drv_device_get_resource },
    /* Node-name request for a module's class device (e.g. /dev/vport0).  The
     * name string itself has to live in the module's own memory, so the core
     * takes a raw pointer instead of being exported directly. */
    { "drv_device_set_devfs_name", drv_device_set_devfs_name },
    { "drv_device_set_devfs_name_indexed", drv_device_set_devfs_name_indexed },
    { "drv_driver_probe_all", drv_driver_probe_all },
    /* Stable binary Driver SDK v1 */
    { "drv_sdk_register_v1", drv_sdk_register_v1 },
    { "drv_sdk_register_v2", drv_sdk_register_v2 },
    { "drv_sdk_unregister_v1", drv_sdk_unregister_v1 },
    { "drv_sdk_dev_get_resource", drv_sdk_dev_get_resource },
    { "drv_sdk_dev_map_mmio", drv_sdk_dev_map_mmio },
    { "drv_sdk_dev_request_irq", drv_sdk_dev_request_irq },
    { "drv_sdk_dev_set_devfs_name", drv_sdk_dev_set_devfs_name },
    { "drv_sdk_dev_get_priv", drv_sdk_dev_get_priv },
    { "drv_sdk_dev_set_priv", drv_sdk_dev_set_priv },
    { "drv_sdk_dev_name", drv_sdk_dev_name },
    /* Stable Driver SDK v2: opaque DMA/SG, IRQ, PCI/MSI, workqueue and fence
     * primitives.  Modules compiled for A20_DRIVER_ABI_SDK_V2 resolve these
     * names instead of internal driver_t layouts. */
    { "drv_sdk_v2_dma_domain_create", (void *)drv_sdk_v2_dma_domain_create },
    { "drv_sdk_v2_dma_domain_create_direct", (void *)drv_sdk_v2_dma_domain_create_direct },
    { "drv_sdk_v2_dma_domain_destroy", (void *)drv_sdk_v2_dma_domain_destroy },
    { "drv_sdk_v2_dma_map_pages", (void *)drv_sdk_v2_dma_map_pages },
    { "drv_sdk_v2_dma_map_vmo", (void *)drv_sdk_v2_dma_map_vmo },
    { "drv_sdk_v2_dma_mapping_count", (void *)drv_sdk_v2_dma_mapping_count },
    { "drv_sdk_v2_dma_page_address", (void *)drv_sdk_v2_dma_page_address },
    { "drv_sdk_v2_dma_sync_for_device", (void *)drv_sdk_v2_dma_sync_for_device },
    { "drv_sdk_v2_dma_sync_for_cpu", (void *)drv_sdk_v2_dma_sync_for_cpu },
    { "drv_sdk_v2_dma_unmap", (void *)drv_sdk_v2_dma_unmap },
    { "drv_sdk_v2_dma_buffer_create", (void *)drv_sdk_v2_dma_buffer_create },
    { "drv_sdk_v2_dma_buffer_destroy", (void *)drv_sdk_v2_dma_buffer_destroy },
    { "drv_sdk_v2_dma_buffer_data", (void *)drv_sdk_v2_dma_buffer_data },
    { "drv_sdk_v2_dma_buffer_address", (void *)drv_sdk_v2_dma_buffer_address },
    { "drv_sdk_v2_dma_buffer_size", (void *)drv_sdk_v2_dma_buffer_size },
    { "drv_sdk_v2_irq_sync", (void *)drv_sdk_v2_irq_sync },
    { "drv_sdk_v2_pci_read8", (void *)drv_sdk_v2_pci_read8 },
    { "drv_sdk_v2_pci_read16", (void *)drv_sdk_v2_pci_read16 },
    { "drv_sdk_v2_pci_read32", (void *)drv_sdk_v2_pci_read32 },
    { "drv_sdk_v2_pci_write16", (void *)drv_sdk_v2_pci_write16 },
    { "drv_sdk_v2_pci_write32", (void *)drv_sdk_v2_pci_write32 },
    { "drv_sdk_v2_pci_find_capability", (void *)drv_sdk_v2_pci_find_capability },
    { "drv_sdk_v2_pci_msix_vectors_alloc", (void *)drv_sdk_v2_pci_msix_vectors_alloc },
    { "drv_sdk_v2_pci_msix_release", (void *)drv_sdk_v2_pci_msix_release },
    { "drv_sdk_v2_pci_msix_enable", (void *)drv_sdk_v2_pci_msix_enable },
    { "drv_sdk_v2_pci_msix_program", (void *)drv_sdk_v2_pci_msix_program },
    { "drv_sdk_v2_pci_msix_commit", (void *)drv_sdk_v2_pci_msix_commit },
    { "drv_sdk_v2_pci_msix_disable", (void *)drv_sdk_v2_pci_msix_disable },
    { "drv_sdk_v2_workqueue_create", (void *)drv_sdk_v2_workqueue_create },
    { "drv_sdk_v2_work_create", (void *)drv_sdk_v2_work_create },
    { "drv_sdk_v2_work_get", (void *)drv_sdk_v2_work_get },
    { "drv_sdk_v2_work_put", (void *)drv_sdk_v2_work_put },
    { "drv_sdk_v2_work_schedule", (void *)drv_sdk_v2_work_schedule },
    { "drv_sdk_v2_work_cancel_sync", (void *)drv_sdk_v2_work_cancel_sync },
    { "drv_sdk_v2_workqueue_flush", (void *)drv_sdk_v2_workqueue_flush },
    { "drv_sdk_v2_workqueue_destroy", (void *)drv_sdk_v2_workqueue_destroy },
    { "drv_sdk_v2_fence_create", (void *)drv_sdk_v2_fence_create },
    { "drv_sdk_v2_fence_get", (void *)drv_sdk_v2_fence_get },
    { "drv_sdk_v2_fence_put", (void *)drv_sdk_v2_fence_put },
    { "drv_sdk_v2_fence_signal", (void *)drv_sdk_v2_fence_signal },
    { "drv_sdk_v2_fence_status", (void *)drv_sdk_v2_fence_status },
    { "drv_sdk_v2_fence_wait", (void *)drv_sdk_v2_fence_wait },
    { "drv_sdk_v2_fence_watch_create", (void *)drv_sdk_v2_fence_watch_create },
    { "drv_sdk_v2_fence_watch_remove", (void *)drv_sdk_v2_fence_watch_remove },
    { "drv_sdk_v2_register_display", (void *)drv_sdk_v2_register_display },
    { "drv_sdk_v2_register_audio", (void *)drv_sdk_v2_register_audio },
    { "drv_sdk_v2_register_usb", (void *)drv_sdk_v2_register_usb },
    { "drv_sdk_v2_unregister_class", (void *)drv_sdk_v2_unregister_class },
    { "device_get_resource",  (void *)device_get_resource },
    { "device_find_get_by_class",  (void *)device_find_get_by_class },
    /* platform bus IRQ resource channel.  A module-bound platform device
     * learns its line from the same board resource -- or, on RISC-V, the same
     * device-tree `interrupts` property -- a built-in driver reads, so the
     * fallback decision (line published -> request_irq, otherwise poll) is
     * made once, in the driver, instead of per package.  Without this export
     * dw-sdio.a20drv is rejected at load with "unresolved symbol
     * 'platform_device_irq'" and the SD card disappears with it. */
    { "platform_device_irq",  (void *)platform_device_irq },
    /* Kernel command line.  A driver that chooses between an interrupt and a
     * polling fallback at probe has to be able to read a20.<driver>.poll, and
     * the cmdline is the only place that can say whether the machine this
     * image booted on wants the fallback.  bootargs_init() runs in kernel_main
     * before driver enumeration, so the value is always readable by probe.
     * It is also how a driver that owns a hardware data plane takes a runtime
     * override -- e1000's a20.e1000.poll=1 forces the polling path on hardware
     * where an interrupt would otherwise be claimed.  The export has to exist
     * even for a module that never polls: the loader rejects a package with an
     * unresolved symbol rather than let it load and misbehave. */
    { "drv_current_can_access_raw_io", drv_current_can_access_raw_io },
    { "driver_retry_deferred", driver_retry_deferred },
    { "platform_device_register", platform_device_register },
    { "platform_device_unregister", platform_device_unregister },
    { "i2c_adapter_alloc_nr", i2c_adapter_alloc_nr },
    { "i2c_adapter_add_for_device", i2c_adapter_add_for_device },
    { "i2c_adapter_remove", i2c_adapter_remove },
    { "i2c_adapter_get_for_device", i2c_adapter_get_for_device },
    { "i2c_adapter_put", i2c_adapter_put },
    { "gpio_firmware_input_get", gpio_firmware_input_get },
    { "gpio_firmware_input_pending", gpio_firmware_input_pending },
    { "net_stack_attach_interfaces", net_stack_attach_interfaces },
    { "net_stack_device_hwaddr", net_stack_device_hwaddr },
    { "proc_sleep_until", proc_sleep_until },
    { "klog_record_only", klog_record_only },
    { "memchr", memchr },
    { "memmove", memmove },
    { "bootargs_get",         (void *)bootargs_get },
    /* A class driver that initialises its own instance (rather than being
     * handed one by a bus scan) has to publish it, or device_find_get_by_class()
     * cannot see it and mount_setup_block_device() finds no disk. */
    { "device_register",     (void *)device_register },
    { "device_unregister",   (void *)device_unregister },
    { "device_probe_use_remove", (void *)device_probe_use_remove },
    { "device_add_remove_prepare", (void *)device_add_remove_prepare },
    { "device_add_execution_action", (void *)device_add_execution_action },
    { "driver_lifecycle_begin", (void *)driver_lifecycle_begin },
    { "driver_lifecycle_try_begin", (void *)driver_lifecycle_try_begin },
    { "driver_lifecycle_end", (void *)driver_lifecycle_end },
    { "platform_bus",        &platform_bus },
    /* PCI class-driver accessors (device_t-based; modules bind through
     * drv_driver_register with bus = &pci_bus) */
#ifdef CONFIG_X86_64
    { "drv_map_user_pages", drv_map_user_pages },
    { "mm_get", mm_get },
    { "mm_destroy", mm_destroy },
    { "mm_munmap", mm_munmap },
#endif
    { "pci_bus",             &pci_bus },
    { "pci_class_code",      (void *)pci_class_code },
    { "pci_device_id",       (void *)pci_device_id },
    { "pci_map_bar", pci_map_bar },
    { "pci_get_bar_resource", (void *)pci_get_bar_resource },
    { "pci_intx_irq",        (void *)pci_intx_irq },
    { "pci_enable_and_assign_bars", (void *)pci_enable_and_assign_bars },
    { "pci_find_capability", (void *)pci_find_capability },
    { "pci_cfg_read8", pci_cfg_read8 },
    { "pci_cfg_read16",      (void *)pci_cfg_read16 },
    { "pci_cfg_read32",      (void *)pci_cfg_read32 },
    { "pci_device_find_get", (void *)pci_device_find_get },
    { "pci_device_scope_get", (void *)pci_device_scope_get },
    { "pci_requester_reserve", (void *)pci_requester_reserve },
    { "pci_requester_reserve_segment", (void *)pci_requester_reserve_segment },
    { "pci_requester_release", (void *)pci_requester_release },
    { "device_is_registered", (void *)device_is_registered },
    { "amd_iommu_scope_get", (void *)amd_iommu_scope_get },
    { "amd_iommu_route_acquire", (void *)amd_iommu_route_acquire },
    { "amd_iommu_route_validate", (void *)amd_iommu_route_validate },
    { "amd_iommu_route_reserve", (void *)amd_iommu_route_reserve },
    { "amd_iommu_route_requesters", (void *)amd_iommu_route_requesters },
    { "amd_iommu_route_memory", (void *)amd_iommu_route_memory },
    { "amd_iommu_route_policy_create", (void *)amd_iommu_route_policy_create },
    { "amd_iommu_route_release", (void *)amd_iommu_route_release },
    { "pci_cfg_write16",     (void *)pci_cfg_write16 },
    { "pci_cfg_write32",     (void *)pci_cfg_write32 },
    /* message-signalled interrupts: capability parse, table programming and
     * the vector allocator the table entries name */
    { "pci_msi_capability",  (void *)pci_msi_capability },
    { "pci_msi_enable",      (void *)pci_msi_enable },
    { "pci_msi_disable",     (void *)pci_msi_disable },
    { "pci_msix_capability", (void *)pci_msix_capability },
    { "pci_msix_enable",     (void *)pci_msix_enable },
    { "pci_msix_program_vector", (void *)pci_msix_program_vector },
    { "pci_msix_set_vector_mask", (void *)pci_msix_set_vector_mask },
    /* Which CPU a message-signalled entry is aimed at: read back, and move */
    { "pci_msix_set_affinity", (void *)pci_msix_set_affinity },
    { "pci_msix_get_affinity", (void *)pci_msix_get_affinity },
    { "pci_msix_commit",     (void *)pci_msix_commit },
    { "pci_msix_disable",    (void *)pci_msix_disable },
    { "irq_alloc_vectors",   (void *)irq_alloc_vectors },
    { "irq_free_vectors",    (void *)irq_free_vectors },
    /* console input path (PS/2 module) */
    { "uart_receive_char",   (void *)uart_receive_char },
    /* scheduling / wait primitives used by module completion paths */
    { "proc_park_prepare",   (void *)proc_park_prepare },
    { "proc_yield",          (void *)proc_yield },
    { "signal_task_has_unblocked", (void *)signal_task_has_unblocked },
    { "arch_current_cpu_id", (void *)arch_current_cpu_id },
#if CONFIG_A20_DIAG_BOOT
    { "a20_diag_begin", (void *)a20_diag_begin },
    { "a20_diag_end", (void *)a20_diag_end },
#endif
#if CONFIG_A20_TRACE
    { "a20_trace_begin", (void *)a20_trace_begin },
    { "a20_trace_end", (void *)a20_trace_end },
    { "a20_trace_event", (void *)a20_trace_event },
#endif
#if CONFIG_A20_METRICS
    { "g_a20_perf_enabled", (void *)&g_a20_perf_enabled },
    { "g_a20_perf_generation", (void *)&g_a20_perf_generation },
    { "g_a20_perf_percpu", (void *)g_a20_perf_percpu },
#endif
    { "proc_park_commit",    (void *)proc_park_commit },
    { "proc_park_cancel",    (void *)proc_park_cancel },
    { "proc_park_finish",    (void *)proc_park_finish },
    { "proc_wake_q_init",    (void *)proc_wake_q_init },
    { "proc_wake_q_flush",   (void *)proc_wake_q_flush },
    { "wait_queue_init",     (void *)wait_queue_init },
    { "wait_queue_link",     (void *)wait_queue_link },
    { "wait_queue_unlink",   (void *)wait_queue_unlink },
    { "wait_queue_collect_one", (void *)wait_queue_collect_one },
    { "wait_queue_collect_all", (void *)wait_queue_collect_all },
    /* mutex + timer + log + allocator primitives */
    { "mutex_init",          (void *)mutex_init },
    { "mutex_trylock",       (void *)mutex_trylock },
    { "mutex_lock",          (void *)mutex_lock },
    { "mutex_unlock",        (void *)mutex_unlock },
    { "timer_get_ticks",     (void *)timer_get_ticks },
    { "clock_ticks_per_sec", (void *)clock_ticks_per_sec },
    /* The block progress bridge is gated on an aggregated pending bit; a
     * deployed virtio-blk module ORs it when it publishes a request. */
    { "kernel_progress_note_pending", (void *)kernel_progress_note_pending },
    /* Kernel entropy pool (kernel/core/random.c).  A hardware RNG module
     * (virtio-rng) feeds what it reads back into the pool that sys_getrandom()
     * and the ASLR/stack-canary seed draw from; without this entry the loader
     * rejects the package with an unresolved symbol rather than letting it
     * load and silently run with the entropy dropped.  random_reseed() is
     * callable from a module read path but not from an ISR -- it reaches
     * proc_current() through arch_entropy_sample(). */
    { "random_reseed",        (void *)random_reseed },
    { "random_fill",          (void *)random_fill },
    { "clock_get_ticks",     (void *)clock_get_ticks },
    { "klog_write",          (void *)klog_write },
    { "klog_write_ex",       (void *)klog_write_ex },
    { "klog_event_write",    (void *)klog_event_write },
    { "klog_level",          (void *)&klog_level },
    { "mdelay",              (void *)mdelay },
    { "udelay",              (void *)udelay },
    { "kmalloc",             (void *)kmalloc },
    { "kfree",               (void *)kfree },
    { "kcalloc",             (void *)kcalloc },
    /* DMA enhancements (aligned coherent + cache sync) plus the address mask:
     * a module that owns a device_t declares its window and then hands the
     * device to the allocator, so its handles are constrained the same way a
     * built-in driver's are. */
    { "driver_dma_buffer_create", (void *)driver_dma_buffer_create },
    { "driver_dma_buffer_get", (void *)driver_dma_buffer_get },
    { "driver_dma_buffer_put", (void *)driver_dma_buffer_put },
    { "driver_dma_buffer_data", (void *)driver_dma_buffer_data },
    { "driver_dma_buffer_address", (void *)driver_dma_buffer_address },
    { "driver_dma_buffer_size", (void *)driver_dma_buffer_size },
    { "dma_alloc_coherent_aligned", (void *)dma_alloc_coherent_aligned },
    { "dma_free_coherent_aligned",  (void *)dma_free_coherent_aligned },
    { "dma_get_mask", dma_get_mask },
    { "dma_set_mask",   (void *)dma_set_mask },
    { "dma_addr_ok",    (void *)dma_addr_ok },
    { "dma_range_ok",   (void *)dma_range_ok },
    { "dma_try_direct_buf", (void *)dma_try_direct_buf },
    { "dma_sync_for_cpu",    (void *)dma_sync_for_cpu },
    { "dma_sync_for_device", (void *)dma_sync_for_device },
    /* input mux wake path (vinput module ISRs) */
    { "input_mux_wake",      (void *)input_mux_wake },
    /* virtio PCI transport setup (vinput module PCI path) */
    { "pci_virtio_transport_init", (void *)pci_virtio_transport_init },
    { "virtio_transport_reset", (void *)virtio_transport_reset },
    { "timekeeping_wallclock_set_hw", (void *)timekeeping_wallclock_set_hw },
    { "timekeeping_wallclock_from_hw", (void *)timekeeping_wallclock_from_hw },
    /* lock / scheduler primitives used by inline spinlock helpers
     * (arch_irqs_enabled & friends are static inline and compile into
     * the module itself; only the extern calls below are exported) */
    { "spin_lock_contended", (void *)spin_lock_contended },
    { "proc_current",        (void *)proc_current },
    { "proc_task_pid",       (void *)proc_task_pid },
    { "printf",              (void *)printf },
    /* A module that formats into a fixed buffer needs the bounded variants.
     * Without these, any .a20drv whose driver builds a device name (or any
     * other small string) fails to load with "unresolved symbol
     * 'snprintf'", which takes the whole transport down with it -- the
     * aarch64 embedded build ships virtio-blk as a module, so its disks
     * silently vanished and /bin never mounted. */
    { "snprintf",            (void *)snprintf },
    { "vsnprintf",           (void *)vsnprintf },
    { "panic",               (void *)panic },
    /* hwapi passthroughs used by module class drivers */
    { "dma_alloc_coherent",  (void *)dma_alloc_coherent },
    { "dma_free_coherent",   (void *)dma_free_coherent },
    { "request_irq",         (void *)request_irq },
    { "free_irq",            (void *)free_irq },
    { "synchronize_irq",     (void *)synchronize_irq },
#ifdef CONFIG_X86_64
    /* Shared core lock headers use this function as the early-CPU fallback;
     * do not export the APIC lookup table or let modules own CPU topology. */
    { "x86_64_apic_to_cpu", (void *)x86_64_apic_to_cpu },
    { "ioport_read8", (void *)ioport_read8 },
    { "ioport_write8", (void *)ioport_write8 },
    { "ioport_read32", (void *)ioport_read32 },
    { "ioport_write32", (void *)ioport_write32 },
    /* Legacy i8042 routing: PS/2 is a loadable x86 module and must be able
     * to program GSI1/GSI12 before request_irq() unmasks the line. */
    { "arch_firmware_irq_map", (void *)arch_firmware_irq_map },
    { "firmware_legacy_irq_map", (void *)firmware_legacy_irq_map },
    { "x86_64_route_isa_irq_forced", (void *)x86_64_route_isa_irq_forced },
#endif
    { "irq_enable",          (void *)irq_enable },
    { "irq_disable",         (void *)irq_disable },
    /* frame allocator passthroughs (virtio-gpu framebuffer pages) */
    /* GPU class registry (virtio-gpu / vmsvga) */
    { "gpu_device_register",   (void *)gpu_device_register },
    { "gpu_device_physical_mapping_init", (void *)gpu_device_physical_mapping_init },
    { "gpu_device_physical_mapping_get", (void *)gpu_device_physical_mapping_get },
    { "gpu_device_unregister", (void *)gpu_device_unregister },
    { "gpu_device_get_default", (void *)gpu_device_get_default },
    { "gpu_device_default_get", (void *)gpu_device_default_get },
    { "gpu_device_access_begin", (void *)gpu_device_access_begin },
    { "gpu_device_capabilities_get", (void *)gpu_device_capabilities_get },
    { "gpu_device_default_begin", (void *)gpu_device_default_begin },
    { "gpu_device_access_end", (void *)gpu_device_access_end },
    { "class_device_binding_stopped", (void *)class_device_binding_stopped },
    { "device_release_resource_action", (void *)device_release_resource_action },
    { "gpu_device_scanout_get", (void *)gpu_device_scanout_get },
    { "gpu_scanout_put", (void *)gpu_scanout_put },
    { "vmo_create_contiguous", (void *)vmo_create_contiguous },
    { "vmo_create_resident", (void *)vmo_create_resident },
    { "vmo_contiguous_info", (void *)vmo_contiguous_info },
    { "vmo_ref", (void *)vmo_ref },
    { "vmo_release", (void *)vmo_release },
    /* user copy helpers (virtio-gpu 3D ioctl passthrough) */
    { "copy_from_user",        (void *)copy_from_user },
    { "copy_to_user",          (void *)copy_to_user },
    /* HID console bridging observes scanout ownership through a query;
     * modules do not receive the console state or take over rendering. */
    { "fbcon_active",            (void *)fbcon_active },
    /* USB core bridge (xhci / usb-hid / usb-hub / usb-storage) */
    { "usb_core_register_hcd",   (void *)usb_core_register_hcd },
    { "usb_core_unregister_hcd", (void *)usb_core_unregister_hcd },
    { "usb_core_alloc_address",  (void *)usb_core_alloc_address },
    { "usb_core_free_address",   (void *)usb_core_free_address },
    { "usb_control_msg",         (void *)usb_control_msg },
    { "usb_submit_urb",          (void *)usb_submit_urb },
    { "usb_device_poll",         (void *)usb_device_poll },
    { "usb_interface_release_endpoints", (void *)usb_interface_release_endpoints },
    /* Backend-neutral in-kernel network bridge. Loadable NICs never acquire a
     * protocol-private lock or enter FreeBSD/lwIP from their IRQ context. */
    { "net_stack_receive_progress",  (void *)net_stack_receive_progress },
    { "net_stack_protocol_progress", (void *)net_stack_protocol_progress },
    { "net_stack_timer_tick",        (void *)net_stack_timer_tick },
    { "net_stack_device_interrupt",  (void *)net_stack_device_interrupt },
    { "net_stack_work_pending",      (void *)net_stack_work_pending },
    { "net_stack_poll_waiter",       (void *)net_stack_poll_waiter },
};
const unsigned drv_export_count =
    sizeof(drv_export_table) / sizeof(drv_export_table[0]);
