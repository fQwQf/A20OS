/* Attach the DWC3 hosts whose clocks, role and PHYs were initialized by UEFI. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "mm/slab.h"
#include "surface_usb.h"
#include "surface_smmu.h"

#define GDSC_UP (1U << 16)
#define GCC_CLK_OFF (1U << 31)
#define GCC_NOC_FSM_MASK (7U << 28)
#define GCC_NOC_FSM_ON (2U << 28)
#define GCC_CLK_HWCG (1U << 1)
#define GCC_CLK_ENABLE (1U << 0)
#define DWC3_HOST_ROLE (1U << 12)
#define DWC3_ROLE_MASK (3U << 12)
#define DWC3_SOFT_RESET (1U << 11)
#define DWC3_USB2_SUSPHY (1U << 6)
#define DWC3_USB2_ENBLSLPM (1U << 8)
#define DWC3_USB2_RESET (1U << 31)

struct surface_dwc3 {
    volatile uint8_t *globals;
    bool child_registered;
    unsigned phys_adjusted;
    uint32_t usb2_cfg[2];
    struct surface_smmu_route route;
    struct xhci_dwc3_platform_data xhci_data;
};

static bool retained_clock(uint32_t status, bool can_gate)
{
    if (status == 0xffffffffU)
        return false;
    if (!(status & GCC_CLK_OFF) || (status & GCC_NOC_FSM_MASK) == GCC_NOC_FSM_ON)
        return true;
    /* These two voted AXI branches can be idle even with their vote active. */
    return can_gate && (status & (GCC_CLK_HWCG | GCC_CLK_ENABLE)) ==
                       (GCC_CLK_HWCG | GCC_CLK_ENABLE);
}

static int surface_usb_remove(device_t *dev)
{
    struct surface_dwc3 *host = dev->drv_priv;
    struct surface_usb_port *port = dev->plat_data;
    if (!host)
        return 0;
    if (host->child_registered) {
        int rc = platform_device_unregister(&port->xhci);
        if (rc)
            return rc;
        host->child_registered = false;
    }
    int rc = surface_smmu_release(&host->route);
    if (rc)
        return rc;
    port->xhci.dev.plat_data = NULL;
    for (unsigned i = 0; i < port->usb2_phys; i++) {
        if (!(host->phys_adjusted & (1U << i)))
            continue;
        rc = surface_usb_try_write32(host->globals + SURFACE_USB_PHYCFG(i), host->usb2_cfg[i]);
        if (rc)
            return rc;
        host->phys_adjusted &= ~(1U << i);
    }
    dev->drv_priv = NULL;
    kfree(host);
    return 0;
}

static int surface_usb_probe(device_t *dev)
{
    struct surface_usb_port *port = dev->plat_data;
    if (!port || !port->usb2_phys || port->usb2_phys > 2)
        return -EINVAL;
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    volatile uint8_t *gcc = device_map_mmio(dev, 0);
    if (!gcc) {
        kwarn("[SURFACE-USB] %s GCC registers unavailable\n", dev->name);
        return -ENXIO;
    }
    uint32_t reset, power, core_clk, cfg_clk, axi_clk;
    rc = surface_usb_try_read32(gcc + SURFACE_USB_GCC_RESET, &reset);
    if (!rc)
        rc = surface_usb_try_read32(gcc + SURFACE_USB_GCC_POWER, &power);
    if (!rc)
        rc = surface_usb_try_read32(gcc + SURFACE_USB_GCC_MASTER_CLK, &core_clk);
    if (!rc)
        rc = surface_usb_try_read32(gcc + port->cfg_clk_offset, &cfg_clk);
    if (!rc)
        rc = surface_usb_try_read32(gcc + port->cfg_clk_offset + 4, &axi_clk);
    if (rc) {
        kwarn("[SURFACE-USB] %s firmware clock registers rejected (%d)\n", dev->name, rc);
        return rc;
    }
    if (reset & 1U || power == 0xffffffffU || !(power & GDSC_UP) ||
        !retained_clock(core_clk, false) || !retained_clock(cfg_clk, true) ||
        !retained_clock(axi_clk, true)) {
        kinfo("[SURFACE-USB] %s firmware clocks unavailable: reset=0x%x power=0x%x core=0x%x cfg=0x%x axi=0x%x\n",
              dev->name, reset, power, core_clk, cfg_clk, axi_clk);
        return -EOPNOTSUPP;
    }
    volatile uint8_t *globals = device_map_mmio(dev, 1);
    if (!globals) {
        kwarn("[SURFACE-USB] %s DWC3 registers unavailable\n", dev->name);
        return -ENXIO;
    }
    struct surface_smmu_controller *smmu;
    rc = surface_smmu_get(dev, port->smmu, &smmu);
    if (rc)
        return rc;
    uint32_t id, ctl;
    rc = surface_usb_try_read32(globals + SURFACE_USB_GSNPSID, &id);
    if (!rc)
        rc = surface_usb_try_read32(globals + SURFACE_USB_GCTL, &ctl);
    if (rc) {
        kwarn("[SURFACE-USB] %s DWC3 registers rejected (%d)\n", dev->name, rc);
        return rc;
    }
    if (((id >> 16) != 0x5533U && (id >> 16) != 0x3331U && (id >> 16) != 0x3332U) ||
        (ctl & (DWC3_ROLE_MASK | DWC3_SOFT_RESET)) != DWC3_HOST_ROLE) {
        kinfo("[SURFACE-USB] %s firmware did not leave DWC3 in host mode: id=0x%x gctl=0x%x\n",
              dev->name, id, ctl);
        return -EOPNOTSUPP;
    }
    struct surface_dwc3 *host = kcalloc(1, sizeof(*host));
    if (!host)
        return -ENOMEM;
    dev->drv_priv = host;
    host->globals = globals;
    for (unsigned i = 0; i < port->usb2_phys; i++) {
        rc = surface_usb_try_read32(globals + SURFACE_USB_PHYCFG(i), &host->usb2_cfg[i]);
        if (rc)
            return rc;
        if (host->usb2_cfg[i] & DWC3_USB2_RESET) {
            kwarn("[SURFACE-USB] %s USB2 PHY %u held in reset (CFG=0x%x)\n",
                  dev->name, i, host->usb2_cfg[i]);
            return -EOPNOTSUPP;
        }
    }
    rc = surface_smmu_prepare(&host->route, dev, smmu, port->stream_id);
    if (rc) {
        kwarn("[SURFACE-USB] SMMU attachment failed for stream 0x%x (%d)\n",
              port->stream_id, rc);
        return rc;
    }
    if (host->route.dma.base)
        host->xhci_data.dma = &host->route.dma;
    port->xhci.dev.plat_data = &host->xhci_data;
    for (unsigned i = 0; i < port->usb2_phys; i++) {
        uint32_t cfg = host->usb2_cfg[i] & ~(DWC3_USB2_SUSPHY | DWC3_USB2_ENBLSLPM);
        if (cfg == host->usb2_cfg[i])
            continue;
        rc = surface_usb_try_write32(globals + SURFACE_USB_PHYCFG(i), cfg);
        if (rc) {
            kwarn("[SURFACE-USB] %s USB2 PHY %u configuration rejected (%d)\n",
                  dev->name, i, rc);
            return rc;
        }
        host->phys_adjusted |= 1U << i;
    }
    port->xhci.dev.parent = dev;
    rc = platform_device_register(&port->xhci);
    if (rc) {
        kwarn("[SURFACE-USB] %s xHCI device registration failed (%d)\n", dev->name, rc);
        return rc;
    }
    host->child_registered = true;
    if (port->xhci.dev.drv)
        kinfo("[SURFACE-USB] %s DWC3 0x%x host handoff, stream 0x%x\n",
              dev->name, id, port->stream_id);
    else {
        kwarn("[SURFACE-USB] %s xHCI child unbound (probe=%d)\n",
              dev->name, port->xhci.dev.probe_error);
        surface_smmu_report_fault(&host->route);
    }
    return 0;
}

static const firmware_device_id_t surface_usb_ids[] = {
    {.id = "a20,romulus13-dwc3-retained"}, {0},
};

static driver_t surface_usb_driver = {
    .name = "surface-usb",
    .bus = &platform_bus,
    .firmware_ids = surface_usb_ids,
    .probe = surface_usb_probe,
    .remove = surface_usb_remove,
};
DRIVER_REGISTER(surface_usb_driver);
