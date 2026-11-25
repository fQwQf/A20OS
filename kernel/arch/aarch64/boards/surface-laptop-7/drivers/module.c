/* Surface drivers bind the board-enumerated devices through the platform bus. */
#include "drvmod/drvmod.h"
#include "drivers/core/driver_register.h"
#include "surface_workers.h"

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv) \
    uintptr_t DriverEntry(void) { return (uintptr_t)drv_driver_register((void *)&(drv)); }

#define SURFACE_PACKAGE(type, name, resources) \
    A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE, type, name, \
                          A20_DRIVER_ABI, resources, 0, 1, \
                          A20_DRIVER_MATCH(A20_DRIVER_BUS_MMIO, 0, 0))

#if defined(SURFACE_PACKAGE_KEYBOARD)
SURFACE_PACKAGE(A20_DRIVER_TYPE_INPUT, "surface-keyboard", A20_DRIVER_RES_MMIO);
#include "surface_sam.c"
#elif defined(SURFACE_PACKAGE_LID)
SURFACE_PACKAGE(A20_DRIVER_TYPE_INPUT, "surface-lid", A20_DRIVER_RES_MMIO);
#include "surface_lid.c"
#elif defined(SURFACE_PACKAGE_USB)
SURFACE_PACKAGE(A20_DRIVER_TYPE_USB, "surface-usb",
                A20_DRIVER_RES_MMIO | A20_DRIVER_RES_DMA);
#include "surface_usb.c"
#elif defined(SURFACE_PACKAGE_TOUCHPAD)
SURFACE_PACKAGE(A20_DRIVER_TYPE_INPUT, "surface-touchpad",
                A20_DRIVER_RES_MMIO | A20_DRIVER_RES_DMA);
#include "surface_touchpad.c"
#elif defined(SURFACE_PACKAGE_GENI_I2C)
SURFACE_PACKAGE(A20_DRIVER_TYPE_INPUT, "surface-geni-i2c", A20_DRIVER_RES_MMIO);
#include "surface_geni_i2c.c"
#elif defined(SURFACE_PACKAGE_I2C_HID)
SURFACE_PACKAGE(A20_DRIVER_TYPE_INPUT, "surface-i2c-hid", A20_DRIVER_RES_MMIO);
#define I2C_HID_WORKERS_READY() surface_workers_ready()
#include "../../../../../drivers/hid/i2c-hid.c"
#elif defined(SURFACE_PACKAGE_WCN7850)
SURFACE_PACKAGE(A20_DRIVER_TYPE_NET, "surface-wcn7850",
                A20_DRIVER_RES_MMIO | A20_DRIVER_RES_IRQ | A20_DRIVER_RES_DMA);
#include "surface_wcn.c"
#endif
