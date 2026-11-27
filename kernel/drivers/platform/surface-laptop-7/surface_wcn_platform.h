#ifndef A20_SURFACE_WCN_PLATFORM_H
#define A20_SURFACE_WCN_PLATFORM_H
#include "core/types.h"
#include "surface_wcn_power.h"
#include "surface_clocks.h"
enum surface_wcn_platform_region {
    WCN_PLAT_GCC, WCN_PLAT_PHY_GCC, WCN_PLAT_VOTES, WCN_PLAT_RESETS,
    WCN_PLAT_NOC, WCN_PLAT_PLL, WCN_PLAT_PHY, WCN_PLAT_REF, WCN_PLAT_PARF,
    WCN_PLAT_COUNT,
};
struct surface_wcn_platform {
    volatile uint8_t *base[WCN_PLAT_COUNT];
    struct surface_wcn_power power;
    struct surface_clock_client clocks;
    const void *phy_data;
    size_t phy_bytes;
    struct {volatile uint8_t *reg; uint32_t saved, mask;} changes[64];
    unsigned changed;
    bool ready, cold_phy;
};
bool surface_wcn_platform_address(uintptr_t physical, bool write);
int surface_wcn_platform_start(struct surface_wcn_platform *platform);
int surface_wcn_platform_stop(struct surface_wcn_platform *platform);
#endif
