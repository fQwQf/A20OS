/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_REO_H
#define A20_WCN7850_REO_H
#include "core/types.h"
#include "uapi/a20/wcn7850.h"
#define WCN7850_REO_TIDS 17U
#define WCN7850_REO_QUEUE_BYTES 512U
#define WCN7850_REO_PEER_BYTES (WCN7850_REO_TIDS * WCN7850_REO_QUEUE_BYTES)
#define WCN7850_REO_PEERS 64U
#define WCN7850_REO_POOL_BYTES (WCN7850_REO_PEERS * WCN7850_REO_PEER_BYTES)
struct wcn7850_htt;
struct wcn7850_htt_peer;
struct wcn7850_dp;
struct wcn7850_reo {
    unsigned allocated;
    struct {uint32_t generation, base; unsigned commands; bool announced;} peer[16];
    void (*ready)(const struct wcn7850_htt_peer *);
    uint64_t now_ms;
    unsigned serial;
    bool failed;
    struct {
        struct a20_wcn_reorder request;
        uint32_t identifier;
        uint64_t sent_at;
        bool active, done;
    } pending;
};
int wcn7850_reo_step(struct wcn7850_reo *, struct wcn7850_htt *, struct wcn7850_dp *, uint64_t now_ms);
/* Repeatedly submit the same request until 0 (hardware confirmed) or error.
 * -EAGAIN means ring backpressure or a hardware status still outstanding. */
int wcn7850_reo_update(struct wcn7850_reo *, struct wcn7850_htt *, struct wcn7850_dp *,
                          const struct a20_wcn_reorder *, uint32_t identifier);
#endif
