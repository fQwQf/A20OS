/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_HTC_H
#define A20_WCN7850_HTC_H
#include "core/types.h"
#define WCN7850_HTC_ENDPOINTS 9U
#define WCN7850_HTC_WMI 0x100U
#define WCN7850_HTC_HTT 0x300U
struct wcn7850_ce;
struct wcn7850_htc_endpoint {
    unsigned service, maximum, credits;
    uint8_t sequence;
};
typedef int (*wcn7850_htc_service_fn)(void *, unsigned, const void *, size_t);
struct wcn7850_htc {
    struct wcn7850_ce *ce;
    struct wcn7850_htc_endpoint endpoint[WCN7850_HTC_ENDPOINTS];
    wcn7850_htc_service_fn receive;
    void *context;
    uint64_t sent_at;
    unsigned returned_credits, credit_size, total_credits, endpoint_limit;
    unsigned wmi_endpoint, htt_endpoint, pending_service;
    bool timer_armed, ready, started, wmi_blocked;
};
/* Single workqueue: receive is passed directly to CE poll. */
int wcn7850_htc_receive(void *context, unsigned pipe, const void *packet, size_t bytes);
int wcn7850_htc_step(struct wcn7850_htc *htc, uint64_t now_ms);
int wcn7850_htc_send(struct wcn7850_htc *htc, unsigned service, const void *, size_t);
#endif
