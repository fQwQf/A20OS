/* Drivers loaded on this board use its resident clock and DMA services. */
#include "drvmod/export.h"
#include "surface_clocks.h"
#include "surface_smmu.h"
#include "surface_usb.h"
#include "surface_wcn_resources.h"
#include "surface_workers.h"

#define EXPORT_SURFACE(symbol) {#symbol, (void *)symbol}
const struct drv_export arch_drv_export_table[] = {
    EXPORT_SURFACE(surface_workers_ready),
    EXPORT_SURFACE(surface_clock_get),
    EXPORT_SURFACE(surface_clock_put),
    EXPORT_SURFACE(surface_clock_read),
    EXPORT_SURFACE(surface_clock_vote),
#ifdef CONFIG_SURFACE_DRIVERS
    EXPORT_SURFACE(surface_clock_clear),
    EXPORT_SURFACE(surface_smmu_activate),
    EXPORT_SURFACE(surface_smmu_get),
    EXPORT_SURFACE(surface_smmu_prepare),
    EXPORT_SURFACE(surface_smmu_release),
    EXPORT_SURFACE(surface_smmu_report_fault),
    EXPORT_SURFACE(surface_usb_try_read32),
    EXPORT_SURFACE(surface_usb_try_write32),
    EXPORT_SURFACE(surface_wcn_try_read32),
    EXPORT_SURFACE(surface_wcn_try_read64),
    EXPORT_SURFACE(surface_wcn_try_write32),
    EXPORT_SURFACE(surface_wcn_try_write64),
    EXPORT_SURFACE(wcn_registers),
    EXPORT_SURFACE(wcn_resources),
#endif
};
const unsigned arch_drv_export_count = ARRAY_SIZE(arch_drv_export_table);
