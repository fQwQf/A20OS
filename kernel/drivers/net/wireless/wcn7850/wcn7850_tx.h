/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_TX_H
#define A20_WCN7850_TX_H
#include "core/types.h"
#define WCN7850_TX_SLOTS 512U
#define WCN7850_TX_BYTES 4096U
struct device;
struct wcn7850_dp;
struct wcn7850_cc;
struct wcn7850_htc;
struct wcn7850_tx_params {
    uint32_t identifier, ast;
    uint16_t frequency;
    uint8_t vdev, pdev, mac, tid, hash;
    bool management, to_firmware;
};
typedef void (*wcn7850_tx_done_fn)(void *, uint32_t identifier, bool acked);
struct wcn7850_tx {
    struct wcn7850_dp *dp;
    struct wcn7850_cc *cc;
    struct wcn7850_htc *htc;
    wcn7850_tx_done_fn complete;
    void *context;
    uint32_t buffers;
    unsigned next, pending;
    struct {uint32_t identifier; uint16_t generation; bool posted, management;} slot[WCN7850_TX_SLOTS];
    bool prepared, failed;
    uint64_t submitted, completed;
};
int wcn7850_tx_prepare(struct wcn7850_tx *, struct wcn7850_dp *,
                            struct wcn7850_cc *, struct wcn7850_htc *, struct device *);
/* Native-WiFi data frames have no FCS/IV/MIC; hardware keys are installed
 * through WMI. Management frames retain their complete over-air header. */
int wcn7850_tx_send(struct wcn7850_tx *, const struct wcn7850_tx_params *, const void *, size_t);
int wcn7850_tx_poll(struct wcn7850_tx *);
int wcn7850_tx_management_event(struct wcn7850_tx *, const void *, size_t);
#endif
