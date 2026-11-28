#pragma once
#include "core/types.h"

/* CPU mapping and the address seen by the corresponding GPI or QUP stream. */
struct geni_spi_dma { void *base; uint64_t dma_addr; };
struct geni_spi {
    volatile uint8_t *se, *qup, *gp_regs, *gpi;
    struct geni_spi_dma rings, payload;
    unsigned se_index, clk_source, gpi_index, tail[3], pending_ctx, pending_state;
    uint32_t irq_mask, global_enable, interrupt_type, irq_tx, irq_rx;
    uint32_t se_saved[10];
    bool se_owned, gpi_owned, command_pending, broken;
};
int geni_spi_setup(struct geni_spi *);
int geni_spi_select_gpi(struct geni_spi *, uint32_t allowed);
int geni_spi_start_gpi(struct geni_spi *);
int geni_spi_stop_gpi(struct geni_spi *);
void geni_spi_enable_events(struct geni_spi *);
void geni_spi_restore(struct geni_spi *);
size_t geni_spi_ring_bytes(void);
size_t geni_spi_payload_bytes(void);
int geni_spi_transfer(struct geni_spi *, bool read, uint8_t opcode, uint32_t address,
                      unsigned dummy, void *data, size_t size);
