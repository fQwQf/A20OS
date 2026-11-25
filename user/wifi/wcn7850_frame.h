/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef A20_WCN7850_FRAME_H
#define A20_WCN7850_FRAME_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "uapi/a20/wcn7850.h"
/* Native-WiFi to Legion station stack format. The returned frame includes
 * CCMP PN/key-ID plus reserved MIC space only when hardware authenticated
 * the packet. It also reserves the FCS bytes that Legion's RX interface
 * unconditionally removes. Replay validation remains enabled in the stack. */
int wcn_frame_receive(void *, size_t, const struct a20_wcn_rx *, size_t, bool *decrypted);
/* The station consumes one complete MPDU, so CCMP replay state advances once
 * for an A-MSDU even when the hardware delivers multiple MSDU descriptors. */
#define WCN_AMSDU_MAX_BYTES 11454U
struct wcn_rx_aggregate {
    uint8_t frame[26+8+WCN_AMSDU_MAX_BYTES+8+4];
    size_t prefix, body_bytes;
    uint32_t sequence, epoch;
    uint16_t peer, frequency;
};
/* Returns 0 while collecting, negative for a discarded frame, or the byte
 * length of *frame. The result lives in scratch or in the selected ring. */
int wcn_frame_rx_mpdu(struct wcn_rx_aggregate rings[A20_WCN_RX_RING_COUNT],
                      uint32_t sequence, uint32_t epoch,
                      const struct a20_wcn_rx *input, size_t bytes,
                      void *scratch, size_t capacity, const uint8_t **frame, bool *decrypted);
/* Remove QoS control for TCL native-WiFi. The caller supplies frames without
 * IV/MIC and keeps the original TID in its TX request. */
int wcn_frame_transmit(void *, size_t, const void *, size_t);
#endif
