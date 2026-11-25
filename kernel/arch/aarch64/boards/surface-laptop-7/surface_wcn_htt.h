/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_HTT_H
#define A20_SURFACE_WCN_HTT_H
#include "core/types.h"
struct surface_wcn_dp;
struct surface_wcn_htc;
struct surface_wcn_wmi;
struct surface_wcn_htt_peer {
    uint8_t mac[6];
    uint16_t id, ast_hash, ast_index;
    uint8_t vdev;
    bool valid, ast_valid;
    uint32_t generation;
};
struct surface_wcn_htt {
    struct surface_wcn_htc *htc;
    struct surface_wcn_dp *dp;
    uint64_t sent_at, blocked_since;
    unsigned major, minor, rings_sent, filters_sent;
    int probe_error;
    bool probe_sent, probe_answered;
    bool version_sent, version_ready, configured;
    uint32_t peer_generation;
    struct surface_wcn_htt_peer peer[16];
};
int surface_wcn_htt_receive(struct surface_wcn_htt *, const void *, size_t);
int surface_wcn_htt_step(struct surface_wcn_htt *, const struct surface_wcn_wmi *, uint64_t now_ms);
#endif
