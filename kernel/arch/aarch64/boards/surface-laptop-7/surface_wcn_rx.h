/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_RX_H
#define A20_SURFACE_WCN_RX_H
#include "core/types.h"
#include "surface_pcie_smmu.h"
#include "surface_wcn_cc.h"
#include "uapi/a20/wcn7850.h"
#define SURFACE_WCN_RX_BUFFERS SURFACE_WCN_CC_RX_COUNT
#define SURFACE_WCN_RX_BYTES 2048U
#define SURFACE_WCN_RX_BUFFERS_PER_BLOCK (SURFACE_PCIE_DMA_BLOCK / SURFACE_WCN_RX_BYTES)
#define SURFACE_WCN_RX_BLOCKS ((SURFACE_WCN_RX_BUFFERS + SURFACE_WCN_RX_BUFFERS_PER_BLOCK - 1) / \
                               SURFACE_WCN_RX_BUFFERS_PER_BLOCK)
#define SURFACE_WCN_RX_REPORT_MAX (A20_WCN_RX_MAX_MSDU+512U)
struct device;
struct surface_wcn_dp;
struct surface_wcn_rx_info {
    uint16_t payload_offset, payload_bytes, frequency, peer;
    uint8_t decapsulation, tid, decrypted, flags;
    uint32_t sequence;
};
struct surface_wcn_rx_partial {
    uint8_t packet[SURFACE_WCN_RX_REPORT_MAX];
    uint32_t peer_metadata;
    uint8_t tid;
    bool active, discard;
};
typedef void (*surface_wcn_rx_frame_fn)(void *, const void *, size_t, const struct surface_wcn_rx_info *);
struct surface_wcn_rx {
    struct surface_wcn_dp *dp;
    struct surface_wcn_cc *cc;
    surface_wcn_rx_frame_fn deliver;
    void *context;
    uint32_t buffers[SURFACE_WCN_RX_BLOCKS];
    uint32_t monitor_buffers[2];
    unsigned monitor_head[2];
    bool monitor_wrapped[2], refill_primed;
    unsigned free_count, refill_head, refill_tail, error_tail;
    uint32_t ring_sequence[A20_WCN_RX_RING_COUNT];
    struct surface_wcn_rx_partial partial[A20_WCN_RX_RING_COUNT];
    uint16_t free[SURFACE_WCN_RX_BUFFERS], generation[SURFACE_WCN_RX_BUFFERS];
    bool posted[SURFACE_WCN_RX_BUFFERS];
    uint8_t pending_link[32];
    bool prepared, failed, link_pending;
    uint64_t received, dropped, recycled;
};
int surface_wcn_rx_prepare(struct surface_wcn_rx *, struct surface_wcn_dp *,
                            struct surface_wcn_cc *, struct device *);
void surface_wcn_rx_report(const struct surface_wcn_rx *);
int surface_wcn_rx_poll(struct surface_wcn_rx *);
#endif
