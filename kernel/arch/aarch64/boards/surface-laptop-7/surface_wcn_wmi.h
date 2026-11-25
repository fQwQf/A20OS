/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_WMI_H
#define A20_SURFACE_WCN_WMI_H
#include "core/types.h"
#define SURFACE_WCN_WMI_MODES 8U
#define SURFACE_WCN_WMI_PHYS 16U
#define SURFACE_WCN_WMI_REGS 4U
#define SURFACE_WCN_WMI_SERVICE_EXT2 220U
#define SURFACE_WCN_WMI_SERVICE_PEER_META 365U
#define SURFACE_WCN_WMI_MODE_DBS 1U

struct surface_wcn_htc;
struct surface_wcn_wmi_phy {
    uint32_t mode, pdev, phy, bands;
    uint32_t tx[2], rx[2], ht[2], vht[2], mcs[2], maximum_bw[2];
    uint32_t he_phy[2][3];
    uint32_t low[2], high[2];
};
struct surface_wcn_wmi_reg {
    uint32_t phy, domain, domain_ext, flags[2], wireless_modes;
    uint32_t low[2], high[2];
};
struct surface_wcn_wmi {
    struct surface_wcn_htc *htc;
    uint64_t sent_at, echo_started;
    unsigned echo_stage, echo_replies;
    bool echo_posted, echo_done;
    uint32_t services[16], abi[6];
    uint32_t build, build_ext, rf_chains, phy_capability, ht, vht, vht_mcs;
    uint32_t memory_requests, maximum_scan_channels, maximum_macs;
    uint32_t regdb_version, target_cap_flags, peer_metadata;
    uint32_t default_mode, maximum_msdu;
    unsigned mode_count, phy_count, reg_count;
    struct {uint32_t id, phy_map, configuration;} mode[SURFACE_WCN_WMI_MODES];
    struct surface_wcn_wmi_phy phy[SURFACE_WCN_WMI_PHYS];
    struct surface_wcn_wmi_reg reg[SURFACE_WCN_WMI_REGS];
    uint8_t mac[6];
    bool services_available, base_ready, extended_ready, extended2_ready;
    /* Set only by the real DP resource setup, never from a firmware event. */
    bool data_path_prepared, init_sent, ready, timer_armed, mode_sent;
};

bool surface_wcn_wmi_has_service(const struct surface_wcn_wmi *wmi, unsigned service);
bool surface_wcn_wmi_capabilities_ready(const struct surface_wcn_wmi *wmi);
int surface_wcn_wmi_receive(struct surface_wcn_wmi *wmi, const void *packet, size_t bytes);
bool surface_wcn_wmi_checkpoint(struct surface_wcn_wmi *, unsigned stage, uint64_t now_ms);
int surface_wcn_wmi_step(struct surface_wcn_wmi *wmi, uint64_t now_ms);
/* Full WMI command, including its 32-bit command ID. Pure encoder. */
int surface_wcn_wmi_encode_init(const struct surface_wcn_wmi *wmi, void *packet, size_t capacity);
#endif
