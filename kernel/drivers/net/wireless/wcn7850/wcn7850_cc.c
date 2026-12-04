/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 hardware cookie conversion, Linux ath12k/dp.c and wifi7/hal.c.
 * SPT contents are opaque tokens, never pointers to trusted kernel objects. */
#include "core/errno.h"
#include "core/klog.h"
#include "wcn7850_cc.h"
#include "wcn7850_hal.h"
#include "wcn7850_bus.h"
#include "wcn7850_qmi.h"

#define REO_CFG0 0x00a38050U
#define REO_CFG1 0x00a38054U
#define WBM_CFG0 0x00a34040U
#define WBM_CFG1 0x00a34044U
#define WBM_CFG2 0x00a34090U
#define WBM_CONVERT 0x00a34094U
#define REO_ENABLE ((1U << 19) | (1U << 20))
#define CC_FIELDS (0x10U | (19U << 8) | (8U << 13) | (1U << 18))
#define CC_TX_MARKER 0xa207cc54U
#define CC_RX_MARKER 0xa207cc52U
#define COOKIE_MASK 0xfffffU
#define GENERATION_MAX 0xfffU

static int read_reg(struct wcn7850_cc *cc, unsigned reg, uint32_t *value)
{
    int rc = wcn7850_reg_read32(cc->port, reg, value);
    if (!rc && *value == ~0U)
        rc = -EIO;
    if (rc)
        klog_event(KLOG_WARN, "SURFACE-WCN", "cookie read reg=0x%x rc=%d\n", reg, rc);
    return rc;
}

static int write_checked(struct wcn7850_cc *cc, unsigned reg, uint32_t value, uint32_t mask)
{
    int rc = wcn7850_reg_write32(cc->port, reg, value);
    uint32_t check = 0;
    if (!rc)
        rc = read_reg(cc, reg, &check);
    if (!rc && ((check ^ value) & mask))
        rc = -EIO;
    if (rc) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "cookie write reg=0x%x expected=0x%x mask=0x%x read=0x%x rc=%d\n",
                   reg, value, mask, check, rc);
        cc->failed = true;
    }
    return rc;
}

int wcn7850_cc_prepare(struct wcn7850_cc *cc, struct wcn7850_bus *port,
                            struct device *dev, const struct wcn7850_qmi *qmi)
{
    if (cc->failed)
        return -ENODEV;
    if (cc->prepared && cc->port == port)
        return 0;
    if (cc->prepared || cc->spt_iova) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "cookie ownership conflict prepared=%u SPT=0x%x\n",
                   cc->prepared, cc->spt_iova);
        return -EBUSY;
    }
    if (!qmi->devmem_valid || !qmi->devmem[0].start || !qmi->devmem[0].size)
        return -ENODATA;
    int rc = wcn7850_cmem_claim(port, qmi->devmem[0].start, qmi->devmem[0].size);
    if (rc) {
        kwarn("[SURFACE-WCN] cookie CMEM claim failed start=0x%llx size=0x%llx claimed=0x%x rc=%d\n",
              (unsigned long long)qmi->devmem[0].start, (unsigned long long)qmi->devmem[0].size,
              wcn7850_bus_cmem(port)->base, rc);
        return rc;
    }
    cc->port = port;
    uint32_t reo, wbm;
    rc = read_reg(cc, REO_CFG1, &reo);
    if (!rc)
        rc = read_reg(cc, WBM_CONVERT, &wbm);
    if (rc)
        return rc;
    /* Like ath12k_dp_cmem_init, populate only this host's PPT entries.
     * No DP queue or packet cookie has been published in this generation.
     * The converter enable bits are configuration, not ownership flags. */
    kinfo("[SURFACE-WCN] cookie pre-PPT CMEM=0x%x REO_CFG1=0x%x WBM_CONVERT=0x%x\n",
          wcn7850_bus_cmem(port)->base, reo, wbm);
    /* IOVA pages are contiguous; SMMUv3 retains any physically separate
     * backing on failed invalidation or device shutdown. Zero SPT slots do
     * not describe active packets and decode rejects them. */
    rc = wcn7850_dma_alloc(wcn7850_bus_dma(port), dev, WCN7850_CC_PAGES * 4096U, &cc->spt_iova);
    if (rc)
        return rc;
    for (unsigned i = 0; i < WCN7850_CC_PAGES; i++) {
        uint32_t entry = (cc->spt_iova + i * 4096U) >> 12;
        rc = write_checked(cc, wcn7850_bus_cmem(port)->base + i * 4, entry, 0xffffffffU);
        if (rc)
            return rc;
    }
    cc->prepared = true;
    kinfo("[SURFACE-WCN] cookie tables: CMEM=0x%x SPT=%u pages TX=%u RX=%u\n",
          wcn7850_bus_cmem(port)->base, WCN7850_CC_PAGES, WCN7850_CC_TX_COUNT, WCN7850_CC_RX_COUNT);
    return 0;
}

int wcn7850_cc_enable(struct wcn7850_cc *cc)
{
    if (!cc->prepared || cc->failed)
        return -ENODEV;
    if (cc->enabled)
        return 0;
    uint32_t value;
    int rc = write_checked(cc, REO_CFG0, wcn7850_bus_cmem(cc->port)->base, 0xffffffffU);
    if (!rc)
        rc = write_checked(cc, REO_CFG1, CC_FIELDS | REO_ENABLE, 0x1fffffU);
    if (!rc)
        rc = write_checked(cc, WBM_CFG0, wcn7850_bus_cmem(cc->port)->base, 0xffffffffU);
    if (!rc)
        rc = write_checked(cc, WBM_CFG1, CC_FIELDS, 0x7ffffU);
    if (!rc)
        rc = read_reg(cc, WBM_CFG2, &value);
    if (!rc)
        rc = write_checked(cc, WBM_CFG2, value | 0xbU, 0xbU);
    if (!rc)
        rc = read_reg(cc, WBM_CONVERT, &value);
    /* Linux WCN7850 enables WBM2SW0/2/3/4 conversion; SW1 is RX refill. */
    if (!rc)
        rc = write_checked(cc, WBM_CONVERT, value | 0x13aU, 0x13aU);
    if (!rc) {
        cc->enabled = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "REO/WBM cookie conversion enabled\n");
    } else {
        cc->failed = true;
    }
    return rc;
}

int wcn7850_cc_set(struct wcn7850_cc *cc, unsigned cookie, unsigned generation)
{
    if (!cc->prepared || cc->failed)
        return -ENODEV;
    if (cookie >= WCN7850_CC_COUNT || !generation || generation > GENERATION_MAX)
        return -EINVAL;
    uint32_t marker = cookie < WCN7850_CC_TX_COUNT ? CC_TX_MARKER : CC_RX_MARKER;
    uint64_t token = (uint64_t)marker << 32 | (uint32_t)(generation << 20) | cookie;
    uint8_t entry[8];
    for (unsigned i = 0; i < 8; i++)
        entry[i] = token >> (i * 8);
    int rc = wcn7850_dma_write(wcn7850_bus_dma(cc->port), cc->spt_iova + cookie * 8, entry, sizeof(entry));
    if (rc)
        cc->failed = true;
    return rc;
}

int wcn7850_cc_decode(const struct wcn7850_cc *cc, uint64_t token, bool receive,
                           unsigned *cookie, unsigned *generation)
{
    if (!cc->prepared || cc->failed)
        return -ENODEV;
    unsigned index = token & COOKIE_MASK;
    unsigned gen = (token >> 20) & GENERATION_MAX;
    uint32_t marker = token >> 32;
    if (!cookie || !generation || !gen || index >= WCN7850_CC_COUNT ||
        receive != (index >= WCN7850_CC_TX_COUNT) ||
        marker != (receive ? CC_RX_MARKER : CC_TX_MARKER))
        return -EPROTO;
    *cookie = index;
    *generation = gen;
    return 0;
}
