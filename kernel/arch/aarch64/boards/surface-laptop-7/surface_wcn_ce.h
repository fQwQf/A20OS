/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_WCN_CE_H
#define A20_SURFACE_WCN_CE_H
#include "core/types.h"

#define SURFACE_WCN_CE_RINGS 7U
#define SURFACE_WCN_CE_SHADOW_BASE 0x8fcU
#define SURFACE_WCN_CE_WINDOW 0x310cU

struct device;
struct surface_wcn_pcie;
struct surface_wcn_qmi;
struct surface_wcn_ce_ring {
    uint32_t regs, pointer_reg, descriptor, remote_pointer, buffers;
    unsigned entries, words, buffer_size, ring_id, ce_id;
    unsigned head, tail, outstanding;
    bool status;
};

/* Lifetime is the PCIe SMMU domain's lifetime. No backing memory can be
 * released independently of endpoint shutdown. All callers are serialized. */
struct surface_wcn_ce {
    struct surface_wcn_pcie *port;
    struct surface_wcn_ce_ring ring[SURFACE_WCN_CE_RINGS];
    uint16_t rx_buffer[2][512];
    uint32_t iova;
    bool prepared, started, failed, first_ce1_logged;
};

int surface_wcn_ce_prepare(struct surface_wcn_ce *ce, struct surface_wcn_pcie *port,
                            struct device *dev, struct surface_wcn_qmi *qmi);
int surface_wcn_ce_start(struct surface_wcn_ce *ce);
void surface_wcn_ce_report_pointers(struct surface_wcn_ce *ce);
int surface_wcn_ce_send(struct surface_wcn_ce *ce, unsigned pipe, unsigned transfer_id,
                         const void *packet, size_t length);
typedef int (*surface_wcn_ce_receive_fn)(void *, unsigned, const void *, size_t);
/* -EAGAIN from the consumer leaves the descriptor queued for a later poll. */
int surface_wcn_ce_poll(struct surface_wcn_ce *ce, surface_wcn_ce_receive_fn receive,
                         void *context);
int surface_wcn_ce_read32(struct surface_wcn_pcie *port, unsigned offset, uint32_t *value);
int surface_wcn_ce_write32(struct surface_wcn_pcie *port, unsigned offset, uint32_t value);
/* Encodes Linux WCN7850 target CE/service configuration and this host's
 * actual shadow register addresses. Does not enable hardware. */
int surface_wcn_ce_qmi_config(const struct surface_wcn_qmi *qmi, uint8_t *out, size_t capacity);
#endif
