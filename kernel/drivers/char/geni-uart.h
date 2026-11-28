#pragma once
#include "core/types.h"

struct geni_uart {
    volatile uint8_t *se, *qup;
    unsigned tx_depth, rx_depth;
    bool owned;
};
int geni_uart_claim(struct geni_uart *);
int geni_uart_stop(struct geni_uart *);
int geni_uart_start(struct geni_uart *, unsigned clock_level);
int geni_uart_send(struct geni_uart *, const uint8_t *, size_t);
typedef int (*geni_uart_rx_fn)(void *, const uint8_t *, unsigned, bool overrun);
int geni_uart_drain(struct geni_uart *, geni_uart_rx_fn, void *context);
