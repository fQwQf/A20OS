#ifndef _A20_DRV_SDK_H
#define _A20_DRV_SDK_H

#include "a20_sdk_types.h"
#include "a20_sdk_errno.h"
#include "a20_sdk_descriptor.h"

/*
 * A20OS Stable Binary Driver SDK (v1).
 *
 * Drivers compiled against this header use ONLY opaque device handles and
 * versioned, struct_size-guarded registration descriptors.  They do NOT
 * embed kernel-internal driver_t / device_t / *_ops_t layouts, and can be
 * built either out-of-tree (`make driver-sdk`) or in `drivers/external/`.
 */

typedef struct a20_sdk_dev *a20_sdk_dev_t;

/* Bus selectors for a20_sdk_driver_v1_t.bus. */
#define A20_SDK_BUS_NONE     0U
#define A20_SDK_BUS_PLATFORM 1U
#define A20_SDK_BUS_PCI      2U

/* Device class selectors for a20_sdk_driver_v1_t.class_type. */
#define A20_SDK_CLASS_NONE  0U
#define A20_SDK_CLASS_CHAR  1U
#define A20_SDK_CLASS_BLOCK 2U
#define A20_SDK_CLASS_NET   3U
#define A20_SDK_CLASS_INPUT 4U

/* Resource types for drv_sdk_dev_get_resource(). */
#define A20_SDK_RES_IRQ    1U
#define A20_SDK_RES_MMIO   2U
#define A20_SDK_RES_DMA    3U
#define A20_SDK_RES_MEM    4U
#define A20_SDK_RES_IOPORT 5U

typedef struct a20_sdk_resource {
    uint32_t type;
    uint32_t flags;
    uint64_t start;
    uint64_t end;
} a20_sdk_resource_t;

/* NULL-terminated or zero-terminated (vendor == 0 && device == 0) match list. */
typedef struct a20_sdk_match_v1 {
    uint32_t vendor;
    uint32_t device;
    uint32_t class_code;
    uint32_t class_mask;
    uint32_t subvendor;
    uint32_t subdevice;
} a20_sdk_match_v1_t;

typedef struct a20_sdk_char_ops_v1 {
    uint32_t struct_size;
    int (*read)(a20_sdk_dev_t dev, void *buf, size_t count);
    int (*write)(a20_sdk_dev_t dev, const void *buf, size_t count);
    int (*ioctl)(a20_sdk_dev_t dev, unsigned long req, void *arg);
    int (*poll)(a20_sdk_dev_t dev, short events);
} a20_sdk_char_ops_v1_t;

typedef struct a20_sdk_net_ops_v1 {
    uint32_t struct_size;
    int (*open)(a20_sdk_dev_t dev);
    int (*stop)(a20_sdk_dev_t dev);
    int (*send)(a20_sdk_dev_t dev, const void *pkt, size_t len);
    int (*recv)(a20_sdk_dev_t dev, void *buf, size_t maxlen);
    const uint8_t *(*mac)(a20_sdk_dev_t dev);
    void (*poll)(a20_sdk_dev_t dev);
    int (*ioctl)(a20_sdk_dev_t dev, unsigned long req, void *arg);
    int (*link_up)(a20_sdk_dev_t dev);
} a20_sdk_net_ops_v1_t;

typedef struct a20_sdk_block_ops_v1 {
    uint32_t struct_size;
    int (*read)(a20_sdk_dev_t dev, uint64_t lba, void *buf, size_t sectors);
    int (*write)(a20_sdk_dev_t dev, uint64_t lba, const void *buf, size_t sectors);
    int (*flush)(a20_sdk_dev_t dev);
    int (*ioctl)(a20_sdk_dev_t dev, unsigned long req, void *arg);
    uint64_t (*capacity)(a20_sdk_dev_t dev);
    uint32_t (*sector_size)(a20_sdk_dev_t dev);
} a20_sdk_block_ops_v1_t;

typedef struct a20_sdk_input_ops_v1 {
    uint32_t struct_size;
    int (*read)(a20_sdk_dev_t dev, void *buf, size_t count);
    int (*ioctl)(a20_sdk_dev_t dev, unsigned long req, void *arg);
    int (*poll)(a20_sdk_dev_t dev, short events);
} a20_sdk_input_ops_v1_t;

typedef struct a20_sdk_driver_v1 {
    uint32_t struct_size;
    uint32_t sdk_abi;     /* Must be A20_DRIVER_ABI_SDK_V1 */
    const char *name;
    uint32_t bus;         /* A20_SDK_BUS_* */
    uint32_t class_type;  /* A20_SDK_CLASS_* */
    const a20_sdk_match_v1_t *id_table;
    const char *const *firmware_ids; /* NULL-terminated array of ACPI/DT IDs */
    int (*match)(a20_sdk_dev_t dev);
    int (*probe)(a20_sdk_dev_t dev);
    int (*remove)(a20_sdk_dev_t dev);
    void (*quiesce)(a20_sdk_dev_t dev);
    const a20_sdk_char_ops_v1_t *char_ops;
    const a20_sdk_net_ops_v1_t *net_ops;
    uint32_t irq_optional;
    uint32_t reserved;
    const a20_sdk_block_ops_v1_t *block_ops;
    const a20_sdk_input_ops_v1_t *input_ops;
} a20_sdk_driver_v1_t;

/* ---- Versioned SDK v1 registration & device accessors ---- */

int drv_sdk_register_v1(const a20_sdk_driver_v1_t *spec);
int drv_sdk_unregister_v1(const a20_sdk_driver_v1_t *spec);
int drv_sdk_dev_get_resource(a20_sdk_dev_t dev, uint32_t type, int index,
                             a20_sdk_resource_t *out);
/* Probe context. Mapping lives through remove and is released by the core. */
int drv_sdk_dev_map_mmio(a20_sdk_dev_t dev, int index, void **out);
/* Probe context. Exclusive IRQ, drained before quiesce/remove. The handler
 * returns nonzero when serviced. Initialize context before requesting it. */
int drv_sdk_dev_request_irq(a20_sdk_dev_t dev, int index,
                            int (*handler)(void *), void *context);
int drv_sdk_dev_set_devfs_name(a20_sdk_dev_t dev, const char *name);
void *drv_sdk_dev_get_priv(a20_sdk_dev_t dev);
void drv_sdk_dev_set_priv(a20_sdk_dev_t dev, void *priv);
const char *drv_sdk_dev_name(a20_sdk_dev_t dev);

/* ---- Sanctioned framework primitives ---- */

void *drv_alloc(size_t size);
void  drv_free(void *ptr);
void  drv_log(const char *fmt, ...);

uintptr_t drv_map_mmio(void *dev, uintptr_t phys, size_t size);
void  drv_unmap_mmio(void *dev);
uint32_t drv_read32(void *dev, uintptr_t off);
void  drv_write32(void *dev, uintptr_t off, uint32_t val);

uint8_t drv_in8(uint16_t port);
void  drv_out8(uint16_t port, uint8_t value);

void *drv_dma_alloc_coherent(size_t size, uint64_t *dma_handle);
void  drv_dma_free_coherent(void *vaddr, size_t size, uint64_t dma_handle);

void  drv_udelay(unsigned usecs);
void  drv_mdelay(unsigned msecs);
uint64_t drv_clock_ticks(void);

int   drv_register_isr(uint32_t irq, void (*isr)(void *ctx), void *ctx);
void  drv_unregister_isr(uint32_t irq, void *ctx);

#endif /* _A20_DRV_SDK_H */
