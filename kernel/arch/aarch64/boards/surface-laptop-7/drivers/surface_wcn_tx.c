/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 native-WiFi TCL and WMI management transmission. Register and
 * wire layouts follow Linux ath12k/wifi7/{dp_tx,hal_tx}.c and wmi.c. */
#include "core/errno.h"
#include "core/string.h"
#include "surface_wcn_tx.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_cc.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_hal.h"

#ifdef CONFIG_SURFACE_DRIVERS
static uint32_t get32(const void *v)
{
    const uint8_t *p = v;
    return p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = value >> (8*i);
}

int surface_wcn_tx_prepare(struct surface_wcn_tx *tx, struct surface_wcn_dp *dp,
                            struct surface_wcn_cc *cc, struct surface_wcn_htc *htc, struct device *dev)
{
    if (tx->failed)
        return -ENODEV;
    if (tx->prepared)
        return tx->dp == dp && tx->cc == cc && tx->htc == htc ? 0 : -EBUSY;
    if (tx->buffers)
        return -EBUSY;
    if (!dp->started || !cc->enabled || !htc->started)
        return -ENODEV;
    tx->dp = dp; tx->cc = cc; tx->htc = htc;
    int rc = surface_pcie_smmu_alloc(&dp->port->dma, dev,
                                     SURFACE_WCN_TX_SLOTS*SURFACE_WCN_TX_BYTES, &tx->buffers);
    if (rc)
        return rc;
    /* Linux STA bank: native-WiFi, AST index lookup, address Y, vdev
     * checking. Crypto type is obtained from the installed peer key. */
    const uint32_t bank = 2U | (1U<<9) | (1U<<11) | (1U<<14);
    rc = surface_wcn_reg_write32(dp->port, 0xa4408c, bank);
    if (!rc) {
        uint32_t check;
        rc = surface_wcn_reg_read32(dp->port, 0xa4408c, &check);
        if (!rc && (check & 0x7fffffU) != bank)
            rc = -EIO;
    }
    if (rc) {
        tx->failed = true;
        return rc;
    }
    dp->bank[0].value = bank; dp->bank[0].configured = true; dp->bank[0].users = 1;
    tx->prepared = true;
    return 0;
}

int surface_wcn_tx_send(struct surface_wcn_tx *tx, const struct surface_wcn_tx_params *params,
                         const void *frame, size_t length)
{
    if (!tx->prepared || tx->failed)
        return -ENODEV;
    if (!params || !frame || length < 24 || length > 2304 || params->vdev >= 4 ||
        params->pdev > 2 || params->mac > 1 || params->tid > 15 ||
        params->ast > 0xfffff || params->hash > 15)
        return -EINVAL;
    const uint8_t *p = frame;
    if ((p[0] & 3U) || ((p[0] >> 2) & 3U) != (params->management ? 0U : 2U))
        return -EINVAL;
    unsigned i;
    for (i = 0; i < SURFACE_WCN_TX_SLOTS && tx->slot[tx->next].posted; i++)
        tx->next = (tx->next+1) % SURFACE_WCN_TX_SLOTS;
    if (i == SURFACE_WCN_TX_SLOTS)
        return -EAGAIN;
    unsigned slot = tx->next, generation = tx->slot[slot].generation % 4095 + 1;
    uint32_t address = tx->buffers + slot*SURFACE_WCN_TX_BYTES;
    int rc = surface_pcie_smmu_write(&tx->dp->port->dma, address, frame, length);
    if (rc)
        goto fail;
    if (params->management) {
        uint8_t command[108] = {0};
        unsigned prefix = length < 64 ? length : 64, aligned = (prefix+3)&~3U;
        put32(command, 0x7008);
        put32(command+4, (422U<<16) | 32);
        put32(command+8, params->vdev);
        put32(command+12, (generation<<9) | slot);
        put32(command+16, params->frequency);
        put32(command+20, address);
        put32(command+28, length);
        put32(command+32, prefix);
        put32(command+40, (17U<<16) | aligned);
        memcpy(command+44, frame, prefix);
        rc = surface_wcn_htc_send(tx->htc, SURFACE_WCN_HTC_WMI, command, 44+aligned);
    } else {
        uint8_t entry[32] = {0};
        rc = surface_wcn_cc_set(tx->cc, slot, generation);
        if (rc)
            goto fail;
        put32(entry, address);
        put32(entry+4, (5U<<8) | slot<<12); /* WBM SW0 */
        put32(entry+12, (1U | params->vdev<<3 | params->pdev<<11)<<16);
        put32(entry+16, length | (params->to_firmware ? 1U<<21 : 0));
        put32(entry+20, 1U | params->tid<<4 | params->mac<<9 | params->vdev<<24);
        put32(entry+24, (1U<<24) | params->ast | params->hash<<20);
        rc = surface_wcn_dp_submit(tx->dp, 2, entry, sizeof(entry));
    }
    if (rc == -EAGAIN)
        return rc;
    if (rc)
        goto fail;
    tx->slot[slot].generation = generation;
    tx->slot[slot].identifier = params->identifier;
    tx->slot[slot].management = params->management;
    tx->slot[slot].posted = true;
    tx->pending++; tx->submitted++;
    tx->next = (slot+1) % SURFACE_WCN_TX_SLOTS;
    return 0;
fail:
    /* A failed doorbell can have published DMA. Retain all storage until
     * endpoint reset, bus-master disable and SMMU quiescence complete. */
    tx->failed = true;
    return rc;
}

static int complete(struct surface_wcn_tx *tx, unsigned slot, unsigned generation, bool management, bool acked)
{
    if (slot >= SURFACE_WCN_TX_SLOTS || !tx->slot[slot].posted || !tx->pending ||
        tx->slot[slot].generation != generation || tx->slot[slot].management != management)
        return -EPROTO;
    uint32_t identifier = tx->slot[slot].identifier;
    tx->slot[slot].posted = false;
    tx->pending--; tx->completed++;
    if (tx->complete)
        tx->complete(tx->context, identifier, acked);
    return 0;
}

int surface_wcn_tx_management_event(struct surface_wcn_tx *tx, const void *packet, size_t bytes)
{
    const uint8_t *p = packet;
    if (!tx->prepared || tx->failed || !p || bytes < 28 || get32(p) != 0x7006 ||
        get32(p+4) >> 16 != 423 || (get32(p+4) & 0xffffU) < 20 ||
        (get32(p+4) & 0xffffU) > bytes-8)
        return -EPROTO;
    unsigned id = get32(p+8);
    return complete(tx, id & 511U, id >> 9, true, get32(p+12) == 0);
}

int surface_wcn_tx_poll(struct surface_wcn_tx *tx)
{
    if (!tx->prepared || tx->failed)
        return -ENODEV;
    int rc = 0;
    for (unsigned budget = 0; budget < 128; budget++) {
        uint8_t entry[32];
        rc = surface_wcn_dp_receive(tx->dp, 3, entry, sizeof(entry));
        if (rc == -EAGAIN)
            return 0;
        if (rc < 0)
            break;
        unsigned flags = get32(entry+8), source = flags & 7U;
        if (rc != 32 || ((flags >> 6) & 7U) || (source != 0 && source != 3)) {
            rc = -EPROTO; break;
        }
        unsigned cookie, generation;
        if (flags & (1U<<30)) {
            uint64_t token = get32(entry) | (uint64_t)get32(entry+4)<<32;
            rc = surface_wcn_cc_decode(tx->cc, token, false, &cookie, &generation);
            if (rc)
                break;
        } else {
            cookie = get32(entry+4) >> 12;
            if ((get32(entry+4)&255U) || cookie >= SURFACE_WCN_TX_SLOTS ||
                get32(entry) != tx->buffers+cookie*SURFACE_WCN_TX_BYTES) {
                rc = -EPROTO; break;
            }
            generation = tx->slot[cookie].generation;
        }
        bool acked = !(flags & (1U<<31)) && ((flags>>13) & 15U) == 0;
        rc = complete(tx, cookie, generation, false, acked);
        if (rc)
            break;
    }
    if (rc < 0)
        tx->failed = true;
    return rc < 0 ? rc : 0;
}
#endif
