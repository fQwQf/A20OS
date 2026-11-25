#ifndef A20_SURFACE_WCN_QRTR_H
#define A20_SURFACE_WCN_QRTR_H
#include "core/types.h"
#include "surface_wcn_qmi.h"

struct surface_wcn_qrtr {
    volatile uint8_t *bar;
    void *arena;
    uint32_t node, wlfw_port;
    uint32_t outgoing[256][13];
    unsigned read, write;
    bool hello_replied, dropped_bad_packet;
    struct surface_wcn_qmi qmi;
};
int surface_wcn_qrtr_hello(struct surface_wcn_qrtr *router);
int surface_wcn_qrtr_flush(struct surface_wcn_qrtr *router);
int surface_wcn_qrtr_receive(void *context, const void *packet, size_t length);
int surface_wcn_qrtr_send_data(struct surface_wcn_qrtr *router, const void *payload, size_t bytes);
#endif
