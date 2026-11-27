/* SPDX-License-Identifier: Apache-2.0 */
/* The platform retains ownership of its PCIe registers and SMMU domain. */
#include "surface_wcn_pcie.h"

struct wcn7850_dma *wcn7850_bus_dma(struct wcn7850_bus *bus)
{
    return &bus->dma;
}

volatile uint8_t *wcn7850_bus_bar(struct wcn7850_bus *bus)
{
    return bus->bar;
}

struct wcn7850_cmem *wcn7850_bus_cmem(struct wcn7850_bus *bus)
{
    return &bus->cmem;
}

bool wcn7850_bus_msi(struct wcn7850_bus *bus, unsigned vector, struct wcn7850_msi *message)
{
    /* PCIe4 sets up sixteen 32-bit messages starting at data zero. */
    if (!bus->active_msi_cap || vector >= (1U << SURFACE_WLAN_MSI_ORDER))
        return false;
    *message = (struct wcn7850_msi){.address = SURFACE_WCN_PCIE_CFG_BASE, .data = vector};
    return true;
}

unsigned wcn7850_dma_checkpoint(const struct wcn7850_dma *dma)
{
    return dma->extra_count;
}

bool wcn7850_dma_ready(const struct wcn7850_dma *dma)
{
    return surface_pcie_dma_ready(dma);
}

int wcn7850_read32(const volatile void *reg, uint32_t *value)
{
    return surface_wcn_try_read32(reg, value);
}

int wcn7850_write32(volatile void *reg, uint32_t value)
{
    return surface_wcn_try_write32(reg, value);
}

int wcn7850_read64(const volatile void *reg, uint64_t *value)
{
    return surface_wcn_try_read64(reg, value);
}

int wcn7850_write64(volatile void *reg, uint64_t value)
{
    return surface_wcn_try_write64(reg, value);
}
