#include "drvmod/drvmod.h"
#include "drivers/core/driver_register.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
    A20_DRIVER_TYPE_NET, "rtw89-pci", A20_DRIVER_ABI,
    A20_DRIVER_RES_MMIO | A20_DRIVER_RES_DMA, 0, 2,
    A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x10ec, 0xb852),
    A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x10ec, 0xb85b));

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv) \
    uintptr_t DriverEntry(void) { return (uintptr_t)drv_driver_register(&(drv)); }
#include "../../drivers/net/rtw89_broker.c"
