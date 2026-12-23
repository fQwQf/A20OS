/* SPDX-License-Identifier: Apache-2.0 */
#include "drvmod/drvmod.h"
#include "drivers/core/driver_register.h"
#include "uapi/a20/para_pocket.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
                      A20_DRIVER_TYPE_BLOCK, "ufshcd", A20_DRIVER_ABI,
                      A20_DRIVER_RES_MMIO | A20_DRIVER_RES_IRQ | A20_DRIVER_RES_DMA,
                      0, 1,
                      A20_DRIVER_MATCH(A20_DRIVER_BUS_MMIO,
                                       PARA_UFSHCD_PLATFORM_VENDOR,
                                       PARA_UFSHCD_PLATFORM_DEVICE));

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv) uintptr_t DriverEntry(void) { return (uintptr_t)drv_driver_register(&(drv)); }

#include "../../drivers/block/ufshcd_rk.c"
