/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_REO_H
#define A20_SURFACE_WCN_REO_H
#include "core/types.h"
#include "uapi/a20/wcn7850.h"
#define SURFACE_WCN_REO_TIDS 17U
#define SURFACE_WCN_REO_QUEUE_BYTES 512U
#define SURFACE_WCN_REO_PEER_BYTES (SURFACE_WCN_REO_TIDS * SURFACE_WCN_REO_QUEUE_BYTES)
#define SURFACE_WCN_REO_PEERS 64U
#define SURFACE_WCN_REO_POOL_BYTES (SURFACE_WCN_REO_PEERS * SURFACE_WCN_REO_PEER_BYTES)
struct surface_wcn_htt;
struct surface_wcn_htt_peer;
struct surface_wcn_dp;
struct surface_wcn_reo {
    unsigned allocated;
    struct {uint32_t generation, base; unsigned commands; bool announced;} peer[16];
    void (*ready)(const struct surface_wcn_htt_peer *);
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
int surface_wcn_reo_step(struct surface_wcn_reo *, struct surface_wcn_htt *, struct surface_wcn_dp *, uint64_t now_ms);
/* Repeatedly submit the same request until 0 (hardware confirmed) or error.
 * -EAGAIN means ring backpressure or a hardware status still outstanding. */
int surface_wcn_reo_update(struct surface_wcn_reo *, struct surface_wcn_htt *, struct surface_wcn_dp *,
                          const struct a20_wcn_reorder *, uint32_t identifier);
#endif
