/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef A20_WCN7850_REGULATORY_H
#define A20_WCN7850_REGULATORY_H
#include "wcn7850_protocol.h"

enum wcn_6ghz_ap_type {
    WCN_6GHZ_INDOOR_AP,
    WCN_6GHZ_STANDARD_POWER_AP,
    WCN_6GHZ_VERY_LOW_POWER_AP,
    WCN_6GHZ_AP_TYPES,
};

struct wcn_regulatory_rule {
    uint16_t start, end, bandwidth, flags;
    uint8_t power, antenna;
    int8_t psd_power;
    bool psd;
};

struct wcn_6ghz_client_rules {
    unsigned count, maximum_bandwidth;
    struct wcn_regulatory_rule rule[5];
};

struct wcn_regulatory {
    char country[2];
    unsigned phy, phys, count;
    struct wcn_regulatory_rule rule[20];
    unsigned fcc_count;
    struct { uint16_t frequency; uint8_t power; } fcc[WCN_MAX_CHANNELS];
    struct wcn_6ghz_client_rules client_6ghz[WCN_6GHZ_AP_TYPES];
};
int wcn_regulatory_parse(struct wcn_regulatory *, const void *, size_t);
bool wcn_regulatory_equal(const struct wcn_regulatory *, const struct wcn_regulatory *);
/* Return the permitted 20 MHz channels in this PHY's firmware domain.
 * Disabled/unsupported channels are omitted, passive/DFS flags retained. */
int wcn_regulatory_channels(const struct wcn_regulatory *, struct wcn_channel *, size_t);
int wcn_regulatory_channels_6ghz(const struct wcn_regulatory *, enum wcn_6ghz_ap_type,
                                 unsigned minimum, unsigned maximum, struct wcn_channel *, size_t);
#endif
