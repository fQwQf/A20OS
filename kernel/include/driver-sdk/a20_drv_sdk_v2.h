#ifndef _A20_DRV_SDK_V2_H
#define _A20_DRV_SDK_V2_H

#include "a20_drv_sdk.h"

/* The kernel's ipc.h defines this when the header is used in-tree; the
 * standalone SDK build sees this guarded definition instead. */
#ifndef A20_HANDLE_T_DEFINED
#define A20_HANDLE_T_DEFINED
typedef uint32_t a20_handle_t;
#endif

/*
 * A20OS Stable Binary Driver SDK (v2).
 *
 * v1 exposed the opaque device handle and the four legacy classes.  v2 keeps
 * that ABI source-compatible and adds the primitives real PCIe and DMA
 * drivers need behind the same opaque handles:
 *
 *   - DMA domains and page-granular mappings (including non-contiguous VMOs
 *     and scatter/gather page lists),
 *   - aligned DMA buffers,
 *   - IRQ drain,
 *   - PCI config-space access and MSI-X setup,
 *   - workqueues and one-shot fences.
 *
 * The v2 functions never expose driver_t/device_t/resource_t layouts and are
 * resolved through the module export table.  A module built for v2 sets
 * sdk_abi = A20_DRIVER_ABI_SDK_V2 in its descriptor.
 */

#define A20_DRIVER_ABI_SDK_V2 0x00020001U

/* Register a driver whose descriptor advertises A20_DRIVER_ABI_SDK_V2.  The
 * registration record is the v1 one because the class vtables are unchanged;
 * this entry point only makes the ABI commitment explicit.  Pair it with
 * A20_SDK_DRIVER_DESCRIPTOR_V2() so the package descriptor and runtime agree. */
int drv_sdk_register_v2(const a20_sdk_driver_v1_t *spec);

typedef struct a20_sdk_dma_domain *a20_sdk_dma_domain_t;
typedef struct a20_sdk_dma_mapping *a20_sdk_dma_mapping_t;
typedef struct a20_sdk_dma_buffer *a20_sdk_dma_buffer_t;
typedef struct a20_sdk_workqueue *a20_sdk_workqueue_t;
typedef struct a20_sdk_work *a20_sdk_work_t;
typedef struct a20_sdk_fence *a20_sdk_fence_t;
typedef struct a20_sdk_fence_watch *a20_sdk_fence_watch_t;

/* Direction from the device's point of view. */
#define A20_SDK_DMA_TO_DEVICE   0U
#define A20_SDK_DMA_FROM_DEVICE 1U
#define A20_SDK_DMA_BIDIRECTIONAL 2U

/* ---- DMA domains and mappings ---- */

/* Allocate an IOMMU-backed domain for this device.  Fails closed with
 * -A20_SDK_ENOTSUP when the platform has no provider; v2 never degrades to
 * identity DMA implicitly (use drv_sdk_v2_dma_domain_create_direct for that
 * explicit, isolated opt-in). */
int drv_sdk_v2_dma_domain_create(a20_sdk_dev_t dev,
                                 a20_sdk_dma_domain_t *out);
int drv_sdk_v2_dma_domain_create_direct(a20_sdk_dev_t dev,
                                        a20_sdk_dma_domain_t *out);
void drv_sdk_v2_dma_domain_destroy(a20_sdk_dma_domain_t domain);

/* Map an array of order-0 page frames.  The physical page array is borrowed
 * for the duration of the call; the domain keeps its own references. */
int drv_sdk_v2_dma_map_pages(a20_sdk_dma_domain_t domain,
                             const uint64_t *pages, unsigned count,
                             uint32_t direction,
                             a20_sdk_dma_mapping_t *out);
/* Map a VMO range; resident (non-contiguous) VMOs are accepted. */
int drv_sdk_v2_dma_map_vmo(a20_sdk_dma_domain_t domain, a20_handle_t vmo,
                           unsigned first, unsigned count, uint32_t direction,
                           a20_sdk_dma_mapping_t *out);
unsigned drv_sdk_v2_dma_mapping_count(a20_sdk_dma_mapping_t mapping);
int drv_sdk_v2_dma_page_address(a20_sdk_dma_mapping_t mapping, unsigned page,
                                uint64_t *out_address);
int drv_sdk_v2_dma_sync_for_device(a20_sdk_dma_mapping_t mapping);
int drv_sdk_v2_dma_sync_for_cpu(a20_sdk_dma_mapping_t mapping);
void drv_sdk_v2_dma_unmap(a20_sdk_dma_mapping_t *mapping);

/* ---- Aligned DMA buffers ---- */

int drv_sdk_v2_dma_buffer_create(a20_sdk_dev_t dev, size_t size,
                                 size_t alignment, a20_sdk_dma_buffer_t *out);
void drv_sdk_v2_dma_buffer_destroy(a20_sdk_dma_buffer_t buffer);
void *drv_sdk_v2_dma_buffer_data(a20_sdk_dma_buffer_t buffer);
uint64_t drv_sdk_v2_dma_buffer_address(a20_sdk_dma_buffer_t buffer);
size_t drv_sdk_v2_dma_buffer_size(a20_sdk_dma_buffer_t buffer);

/* ---- IRQ ---- */

/* Wait until a handler already running on @irq returns.  Task context. */
int drv_sdk_v2_irq_sync(unsigned irq);

/* ---- PCI config space and MSI-X ---- */

int drv_sdk_v2_pci_read8(a20_sdk_dev_t dev, uint32_t offset, uint8_t *out);
int drv_sdk_v2_pci_read16(a20_sdk_dev_t dev, uint32_t offset, uint16_t *out);
int drv_sdk_v2_pci_read32(a20_sdk_dev_t dev, uint32_t offset, uint32_t *out);
int drv_sdk_v2_pci_write16(a20_sdk_dev_t dev, uint32_t offset, uint16_t value);
int drv_sdk_v2_pci_write32(a20_sdk_dev_t dev, uint32_t offset, uint32_t value);
int drv_sdk_v2_pci_find_capability(a20_sdk_dev_t dev, uint8_t cap_id,
                                   uint8_t *out_offset);
/* Allocate a PCI-core-owned MSI-X vector range.  The range stays owned by
 * core until drv_sdk_v2_pci_msix_release() or device unbind; drivers must not
 * call irq_free_vectors() on it themselves. */
int drv_sdk_v2_pci_msix_vectors_alloc(a20_sdk_dev_t dev, unsigned count,
                                      uint32_t *base_out);
/* Disable MSI-X and return the PCI-core-owned vector range.  The core also
 * runs this on device unbind, so a driver need not duplicate it. */
void drv_sdk_v2_pci_msix_release(a20_sdk_dev_t dev);
int drv_sdk_v2_pci_msix_enable(a20_sdk_dev_t dev, unsigned vectors);
int drv_sdk_v2_pci_msix_program(a20_sdk_dev_t dev, unsigned index,
                                uint32_t vector);
int drv_sdk_v2_pci_msix_commit(a20_sdk_dev_t dev);
void drv_sdk_v2_pci_msix_disable(a20_sdk_dev_t dev);

/* ---- Workqueues ---- */

a20_sdk_workqueue_t drv_sdk_v2_workqueue_create(void);
a20_sdk_work_t drv_sdk_v2_work_create(a20_sdk_workqueue_t queue,
                                      void (*callback)(void *), void *context);
void drv_sdk_v2_work_get(a20_sdk_work_t work);
void drv_sdk_v2_work_put(a20_sdk_work_t work);
int drv_sdk_v2_work_schedule(a20_sdk_work_t work, uint64_t deadline);
int drv_sdk_v2_work_cancel_sync(a20_sdk_work_t work, uint64_t deadline);
int drv_sdk_v2_workqueue_flush(a20_sdk_workqueue_t queue, uint64_t deadline);
int drv_sdk_v2_workqueue_destroy(a20_sdk_workqueue_t *queue, uint64_t deadline);

/* ---- Display / Audio / USB class adapters ---- */

#define A20_SDK_CLASS_DISPLAY 5U
#define A20_SDK_CLASS_AUDIO   6U
#define A20_SDK_CLASS_USB     7U

typedef struct a20_sdk_scanout_layout_v2 {
    uint32_t stride;
    uint32_t red_mask, green_mask, blue_mask, reserved_mask;
} a20_sdk_scanout_layout_v2_t;

#define A20_SDK_GPU_CAP_SCANOUT      (1ULL << 0)
#define A20_SDK_GPU_CAP_RENDER       (1ULL << 1)
#define A20_SDK_GPU_CAP_RAM_SCANOUT  (1ULL << 2)
#define A20_SDK_GPU_CAP_BOOT_SCANOUT (1ULL << 3)

typedef struct a20_sdk_display_ops_v2 {
    uint32_t struct_size;
    uint64_t capabilities;
    int (*get_info)(a20_sdk_dev_t dev, uint32_t *width, uint32_t *height,
                    uint32_t *bpp);
    int (*get_fb)(a20_sdk_dev_t dev, uint64_t *fb_paddr, size_t *fb_size);
    int (*flush)(a20_sdk_dev_t dev, uint32_t x, uint32_t y, uint32_t w,
                 uint32_t h);
    int (*ioctl)(a20_sdk_dev_t dev, unsigned long req, void *arg);
    int (*get_edid)(a20_sdk_dev_t dev, uint8_t *buf, size_t cap);
    int (*get_layout)(a20_sdk_dev_t dev,
                      a20_sdk_scanout_layout_v2_t *layout);
} a20_sdk_display_ops_v2_t;

typedef struct a20_sdk_audio_caps_v2 {
    uint32_t version;
    uint32_t flags;
    uint32_t min_rate;
    uint32_t max_rate;
} a20_sdk_audio_caps_v2_t;

typedef struct a20_sdk_audio_tone_v2 {
    uint32_t frequency_hz;
    uint32_t duration_ms;
} a20_sdk_audio_tone_v2_t;

typedef struct a20_sdk_audio_format_v2 {
    uint32_t rate;
    uint16_t channels;
    uint16_t format;
} a20_sdk_audio_format_v2_t;

typedef struct a20_sdk_audio_ops_v2 {
    uint32_t struct_size;
    a20_sdk_audio_caps_v2_t caps;
    a20_sdk_audio_format_v2_t pcm_format;
    int (*read)(a20_sdk_dev_t dev, void *buf, size_t count);
    int (*write)(a20_sdk_dev_t dev, const void *buf, size_t count);
    int (*set_format)(a20_sdk_dev_t dev,
                      const a20_sdk_audio_format_v2_t *format);
    int (*tone)(a20_sdk_dev_t dev, const a20_sdk_audio_tone_v2_t *tone);
    int (*stop)(a20_sdk_dev_t dev);
    int (*drain)(a20_sdk_dev_t dev);
    int (*poll)(a20_sdk_dev_t dev, short events);
    int (*ioctl)(a20_sdk_dev_t dev, unsigned long req, void *arg);
    int (*close)(a20_sdk_dev_t dev);
} a20_sdk_audio_ops_v2_t;

/* USB setup packet and controller-slot record, layout-compatible with the
 * kernel's packed wire/descriptor structures. */
typedef struct __attribute__((packed)) a20_sdk_usb_setup_v2 {
    uint8_t  request_type;
    uint8_t  request;
    uint16_t value;
    uint16_t index;
    uint16_t length;
} a20_sdk_usb_setup_v2_t;

typedef struct a20_sdk_usb_slot_v2 {
    uint8_t hcd;
    uint8_t address;
    uint8_t port;
} a20_sdk_usb_slot_v2_t;

typedef struct a20_sdk_usb_urb_v2 {
    void    *dev;
    void    *ep;
    uint8_t  transfer_type;
    uint8_t  direction;
    void    *buf;
    size_t   len;
    int      status;
    void   (*complete)(struct a20_sdk_usb_urb_v2 *urb);
    void    *ctx;
    size_t   actual_length;
} a20_sdk_usb_urb_v2_t;

typedef struct a20_sdk_usb_hcd_ops_v2 {
    uint32_t struct_size;
    unsigned max_ports;
    void    *context;             /* passed as the first callback argument */
    int  (*start)(void *context);
    int  (*poll)(void *context);
    int  (*reset_port)(void *context, unsigned port, uint8_t *speed);
    int  (*port_connected)(void *context, unsigned port);
    int  (*alloc_slot)(void *context, unsigned port, uint8_t speed,
                       uint8_t hub_slot, uint8_t address,
                       a20_sdk_usb_slot_v2_t *out);
    int  (*update_ep0_mps)(void *context, uint8_t slot, uint16_t max_packet);
    int  (*control)(void *context, uint8_t slot,
                    const a20_sdk_usb_setup_v2_t *setup, void *data);
    int  (*get_descriptor)(void *context, uint8_t slot, uint8_t type,
                           uint16_t len, void *buf);
    int  (*configure_endpoint)(void *context, void *dev, uint8_t addr,
                               uint8_t ep_type, uint16_t max_packet,
                               uint8_t interval);
    int  (*submit_interrupt)(void *context, a20_sdk_usb_urb_v2_t *urb);
    int  (*submit_bulk)(void *context, a20_sdk_usb_urb_v2_t *urb);
    int  (*abort_slot)(void *context, uint8_t slot);
    int  (*configure_hub)(void *context, void *dev, uint8_t ports,
                          uint8_t tt_think_time);
    int  (*release_endpoint)(void *context, void *dev, uint8_t addr);
} a20_sdk_usb_hcd_ops_v2_t;

typedef struct a20_sdk_class_driver_v2 {
    uint32_t struct_size;
    uint32_t sdk_abi;             /* A20_DRIVER_ABI_SDK_V2 */
    const char *name;
    uint32_t bus;                 /* A20_SDK_BUS_* */
    uint32_t class_type;          /* A20_SDK_CLASS_* */
    const a20_sdk_match_v1_t *id_table;
    const char *const *firmware_ids;
    int (*match)(a20_sdk_dev_t dev);
    int (*probe)(a20_sdk_dev_t dev);
    int (*remove)(a20_sdk_dev_t dev);
    void (*quiesce)(a20_sdk_dev_t dev);
    uint32_t irq_optional;
    uint32_t reserved;
    const void *ops;              /* class-specific v2 ops table */
} a20_sdk_class_driver_v2_t;

int drv_sdk_v2_register_display(const a20_sdk_class_driver_v2_t *spec);
int drv_sdk_v2_register_audio(const a20_sdk_class_driver_v2_t *spec);
int drv_sdk_v2_register_usb(const a20_sdk_class_driver_v2_t *spec);
int drv_sdk_v2_unregister_class(const a20_sdk_class_driver_v2_t *spec);

/* ---- One-shot fences ---- */

a20_sdk_fence_t drv_sdk_v2_fence_create(void);
void drv_sdk_v2_fence_get(a20_sdk_fence_t fence);
void drv_sdk_v2_fence_put(a20_sdk_fence_t fence);
int drv_sdk_v2_fence_signal(a20_sdk_fence_t fence, int error);
int drv_sdk_v2_fence_status(a20_sdk_fence_t fence);
int drv_sdk_v2_fence_wait(a20_sdk_fence_t fence, uint64_t deadline,
                          int interruptible);
int drv_sdk_v2_fence_watch_create(a20_sdk_fence_t fence,
                                  void (*notify)(void *, int), void *context,
                                  a20_sdk_fence_watch_t *out);
int drv_sdk_v2_fence_watch_remove(a20_sdk_fence_watch_t *watch);

#endif /* _A20_DRV_SDK_V2_H */
