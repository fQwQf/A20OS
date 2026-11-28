#include "dwc3-retained.h"
#include "core/errno.h"

#define DWC3_HOST_ROLE (1U << 12)
#define DWC3_ROLE_MASK (3U << 12)
#define DWC3_SOFT_RESET (1U << 11)
#define DWC3_USB2_SUSPHY (1U << 6)
#define DWC3_USB2_ENBLSLPM (1U << 8)
#define DWC3_USB2_RESET (1U << 31)

int dwc3_retained_inspect(struct dwc3_retained *core, uint32_t *id)
{
    uint32_t ctl;
    int rc = core->read32(core->globals + DWC3_GSNPSID, id);
    if (!rc)
        rc = core->read32(core->globals + DWC3_GCTL, &ctl);
    if (rc)
        return rc;
    uint32_t family = *id >> 16;
    if ((family != 0x5533 && family != 0x3331 && family != 0x3332) ||
        (ctl & (DWC3_ROLE_MASK | DWC3_SOFT_RESET)) != DWC3_HOST_ROLE)
        return -EOPNOTSUPP;
    for (unsigned i = 0; i < core->count; i++) {
        rc = core->read32(core->globals + DWC3_PHYCFG(i), &core->phys[i].saved);
        if (rc || (core->phys[i].saved & DWC3_USB2_RESET))
            return rc ? rc : -EOPNOTSUPP;
    }
    return 0;
}

int dwc3_retained_resume(struct dwc3_retained *core)
{
    for (unsigned i = 0; i < core->count; i++) {
        struct dwc3_usb2_phy *phy = &core->phys[i];
        uint32_t cfg = phy->saved & ~(DWC3_USB2_SUSPHY | DWC3_USB2_ENBLSLPM);
        if (cfg != phy->saved) {
            phy->adjusted = true; /* A failed write can still have reached the PHY. */
            int rc = core->write32(core->globals + DWC3_PHYCFG(i), cfg);
            if (rc)
                return rc;
        }
    }
    return 0;
}

int dwc3_retained_restore(struct dwc3_retained *core)
{
    for (unsigned i = 0; i < core->count; i++) {
        if (core->phys[i].adjusted) {
            int rc = core->write32(core->globals + DWC3_PHYCFG(i), core->phys[i].saved);
            if (rc)
                return rc;
            core->phys[i].adjusted = false;
        }
    }
    return 0;
}
