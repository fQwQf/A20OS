/* SPDX-License-Identifier: Apache-2.0 */
#include "drvmod/drvmod.h"
#include "drivers/core/driver_register.h"
#include "uapi/a20/aic8800.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
                      A20_DRIVER_TYPE_NET, "aic8800-sdio", A20_DRIVER_ABI,
                      A20_DRIVER_RES_MMIO | A20_DRIVER_RES_IRQ,
                      0, 1,
                      A20_DRIVER_MATCH(A20_DRIVER_BUS_MMIO,
                                       A20_AIC8800_VENDOR_ID,
                                       A20_AIC8800_PRODUCT_D80));

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv)     uintptr_t DriverEntry(void) { return (uintptr_t)drv_driver_register(&(drv)); }

#include "../../drivers/net/aic8800_broker.c"
