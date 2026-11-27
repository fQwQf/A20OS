/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 BAR access. Linux ath12k/pci.c uses a dynamic 512 KiB window. */
#include "core/errno.h"
#include "drivers/core/driver_hwapi.h"
#include "wcn7850_bus.h"
#include "wcn7850_reset.h"
#include "wcn7850_ce.h"
#include "wcn7850_hal.h"
#include "wcn7850_dp.h"
#define CE_BASE 0x01b80000U
#define CE_STRIDE 0x2000U
#define WINDOW_START 0x80000U
#define WINDOW_MASK (WINDOW_START - 1)
#define WINDOW_ENABLE BIT(30)
static bool valid_register(struct wcn7850_bus *port, unsigned offset)
{
    if (offset & 3U)
        return false;
    if (wcn7850_reset_register_allowed(offset))
        return true;
    if (wcn7850_dp_register_allowed(offset))
        return true;
    if (wcn7850_bus_cmem(port)->bytes && offset >= wcn7850_bus_cmem(port)->base &&
        offset - wcn7850_bus_cmem(port)->base < wcn7850_bus_cmem(port)->bytes)
        return true;
    if (offset == 0xa38050 || offset == 0xa38054 || offset == 0xa34040 ||
        offset == 0xa34044 || offset == 0xa34090 || offset == 0xa34094)
        return true;
    if (offset >= WCN7850_CE_SHADOW_BASE &&
        offset < WCN7850_CE_SHADOW_BASE + 4 * 40U)
        return !(offset & 3U);
    if (offset < CE_BASE || offset >= CE_BASE + 5 * CE_STRIDE || (offset & 3U))
        return false;
    unsigned within = offset & 0xfffU;
    return within <= 0xb0 || (within >= 0x400 && within <= 0x40c);
}

static int register_address(struct wcn7850_bus *port, unsigned offset,
                              volatile uint8_t **reg)
{
    if (!wcn7850_bus_bar(port) || !wcn7850_dma_ready(wcn7850_bus_dma(port)) || !valid_register(port, offset))
        return -EINVAL;
    if (offset < WINDOW_START) {
        *reg = wcn7850_bus_bar(port) + offset;
        return 0;
    }
    /* WCN7850 uses the dynamic window (QCN9274's static mapping is different).
     * Read/modify/write retains any static windows established by firmware.
     * This port is exclusively used by the single radio workqueue. MHI's
     * direct BAR registers do not depend on this window selection. */
    uint32_t saved, check;
    int rc = wcn7850_read32(wcn7850_bus_bar(port) + WCN7850_CE_WINDOW, &saved);
    if (rc || saved == 0xffffffffU)
        return rc ? rc : -EIO;
    uint32_t select = (saved & ~0x3fU) | WINDOW_ENABLE | ((offset >> 19) & 0x3fU);
    rc = wcn7850_write32(wcn7850_bus_bar(port) + WCN7850_CE_WINDOW, select);
    if (!rc)
        rc = wcn7850_read32(wcn7850_bus_bar(port) + WCN7850_CE_WINDOW, &check);
    if (!rc && check != select)
        rc = -EIO;
    if (!rc)
        *reg = wcn7850_bus_bar(port) + WINDOW_START + (offset & WINDOW_MASK);
    return rc;
}

int wcn7850_reg_read32(struct wcn7850_bus *port, unsigned offset, uint32_t *value)
{
    volatile uint8_t *reg;
    int rc = register_address(port, offset, &reg);
    return rc ? rc : wcn7850_read32(reg, value);
}

int wcn7850_reg_write32(struct wcn7850_bus *port, unsigned offset, uint32_t value)
{
    volatile uint8_t *reg;
    int rc = register_address(port, offset, &reg);
    return rc ? rc : wcn7850_write32(reg, value);
}

int wcn7850_cmem_claim(struct wcn7850_bus *port, uint64_t start, uint64_t size)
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
    if (wcn7850_bus_cmem(port)->bytes)
        return wcn7850_bus_cmem(port)->base == low ? 0 : -EBUSY;
    wcn7850_bus_cmem(port)->base = low;
    wcn7850_bus_cmem(port)->bytes = 4096;
    return 0;
}
