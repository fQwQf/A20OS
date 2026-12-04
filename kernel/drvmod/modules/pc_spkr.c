/* Module metadata/entry only; implementation lives in drivers/audio/pc_speaker.c. */
#include "drvmod/drvmod.h"
#include "core/klog.h"
#include "drivers/core/driver_register.h"
#include "drivers/audio/pc_speaker.h"

A20_DRIVER_DESCRIPTOR(A20_DRIVER_PLACEMENT_KERNEL_MODULE,
                      A20_DRIVER_TYPE_AUDIO, "pc-speaker", A20_DRIVER_ABI,
                      A20_DRIVER_RES_IOPORT,
                      0, 1,
                      A20_DRIVER_MATCH(A20_DRIVER_BUS_FIXED,
                                       A20_PLATFORM_VENDOR,
                                       A20_DEVICE_PC_SPEAKER));

#undef DRIVER_REGISTER
#define DRIVER_REGISTER(drv) \
    uintptr_t DriverEntry(void) { \
        int r = drv_driver_register(&(drv)); \
        klog_event(KLOG_INFO, "PC-SPKR", "driver registered in core: %d\n", r); \
        return r == 0 ? 0 : 1; \
    }

#include "../../drivers/audio/pc_speaker.c"
