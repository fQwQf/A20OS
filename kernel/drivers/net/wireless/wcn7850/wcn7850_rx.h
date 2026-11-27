/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_RX_H
#define A20_WCN7850_RX_H
#include "core/types.h"
#include "wcn7850_bus.h"
#include "wcn7850_cc.h"
#include "uapi/a20/wcn7850.h"
#define WCN7850_RX_BUFFERS WCN7850_CC_RX_COUNT
#define WCN7850_RX_BYTES 2048U
#define WCN7850_RX_BUFFERS_PER_BLOCK (WCN7850_DMA_BLOCK_BYTES / WCN7850_RX_BYTES)
#define WCN7850_RX_BLOCKS ((WCN7850_RX_BUFFERS + WCN7850_RX_BUFFERS_PER_BLOCK - 1) / \
                               WCN7850_RX_BUFFERS_PER_BLOCK)
#define WCN7850_RX_REPORT_MAX (A20_WCN_RX_MAX_MSDU+512U)
struct device;
struct wcn7850_dp;
struct wcn7850_rx_info {
    uint16_t payload_offset, payload_bytes, frequency, peer;
    uint8_t decapsulation, tid, decrypted, flags;
    uint32_t sequence;
};
struct wcn7850_rx_partial {
    uint8_t packet[WCN7850_RX_REPORT_MAX];
    uint32_t peer_metadata;
    uint8_t tid;
    bool active, discard;
};
typedef void (*wcn7850_rx_frame_fn)(void *, const void *, size_t, const struct wcn7850_rx_info *);
struct wcn7850_rx {
    struct wcn7850_dp *dp;
    struct wcn7850_cc *cc;
    wcn7850_rx_frame_fn deliver;
    void *context;
    uint32_t buffers[WCN7850_RX_BLOCKS];
    uint32_t monitor_buffers[2];
    unsigned monitor_head[2];
    bool monitor_wrapped[2], refill_primed;
    unsigned free_count, refill_head, refill_tail, error_tail;
    uint32_t ring_sequence[A20_WCN_RX_RING_COUNT];
    struct wcn7850_rx_partial partial[A20_WCN_RX_RING_COUNT];
    uint16_t free[WCN7850_RX_BUFFERS], generation[WCN7850_RX_BUFFERS];
    bool posted[WCN7850_RX_BUFFERS];
    uint8_t pending_link[32];
    bool prepared, failed, link_pending;
    uint64_t received, dropped, recycled;
};
int wcn7850_rx_prepare(struct wcn7850_rx *, struct wcn7850_dp *,
                            struct wcn7850_cc *, struct device *);
void wcn7850_rx_report(const struct wcn7850_rx *);
int wcn7850_rx_poll(struct wcn7850_rx *);
#endif
