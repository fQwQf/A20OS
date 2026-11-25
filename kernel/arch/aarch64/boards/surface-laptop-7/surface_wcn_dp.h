/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_DP_H
#define A20_SURFACE_WCN_DP_H
#include "core/types.h"
#define SURFACE_WCN_DP_RINGS 21U
#define SURFACE_WCN_LMAC_RINGS 6U
#define SURFACE_WCN_MON_FIRST 4U
#define SURFACE_WCN_MON_ENTRIES 1024U
struct device;
struct surface_wcn_pcie;
struct surface_wcn_qmi;
struct surface_wcn_dp_ring {
    uint32_t descriptors, remote_pointer;
    unsigned head, tail;
};
struct surface_wcn_dp {
    struct surface_wcn_pcie *port;
    struct surface_wcn_dp_ring ring[SURFACE_WCN_DP_RINGS];
    struct {
        uint32_t descriptors, host_pointer, device_pointer;
        unsigned entries, words, number, mac;
        bool destination;
    } lmac[SURFACE_WCN_LMAC_RINGS];
    struct {uint32_t value; unsigned users; bool configured;} bank[7];
    uint32_t iova, link_descriptors, reo_queues;
    unsigned shadow_first;
    bool prepared, started, failed;
};
int surface_wcn_dp_prepare(struct surface_wcn_dp *, struct surface_wcn_pcie *,
                            struct device *, struct surface_wcn_qmi *);
int surface_wcn_dp_start(struct surface_wcn_dp *);
bool surface_wcn_dp_register_allowed(unsigned offset);
/* Queue operations use bounded copies of descriptors, not device pointers. */
int surface_wcn_dp_submit(struct surface_wcn_dp *, unsigned ring, const void *, size_t);
int surface_wcn_dp_receive(struct surface_wcn_dp *, unsigned ring, void *, size_t);
#endif
