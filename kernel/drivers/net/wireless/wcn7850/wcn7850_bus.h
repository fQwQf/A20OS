/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "core/types.h"

struct device;
struct wcn7850_bus;
struct wcn7850_dma;

/* Geometry of the firmware boot arena and the station buffer pools. */
#define WCN7850_DMA_ARENA_BYTES (8U << 20)
#define WCN7850_DMA_BLOCK_BYTES (2U << 20)

struct wcn7850_cmem { uint32_t base, bytes; };

struct wcn7850_dma *wcn7850_bus_dma(struct wcn7850_bus *);
volatile uint8_t *wcn7850_bus_bar(struct wcn7850_bus *);
struct wcn7850_cmem *wcn7850_bus_cmem(struct wcn7850_bus *);
struct wcn7850_msi { uint32_t address, data; };
/* Translate a chip vector to the MSI message installed by this binding. */
bool wcn7850_bus_msi(struct wcn7850_bus *, unsigned vector, struct wcn7850_msi *);
int wcn7850_bus_poll_msi(struct wcn7850_bus *);
unsigned wcn7850_dma_checkpoint(const struct wcn7850_dma *);
bool wcn7850_dma_ready(const struct wcn7850_dma *);
int wcn7850_read32(const volatile void *reg, uint32_t *value);
int wcn7850_write32(volatile void *reg, uint32_t value);
int wcn7850_read64(const volatile void *reg, uint64_t *value);
int wcn7850_write64(volatile void *reg, uint64_t value);

/* Allocates a contiguous bus-address range. Published addresses remain owned
 * until endpoint shutdown and platform teardown. */
unsigned wcn7850_dma_blocks_free(const struct wcn7850_dma *dma);
int wcn7850_dma_alloc(struct wcn7850_dma *dma, struct device *dev,
                      size_t bytes, uint32_t *iova);
/* Roll back allocations since a saved checkpoint. No address in this tail
 * may have been published to the endpoint. */
int wcn7850_dma_release_unpublished(struct wcn7850_dma *dma, unsigned first);
int wcn7850_dma_write(struct wcn7850_dma *dma, uint32_t iova,
                      const void *data, size_t bytes);
int wcn7850_dma_read(struct wcn7850_dma *dma, uint32_t iova,
                     void *data, size_t bytes);
