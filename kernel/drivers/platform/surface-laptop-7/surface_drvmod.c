/* WCN7850 modules use the board's firmware-mediated MMIO allowlist and the
 * shared radio resource table.  Clock/reset/pinctrl/IOMMU services are
 * provided by the generic frameworks instead. */
#include "drvmod/export.h"
#include "surface_wcn_resources.h"
#include "surface_workers.h"

#define EXPORT_SURFACE(symbol) {#symbol, (void *)symbol}
static const struct drv_export surface_drv_exports[] = {
    EXPORT_SURFACE(surface_workers_ready),
#ifdef CONFIG_SURFACE_DRIVERS
    EXPORT_SURFACE(surface_wcn_try_read32),
    EXPORT_SURFACE(surface_wcn_try_read64),
    EXPORT_SURFACE(surface_wcn_try_write32),
    EXPORT_SURFACE(surface_wcn_try_write64),
    EXPORT_SURFACE(wcn_registers),
    EXPORT_SURFACE(wcn_resources),
#endif
};

int surface_drvmod_register(void)
{
    return drv_export_register(surface_drv_exports,
                               ARRAY_SIZE(surface_drv_exports));
}
