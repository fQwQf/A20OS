/* Module metadata/entry only; implementation lives in drivers/security/tpm.c. */
#include "drvmod/drvmod.h"
#include "drivers/core/driver_register.h"
#include "core/klog.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
                      A20_DRIVER_TYPE_SECURITY, "tpm2-tis", A20_DRIVER_ABI,
                      A20_DRIVER_RES_MMIO | A20_DRIVER_RES_IRQ,
                      0, 1,
                      A20_DRIVER_MATCH(A20_DRIVER_BUS_FIXED,
                                       0x54504D00UL, 0));

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv) \
    uintptr_t DriverEntry(void) { \
        int r = drv_driver_register(&(drv)); \
        klog_event(KLOG_INFO, "TPM", "driver registered in core: %d\n", r); \
        return r == 0 ? 0 : 1; \
    }

#include "../../drivers/security/tpm.c"
