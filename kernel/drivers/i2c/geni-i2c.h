#pragma once
#include "core/sync.h"
#include "drivers/i2c/i2c.h"

struct geni_i2c {
    volatile uint8_t *se, *qup;
    i2c_adapter_t adapter;
    mutex_t lock;
    unsigned tx_depth, rx_depth;
    bool registered, closing, engine_owned;
};
int geni_i2c_claim(struct geni_i2c *);
void geni_i2c_select_clock(struct geni_i2c *, unsigned level);
void geni_i2c_start_400khz(struct geni_i2c *);
void geni_i2c_clock_off(struct geni_i2c *);
int geni_i2c_register(struct geni_i2c *, struct device *, const char *name);
int geni_i2c_stop(struct geni_i2c *);
