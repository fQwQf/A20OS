/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 BAR access. Linux ath12k/pci.c uses a dynamic 512 KiB window. */
#include "core/errno.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_hal.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_reset.h"
#ifdef CONFIG_SURFACE_DRIVERS
#define CE_BASE 0x01b80000U
#define CE_STRIDE 0x2000U
#define WINDOW_START 0x80000U
#define WINDOW_MASK (WINDOW_START - 1)
#define WINDOW_ENABLE BIT(30)
static bool valid_register(struct surface_wcn_pcie *port, unsigned offset)
{
    if (offset & 3U)
        return false;
    if (surface_wcn_reset_register_allowed(offset))
        return true;
    if (surface_wcn_dp_register_allowed(offset))
        return true;
    if (port->cmem_bytes && offset >= port->cmem_base &&
        offset - port->cmem_base < port->cmem_bytes)
        return true;
    if (offset == 0xa38050 || offset == 0xa38054 || offset == 0xa34040 ||
        offset == 0xa34044 || offset == 0xa34090 || offset == 0xa34094)
        return true;
    if (offset >= SURFACE_WCN_CE_SHADOW_BASE &&
        offset < SURFACE_WCN_CE_SHADOW_BASE + 4 * 40U)
        return !(offset & 3U);
    if (offset < CE_BASE || offset >= CE_BASE + 5 * CE_STRIDE || (offset & 3U))
        return false;
    unsigned within = offset & 0xfffU;
    return within <= 0xb0 || (within >= 0x400 && within <= 0x40c);
}

static int register_address(struct surface_wcn_pcie *port, unsigned offset,
                              volatile uint8_t **reg)
{
    if (!port->bar || !surface_pcie_dma_ready(&port->dma) || !valid_register(port, offset))
        return -EINVAL;
    if (offset < WINDOW_START) {
        *reg = port->bar + offset;
        return 0;
    }
    /* WCN7850 uses the dynamic window (QCN9274's static mapping is different).
     * Read/modify/write retains any static windows established by firmware.
     * This port is exclusively used by the single radio workqueue. MHI's
     * direct BAR registers do not depend on this window selection. */
    uint32_t saved, check;
    int rc = surface_wcn_try_read32(port->bar + SURFACE_WCN_CE_WINDOW, &saved);
    if (rc || saved == 0xffffffffU)
        return rc ? rc : -EIO;
    uint32_t select = (saved & ~0x3fU) | WINDOW_ENABLE | ((offset >> 19) & 0x3fU);
    rc = surface_wcn_try_write32(port->bar + SURFACE_WCN_CE_WINDOW, select);
    if (!rc)
        rc = surface_wcn_try_read32(port->bar + SURFACE_WCN_CE_WINDOW, &check);
    if (!rc && check != select)
        rc = -EIO;
    if (!rc)
        *reg = port->bar + WINDOW_START + (offset & WINDOW_MASK);
    return rc;
}

int surface_wcn_reg_read32(struct surface_wcn_pcie *port, unsigned offset, uint32_t *value)
{
    volatile uint8_t *reg;
    int rc = register_address(port, offset, &reg);
    return rc ? rc : surface_wcn_try_read32(reg, value);
}

int surface_wcn_reg_write32(struct surface_wcn_pcie *port, unsigned offset, uint32_t value)
{
    volatile uint8_t *reg;
    int rc = register_address(port, offset, &reg);
    return rc ? rc : surface_wcn_try_write32(reg, value);
}

int surface_wcn_cmem_claim(struct surface_wcn_pcie *port, uint64_t start, uint64_t size)
{
    /* CMEM is device-local RAM, not host physical memory. Linux programs
     * the low 32 bits plus hardware CMEM MSB 0x10. Accept the corresponding
     * bare-offset and full-address forms, but never truncate arbitrary bits.
     * Keep the grant to the exact 1024-entry primary table and reject the
     * documented UMAC/CE register blocks as possible RAM aliases. */
    uint64_t high = start >> 32;
    uint32_t low = start;
    if ((high && high != 0x10) || (low & 3U) || size < 4096 ||
        start + size < start || low < 0x100000 || low > 0x2000000 - 4096 ||
        (low < 0xa50000 && low + 4096 > 0xa30000) ||
        (low < 0x1ba0000 && low + 4096 > 0x1b80000))
        return -EINVAL;
    if (port->cmem_bytes)
        return port->cmem_base == low ? 0 : -EBUSY;
    port->cmem_base = low;
    port->cmem_bytes = 4096;
    return 0;
}
#endif
