#ifndef A20_SURFACE_WCN_POWER_H
#define A20_SURFACE_WCN_POWER_H
#include "core/types.h"
/* Boot-scope active votes: shared supplies and buses remain voted until reset.
 * This controller is currently the sole A20 owner of APPS RSC DRV2. */
struct surface_wcn_power {
    volatile uint8_t *rsc, *db;
    unsigned layout;
    bool ready, poisoned;
};
bool surface_wcn_power_address(uintptr_t physical, bool write);
int surface_wcn_power_start(struct surface_wcn_power *power);
int surface_wcn_power_vote_link(struct surface_wcn_power *power,
                                unsigned speed, unsigned lanes);
#endif
