/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_HTT_H
#define A20_WCN7850_HTT_H
#include "core/types.h"
struct wcn7850_dp;
struct wcn7850_htc;
struct wcn7850_wmi;
struct wcn7850_htt_peer {
    uint8_t mac[6];
    uint16_t id, ast_hash, ast_index;
    uint8_t vdev;
    bool valid, ast_valid;
    uint32_t generation;
};
struct wcn7850_htt {
    struct wcn7850_htc *htc;
    struct wcn7850_dp *dp;
    uint64_t sent_at, blocked_since;
    unsigned major, minor, rings_sent, filters_sent;
    int probe_error;
    bool probe_sent, probe_answered;
    bool version_sent, version_ready, configured;
    uint32_t peer_generation;
    struct wcn7850_htt_peer peer[16];
};
int wcn7850_htt_receive(struct wcn7850_htt *, const void *, size_t);
int wcn7850_htt_step(struct wcn7850_htt *, const struct wcn7850_wmi *, uint64_t now_ms);
#endif
