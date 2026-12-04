/* Attach the DWC3 hosts whose clocks, role and PHYs were initialized by UEFI. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/iommu.h"
#include "mm/slab.h"
#include "surface_clocks.h"
#include "surface_usb.h"
#include "drivers/usb/xhci_platform.h"
#include "surface_smmu.h"

static int usb_mmio_read32(const volatile void *reg, uint32_t *value)
{
    uint32_t v = readl(reg);
    if (v == 0xffffffffU)
        return -EIO;
    *value = v;
    return 0;
}

static int usb_mmio_write32(volatile void *reg, uint32_t value)
{
    writel(value, reg);
    return 0;
}

#define GDSC_UP (1U << 16)
#define GCC_CLK_OFF (1U << 31)
#define GCC_NOC_FSM_MASK (7U << 28)
#define GCC_NOC_FSM_ON (2U << 28)
#define GCC_CLK_HWCG (1U << 1)
#define GCC_CLK_ENABLE (1U << 0)
struct surface_dwc3 {
    struct dwc3_retained core;
    bool child_registered;
    struct iommu_stream_domain *iommu;
    struct xhci_platform_dma *dma;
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
    int rc = host->iommu ? iommu_stream_detach(host->iommu) : 0;
    if (rc)
        return rc;
    host->iommu = NULL;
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
    struct surface_clock_client clocks;
    rc = surface_clock_get(dev, &clocks);
    if (rc)
        return rc;
    uint32_t reset = 0, power = 0, core_clk = 0, cfg_clk = 0, axi_clk = 0;
    rc = surface_clock_read_line(&clocks,
            SURFACE_CLK_LINE(port->clock_window, SURFACE_USB_GCC_RESET, 0),
            &reset);
    if (!rc)
        rc = surface_clock_read_line(&clocks,
            SURFACE_CLK_LINE(port->clock_window, SURFACE_USB_GCC_POWER, 0),
            &power);
    if (!rc)
        rc = surface_clock_read_line(&clocks,
            SURFACE_CLK_LINE(port->clock_window, SURFACE_USB_GCC_MASTER_CLK, 0),
            &core_clk);
    if (!rc)
        rc = surface_clock_read_line(&clocks,
            SURFACE_CLK_LINE(port->clock_window, port->cfg_clk_offset, 0),
            &cfg_clk);
    if (!rc)
        rc = surface_clock_read_line(&clocks,
            SURFACE_CLK_LINE(port->clock_window, port->cfg_clk_offset + 4, 0),
            &axi_clk);
    int clock_put = surface_clock_put(&clocks);
    if (!rc)
        rc = clock_put;
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-USB", "%s firmware clock registers rejected (%d)\n", dev->name, rc);
        return rc;
    }
    if (reset & 1U || power == 0xffffffffU || !(power & GDSC_UP) ||
        !retained_clock(core_clk, false) || !retained_clock(cfg_clk, true) ||
        !retained_clock(axi_clk, true)) {
        klog_event(KLOG_INFO, "SURFACE-USB",
                   "%s firmware clocks unavailable: reset=0x%x power=0x%x core=0x%x cfg=0x%x axi=0x%x\n",
                   dev->name, reset, power, core_clk, cfg_clk, axi_clk);
        return -EOPNOTSUPP;
    }
    volatile uint8_t *globals = device_map_mmio(dev, 1);
    if (!globals) {
        klog_event(KLOG_WARN, "SURFACE-USB", "%s DWC3 registers unavailable\n", dev->name);
        return -ENXIO;
    }
    struct surface_dwc3 *host = kcalloc(1, sizeof(*host) + port->usb2_phys * sizeof(*host->phys));
    if (!host)
        return -ENOMEM;
    dev->drv_priv = host;
    host->core = (struct dwc3_retained){
        .globals = globals, .read32 = usb_mmio_read32, .write32 = usb_mmio_write32,
        .count = port->usb2_phys, .phys = host->phys,
    };
    uint32_t id;
    rc = dwc3_retained_inspect(&host->core, &id);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-USB", "%s DWC3 host handoff unavailable (%d)\n", dev->name, rc);
        return rc;
    }
    rc = iommu_stream_attach(dev, SURFACE_SMMU_PROVIDER, port->stream_id, 0,
                             &host->iommu);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-USB", "SMMU attachment failed for stream 0x%x (%d)\n",
                   port->stream_id, rc);
        return rc;
    }
    void *dma_base = NULL;
    void *dma_handle = NULL;
    uint64_t dma_pa = 0;
    size_t dma_size = 0;
    rc = iommu_stream_dma_info(host->iommu, &dma_base, &dma_handle, &dma_pa,
                               &dma_size);
    (void)dma_base;
    (void)dma_pa;
    (void)dma_size;
    if (rc && rc != -ENODEV) {
        klog_event(KLOG_WARN, "SURFACE-USB", "SMMU DMA route unavailable (%d)\n", rc);
        return rc;
    }
    if (dma_handle) {
        host->dma = dma_handle;
        host->xhci_data.dma = host->dma;
    }
    port->xhci.dev.plat_data = &host->xhci_data;
    rc = dwc3_retained_resume(&host->core);
    if (rc)
        return rc;
    port->xhci.dev.parent = dev;
    rc = platform_device_register(&port->xhci);
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-USB", "%s xHCI device registration failed (%d)\n", dev->name, rc);
        return rc;
    }
    host->child_registered = true;
    if (port->xhci.dev.drv)
        klog_event(KLOG_INFO, "SURFACE-USB", "%s DWC3 0x%x host handoff, stream 0x%x\n",
                   dev->name, id, port->stream_id);
    else {
        klog_event(KLOG_WARN, "SURFACE-USB", "%s xHCI child unbound (probe=%d)\n",
                   dev->name, port->xhci.dev.probe_error);
        struct iommu_fault fault;
        (void)iommu_stream_fault_poll(host->iommu, &fault);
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
