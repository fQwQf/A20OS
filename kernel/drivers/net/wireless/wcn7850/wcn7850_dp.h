/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_DP_H
#define A20_WCN7850_DP_H
#include "core/types.h"
#define WCN7850_DP_RINGS 21U
#define WCN7850_LMAC_RINGS 6U
#define WCN7850_MON_FIRST 4U
#define WCN7850_MON_ENTRIES 1024U
struct device;
struct wcn7850_bus;
struct wcn7850_qmi;
struct wcn7850_dp_ring {
    uint32_t descriptors, remote_pointer;
    unsigned head, tail;
};
struct wcn7850_dp {
    struct wcn7850_bus *port;
    struct wcn7850_dp_ring ring[WCN7850_DP_RINGS];
    struct {
        uint32_t descriptors, host_pointer, device_pointer;
        unsigned entries, words, number, mac;
        bool destination;
    } lmac[WCN7850_LMAC_RINGS];
    struct {uint32_t value; unsigned users; bool configured;} bank[7];
    uint32_t iova, link_descriptors, reo_queues;
    unsigned shadow_first;
    bool prepared, started, failed;
};
int wcn7850_dp_prepare(struct wcn7850_dp *, struct wcn7850_bus *,
                            struct device *, struct wcn7850_qmi *);
int wcn7850_dp_start(struct wcn7850_dp *);
bool wcn7850_dp_register_allowed(unsigned offset);
/* Queue operations use bounded copies of descriptors, not device pointers. */
int wcn7850_dp_submit(struct wcn7850_dp *, unsigned ring, const void *, size_t);
int wcn7850_dp_receive(struct wcn7850_dp *, unsigned ring, void *, size_t);
#endif
