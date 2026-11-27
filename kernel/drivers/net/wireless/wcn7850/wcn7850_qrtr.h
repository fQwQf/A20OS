#ifndef A20_WCN7850_QRTR_H
#define A20_WCN7850_QRTR_H
#include "core/types.h"
#include "wcn7850_qmi.h"

struct wcn7850_qrtr {
    volatile uint8_t *bar;
    void *arena;
    uint32_t node, wlfw_port;
    uint32_t outgoing[256][13];
    unsigned read, write;
    bool hello_replied, dropped_bad_packet;
    struct wcn7850_qmi qmi;
};
int wcn7850_qrtr_hello(struct wcn7850_qrtr *router);
int wcn7850_qrtr_flush(struct wcn7850_qrtr *router);
int wcn7850_qrtr_receive(void *context, const void *packet, size_t length);
int wcn7850_qrtr_send_data(struct wcn7850_qrtr *router, const void *payload, size_t bytes);
#endif
