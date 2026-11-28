/* Firmware-initialized Synopsys DWC3 host, globals relative to GSBUSCFG0. */
#pragma once
#include "core/types.h"

#define DWC3_GCTL           0x010U
#define DWC3_GSNPSID        0x020U
#define DWC3_PHYCFG(port)   (0x100U + (port) * 4U)

struct dwc3_usb2_phy {
    uint32_t saved;
    bool adjusted;
};

struct dwc3_retained {
    volatile uint8_t *globals;
    int (*read32)(const volatile void *, uint32_t *);
    int (*write32)(volatile void *, uint32_t);
    unsigned count;
    struct dwc3_usb2_phy *phys;
};
int dwc3_retained_inspect(struct dwc3_retained *core, uint32_t *id);
int dwc3_retained_resume(struct dwc3_retained *core);
int dwc3_retained_restore(struct dwc3_retained *core);
