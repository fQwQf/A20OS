/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_HTC_H
#define A20_SURFACE_WCN_HTC_H
#include "core/types.h"
#define SURFACE_WCN_HTC_ENDPOINTS 9U
#define SURFACE_WCN_HTC_WMI 0x100U
#define SURFACE_WCN_HTC_HTT 0x300U
struct surface_wcn_ce;
struct surface_wcn_htc_endpoint {
    unsigned service, maximum, credits;
    uint8_t sequence;
};
typedef int (*surface_wcn_htc_service_fn)(void *, unsigned, const void *, size_t);
struct surface_wcn_htc {
    struct surface_wcn_ce *ce;
    struct surface_wcn_htc_endpoint endpoint[SURFACE_WCN_HTC_ENDPOINTS];
    surface_wcn_htc_service_fn receive;
    void *context;
    uint64_t sent_at;
    unsigned returned_credits, credit_size, total_credits, endpoint_limit;
    unsigned wmi_endpoint, htt_endpoint, pending_service;
    bool timer_armed, ready, started, wmi_blocked;
};
/* Single workqueue: receive is passed directly to CE poll. */
int surface_wcn_htc_receive(void *context, unsigned pipe, const void *packet, size_t bytes);
int surface_wcn_htc_step(struct surface_wcn_htc *htc, uint64_t now_ms);
int surface_wcn_htc_send(struct surface_wcn_htc *htc, unsigned service, const void *, size_t);
#endif
