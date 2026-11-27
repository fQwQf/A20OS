/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_WCN7850_CE_H
#define A20_WCN7850_CE_H
#include "core/types.h"

#define WCN7850_CE_RINGS 7U
#define WCN7850_CE_SHADOW_BASE 0x8fcU
#define WCN7850_CE_WINDOW 0x310cU

struct device;
struct wcn7850_bus;
struct wcn7850_qmi;
struct wcn7850_ce_ring {
    uint32_t regs, pointer_reg, descriptor, remote_pointer, buffers;
    unsigned entries, words, buffer_size, ring_id, ce_id;
    unsigned head, tail, outstanding;
    bool status;
};

/* Lifetime is the PCIe SMMU domain's lifetime. No backing memory can be
 * released independently of endpoint shutdown. All callers are serialized. */
struct wcn7850_ce {
    struct wcn7850_bus *port;
    struct wcn7850_ce_ring ring[WCN7850_CE_RINGS];
    uint16_t rx_buffer[2][512];
    uint32_t iova;
    bool prepared, started, failed, first_ce1_logged;
};

int wcn7850_ce_prepare(struct wcn7850_ce *ce, struct wcn7850_bus *port,
                            struct device *dev, struct wcn7850_qmi *qmi);
int wcn7850_ce_start(struct wcn7850_ce *ce);
void wcn7850_ce_report_pointers(struct wcn7850_ce *ce);
int wcn7850_ce_send(struct wcn7850_ce *ce, unsigned pipe, unsigned transfer_id,
                         const void *packet, size_t length);
typedef int (*wcn7850_ce_receive_fn)(void *, unsigned, const void *, size_t);
/* -EAGAIN from the consumer leaves the descriptor queued for a later poll. */
int wcn7850_ce_poll(struct wcn7850_ce *ce, wcn7850_ce_receive_fn receive,
                         void *context);
int wcn7850_ce_read32(struct wcn7850_bus *port, unsigned offset, uint32_t *value);
int wcn7850_ce_write32(struct wcn7850_bus *port, unsigned offset, uint32_t value);
/* Encodes Linux WCN7850 target CE/service configuration and this host's
 * actual shadow register addresses. Does not enable hardware. */
int wcn7850_ce_qmi_config(const struct wcn7850_qmi *qmi, uint8_t *out, size_t capacity);
#endif
