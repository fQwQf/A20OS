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
struct surface_dwc3 {
    struct dwc3_retained core;
    bool child_registered;
    struct surface_smmu_route route;
    struct xhci_dwc3_platform_data xhci_data;
    struct dwc3_usb2_phy phys[];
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
    rc = dwc3_retained_restore(&host->core);
    if (rc)
        return rc;
    dev->drv_priv = NULL;
    kfree(host);
    return 0;
}

static int surface_usb_probe(device_t *dev)
{
    struct surface_usb_port *port = dev->plat_data;
    if (!port || !port->usb2_phys)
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
    struct surface_dwc3 *host = kcalloc(1, sizeof(*host) + port->usb2_phys * sizeof(*host->phys));
    if (!host)
        return -ENOMEM;
    dev->drv_priv = host;
    host->core = (struct dwc3_retained){
        .globals = globals, .read32 = surface_usb_try_read32, .write32 = surface_usb_try_write32,
        .count = port->usb2_phys, .phys = host->phys,
    };
    uint32_t id;
    rc = dwc3_retained_inspect(&host->core, &id);
    if (rc) {
        kwarn("[SURFACE-USB] %s DWC3 host handoff unavailable (%d)\n", dev->name, rc);
        return rc;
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
    rc = dwc3_retained_resume(&host->core);
    if (rc)
        return rc;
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
