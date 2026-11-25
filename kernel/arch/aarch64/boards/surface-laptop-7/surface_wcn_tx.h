/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_TX_H
#define A20_SURFACE_WCN_TX_H
#include "core/types.h"
#define SURFACE_WCN_TX_SLOTS 512U
#define SURFACE_WCN_TX_BYTES 4096U
struct device;
struct surface_wcn_dp;
struct surface_wcn_cc;
struct surface_wcn_htc;
struct surface_wcn_tx_params {
    uint32_t identifier, ast;
    uint16_t frequency;
    uint8_t vdev, pdev, mac, tid, hash;
    bool management, to_firmware;
};
typedef void (*surface_wcn_tx_done_fn)(void *, uint32_t identifier, bool acked);
struct surface_wcn_tx {
    struct surface_wcn_dp *dp;
    struct surface_wcn_cc *cc;
    struct surface_wcn_htc *htc;
    surface_wcn_tx_done_fn complete;
    void *context;
    uint32_t buffers;
    unsigned next, pending;
    struct {uint32_t identifier; uint16_t generation; bool posted, management;} slot[SURFACE_WCN_TX_SLOTS];
    bool prepared, failed;
    uint64_t submitted, completed;
};
int surface_wcn_tx_prepare(struct surface_wcn_tx *, struct surface_wcn_dp *,
                            struct surface_wcn_cc *, struct surface_wcn_htc *, struct device *);
/* Native-WiFi data frames have no FCS/IV/MIC; hardware keys are installed
 * through WMI. Management frames retain their complete over-air header. */
int surface_wcn_tx_send(struct surface_wcn_tx *, const struct surface_wcn_tx_params *, const void *, size_t);
int surface_wcn_tx_poll(struct surface_wcn_tx *);
int surface_wcn_tx_management_event(struct surface_wcn_tx *, const void *, size_t);
#endif
