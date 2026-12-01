#include "drvmod/drvmod.h"
#include "drivers/core/driver_register.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
    A20_DRIVER_TYPE_INPUT, "i2c-designware", A20_DRIVER_ABI,
    A20_DRIVER_RES_MMIO, 0, 1,
    A20_DRIVER_MATCH(A20_DRIVER_BUS_MMIO, 0, 0));

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv) \
    uintptr_t DriverEntry(void) { return (uintptr_t)drv_driver_register(&(drv)); }
#include "../../drivers/i2c/i2c-designware.c"
