#ifndef A20_SURFACE_PCIE_SMMU_H
#define A20_SURFACE_PCIE_SMMU_H

#include "core/types.h"

#define SURFACE_PCIE_DMA_BASE 0x10000000U
#define SURFACE_PCIE_DMA_SIZE (8U << 20)
#define SURFACE_PCIE_DMA_BLOCK (2U << 20)
#define SURFACE_PCIE_DMA_EXTRA_BLOCKS 128U

struct device;
struct driver_dma_buffer;

/* One PCIe requester. Caller serializes startup/stop. */
struct surface_pcie_smmu {
    volatile uint8_t *regs;
    struct driver_dma_buffer *tables;
    struct driver_dma_buffer *arena;
    struct driver_dma_buffer *extra[SURFACE_PCIE_DMA_EXTRA_BLOCKS];
    unsigned extra_count, command_prod;
    unsigned direct_blocks;
    uint32_t arena_dma;
    uint64_t old_strtab, old_cmdq;
    uint32_t old_cfg, old_cr1, old_cr2, old_prod, old_cons;
    bool programmed, firmware_owned, failed;
};

static inline bool surface_pcie_dma_ready(const struct surface_pcie_smmu *dma)
{
    return dma->arena && dma->arena_dma && !dma->failed &&
           (dma->programmed || dma->firmware_owned);
}

/* Boot-only controller handoff, after ExitBootServices and before any native
 * PCIe consumer is admitted. Caller owns this entire SMMU resource. Never
 * call this to attach a new client to an already running native domain. */
int surface_pcie_dma_start(struct surface_pcie_smmu *dma, struct device *dev,
                          volatile uint8_t *regs, unsigned sid);

int surface_pcie_smmu_start(struct surface_pcie_smmu *smmu, struct device *dev,
                           volatile uint8_t *regs, unsigned sid);
int surface_pcie_smmu_stop(struct surface_pcie_smmu *smmu);
/* Allocates a contiguous bus-address range. Published addresses remain owned
 * until endpoint shutdown and smmu_stop(). */
unsigned surface_pcie_dma_blocks_free(const struct surface_pcie_smmu *dma);
int surface_pcie_smmu_alloc(struct surface_pcie_smmu *smmu, struct device *dev,
                            size_t bytes, uint32_t *iova);
/* Roll back allocations since a saved extra_count. No address in this tail
 * may have been published to the endpoint. */
int surface_pcie_smmu_release_unpublished(struct surface_pcie_smmu *smmu, unsigned first);
int surface_pcie_smmu_write(struct surface_pcie_smmu *smmu, uint32_t iova,
                            const void *data, size_t bytes);
int surface_pcie_smmu_read(struct surface_pcie_smmu *smmu, uint32_t iova,
                           void *data, size_t bytes);
bool surface_pcie_smmu_read_address(uintptr_t offset, unsigned width);
bool surface_pcie_smmu_write_address(uintptr_t offset, unsigned width);

#endif
