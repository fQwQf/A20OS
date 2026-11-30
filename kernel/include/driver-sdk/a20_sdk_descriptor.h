#ifndef _A20_SDK_DESCRIPTOR_H
#define _A20_SDK_DESCRIPTOR_H

#include "a20_sdk_types.h"

/*
 * A20OS Stable Driver SDK descriptor.
 *
 * Binary layout is identical to kernel/include/drivers/driver_descriptor.h
 * (`a20_driver_descriptor_t`, 112 bytes).  Modules built against the
 * standalone SDK use `A20_DRIVER_ABI_SDK_V1` so they do not depend on
 * internal kernel struct layouts.
 */

#ifndef _DRIVERS_DRIVER_DESCRIPTOR_H

#define A20_DRIVER_DESCRIPTOR_MAGIC   0x41323044U /* "A20D" */
#define A20_DRIVER_DESCRIPTOR_VERSION 2U
#define A20_DRIVER_ABI_SDK_V1         0x00010001U
#define A20_DRIVER_ABI_SDK_V2         0x00020001U

enum a20_sdk_driver_placement {
    A20_DRIVER_PLACEMENT_KERNEL_MODULE = 1,
    A20_DRIVER_PLACEMENT_USER_SERVICE  = 2,
};

enum a20_sdk_driver_type {
    A20_DRIVER_TYPE_RTC      = 1,
    A20_DRIVER_TYPE_BLOCK    = 2,
    A20_DRIVER_TYPE_INPUT    = 3,
    A20_DRIVER_TYPE_AUDIO    = 4,
    A20_DRIVER_TYPE_SECURITY = 5,
    A20_DRIVER_TYPE_NET      = 6,
    A20_DRIVER_TYPE_DISPLAY  = 7,
    A20_DRIVER_TYPE_USB      = 8,
    A20_DRIVER_TYPE_CHAR     = 9,
};

enum a20_sdk_driver_bus {
    A20_DRIVER_BUS_FIXED = 0,
    A20_DRIVER_BUS_PCI   = 1,
    A20_DRIVER_BUS_USB   = 2,
    A20_DRIVER_BUS_MMIO  = 3,
};

#define A20_DRIVER_RES_MMIO   0x1U
#define A20_DRIVER_RES_IRQ    0x2U
#define A20_DRIVER_RES_IOPORT 0x4U
#define A20_DRIVER_RES_DMA    0x8U

#define A20_DRIVER_FLAG_SUPERVISED 0x1U
#define A20_DRIVER_FLAG_UNLOADABLE 0x2U
#define A20_DRIVER_MAX_MATCH       4

typedef struct a20_sdk_driver_match_desc {
    uint32_t bus;
    uint32_t vendor;
    uint32_t device;
} a20_sdk_driver_match_desc_t;

typedef struct a20_sdk_driver_descriptor {
    uint32_t magic;
    uint32_t version;
    uint32_t placement;
    uint32_t type;
    char     name[32];
    uint32_t abi;
    uint32_t resource_mask;
    uint32_t flags;
    a20_sdk_driver_match_desc_t match[A20_DRIVER_MAX_MATCH];
    uint32_t match_count;
} a20_sdk_driver_descriptor_t;

A20_SDK_STATIC_ASSERT(sizeof(a20_sdk_driver_descriptor_t) == 112, sdk_desc_size);

#define A20_DRIVER_MATCH(bus_, vendor_, device_) \
    { (bus_), (vendor_), (device_) }

#define A20_SDK_DRIVER_DESCRIPTOR_ABI(driver_abi, driver_type, driver_name,   \
                                      driver_resmask, driver_flags,           \
                                      driver_nmatch, ...)                     \
    static const a20_sdk_driver_descriptor_t __a20_driver_descriptor          \
    __attribute__((used, section(".a20drv"))) = {                             \
        .magic         = A20_DRIVER_DESCRIPTOR_MAGIC,                         \
        .version       = A20_DRIVER_DESCRIPTOR_VERSION,                       \
        .placement     = A20_DRIVER_PLACEMENT_KERNEL_MODULE,                  \
        .type          = (driver_type),                                       \
        .name          = (driver_name),                                       \
        .abi           = (driver_abi),                                        \
        .resource_mask = (driver_resmask),                                    \
        .flags         = (driver_flags),                                      \
        .match_count   = (driver_nmatch),                                     \
        .match         = { __VA_ARGS__ },                                     \
    }

#define A20_SDK_DRIVER_DESCRIPTOR(driver_type, driver_name, driver_resmask,   \
                                  driver_flags, driver_nmatch, ...)           \
    A20_SDK_DRIVER_DESCRIPTOR_ABI(A20_DRIVER_ABI_SDK_V1, driver_type,         \
                                  driver_name, driver_resmask, driver_flags,  \
                                  driver_nmatch, __VA_ARGS__)

/* SDK v2 modules use the same descriptor layout and class registration
 * record; only the ABI word differs.  The v2 primitives are separate
 * exported functions, so an otherwise-v1 driver can opt into them without
 * moving any vtable. */
#define A20_SDK_DRIVER_DESCRIPTOR_V2(driver_type, driver_name, driver_resmask, \
                                     driver_flags, driver_nmatch, ...)         \
    A20_SDK_DRIVER_DESCRIPTOR_ABI(A20_DRIVER_ABI_SDK_V2, driver_type,          \
                                  driver_name, driver_resmask, driver_flags,   \
                                  driver_nmatch, __VA_ARGS__)

#endif /* !_DRIVERS_DRIVER_DESCRIPTOR_H */

#endif /* _A20_SDK_DESCRIPTOR_H */
