/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 host SRNG resources, Linux ath12k/dp.c, wifi7/hal_wcn7850.c
 * and wifi7/hal.c. Default memory mode; endpoint domain owns all DMA. */
#include "core/errno.h"
#include "core/klog.h"
#include "drivers/core/driver_hwapi.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_reo.h"
#include "surface_wcn_hal.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_qmi.h"
#define REO 0xa38000U
#define WBM 0xa34000U
#define TCL 0xa44000U
#define SHADOW_BASE 0x8fcU
#define LINK_COUNT 32768U
#define LINK_BYTES 128U

#ifdef CONFIG_SURFACE_DRIVERS
struct dp_geometry {
    uint32_t regs, pointers;
    unsigned entries, words, ring_id;
    bool destination;
};
static const struct dp_geometry geometry[SURFACE_WCN_DP_RINGS] = {
    {WBM+0xd3c, WBM+0x30b8, LINK_COUNT, 2, 120, false},
    {WBM+0x37c, WBM+0x3010, 64, 8, 121, false},
    {TCL+0x900, TCL+0x2000, 512, 8, 24, false},
    {WBM+0xe08, WBM+0x30c8, 32768, 8, 128, true},
    {TCL+0x978, TCL+0x2008, 512, 8, 25, false},
    {WBM+0xef8, WBM+0x30d8, 32768, 8, 130, true},
    {TCL+0x9f0, TCL+0x2010, 512, 8, 26, false},
    {WBM+0xfe8, WBM+0x30e8, 32768, 8, 132, true},
    {REO+0x304, REO+0x3028, 32, 8, 16, false},
    {WBM+0xf70, WBM+0x30e0, 16384, 8, 131, true},
    {REO+0x8a4, REO+0x3088, 128, 8, 0, true},
    {REO+0x28c, REO+0x3020, 256, 12, 20, false},
    {REO+0xa84, REO+0x30a8, 2048, 28, 21, true},
    {REO+0x4e4, REO+0x3048, 2048, 8, 1, true},
    {REO+0x55c, REO+0x3050, 2048, 8, 2, true},
    {REO+0x5d4, REO+0x3058, 2048, 8, 3, true},
    {REO+0x64c, REO+0x3060, 2048, 8, 4, true},
    {REO+0x6c4, REO+0x3068, 2048, 8, 5, true},
    {REO+0x73c, REO+0x3070, 2048, 8, 6, true},
    {REO+0x7b4, REO+0x3078, 2048, 8, 7, true},
    {REO+0x82c, REO+0x3080, 2048, 8, 8, true},
};

bool surface_wcn_dp_register_allowed(unsigned address)
{
    if (address & 3U)
        return false;
    if (address == TCL+0x20 || (address >= TCL+0x240 && address < TCL+0x240+32*24))
        return true;
    if (address >= TCL+0x8c && address < TCL+0x8c+7*4)
        return true;
    if (address == REO || address == REO+0xc || address == REO+0x10 || address == REO+0xb7c ||
        (address >= REO+0xb08 && address <= REO+0xb14))
        return true;
    const unsigned source[] = {0,4,8,0x10,0x1c,0x20,0x30,0x34,0x4c};
    const unsigned destination[] = {0,4,8,0x10,0x14,0x18,0x24,0x4c};
    for (unsigned i = 0; i < SURFACE_WCN_DP_RINGS; i++) {
        const struct dp_geometry *g = &geometry[i];
        if (address == g->pointers || address == g->pointers+4)
            return true;
        const unsigned *offsets = g->destination ? destination : source;
        unsigned count = g->destination ? ARRAY_SIZE(destination) : ARRAY_SIZE(source);
        for (unsigned j = 0; j < count; j++)
            if (address == g->regs+offsets[j])
                return true;
    }
    return false;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = v >> (8*i);
}

int surface_wcn_dp_prepare(struct surface_wcn_dp *dp, struct surface_wcn_pcie *port,
                            struct device *dev, struct surface_wcn_qmi *qmi)
{
    if (dp->failed)
        return -ENODEV;
    if (dp->prepared)
        return dp->port == port && qmi->shadow_count == dp->shadow_first + SURFACE_WCN_DP_RINGS ? 0 : -EBUSY;
    if (dp->iova || qmi->config_accepted || qmi->shadow_count + SURFACE_WCN_DP_RINGS > 40)
        return -EBUSY;
    dp->port = port;
    unsigned bytes = 0;
    for (unsigned i = 0; i < SURFACE_WCN_DP_RINGS; i++) {
        dp->ring[i].descriptors = bytes;
        bytes += geometry[i].entries * geometry[i].words * 4;
        bytes = (bytes + 63U) & ~63U;
        dp->ring[i].remote_pointer = bytes;
        bytes += 64; /* Hardware-only writes, separate from CPU-owned data. */
    }
    /* Firmware programs these PMAC rings through HTT after unified READY.
     * Allocate their descriptors and independent HP/TP cache lines before
     * INIT, like Linux dp_rx_alloc(). Refill and both MAC rings have 4096
     * entries; the RX error destination has 1024. */
    for (unsigned i = 0; i < SURFACE_WCN_LMAC_RINGS; i++) {
        dp->lmac[i].entries = i >= SURFACE_WCN_MON_FIRST ? SURFACE_WCN_MON_ENTRIES : i == 3 ? 1024 : 4096;
        dp->lmac[i].words = i == 3 ? 8 : 2;
        dp->lmac[i].number = i == 1 || i == 2;
        dp->lmac[i].mac = i >= SURFACE_WCN_MON_FIRST ? i - SURFACE_WCN_MON_FIRST : i == 2;
        dp->lmac[i].destination = i == 3;
        dp->lmac[i].descriptors = bytes;
        bytes += dp->lmac[i].entries * dp->lmac[i].words * 4;
        dp->lmac[i].host_pointer = bytes;
        bytes += 64;
        dp->lmac[i].device_pointer = bytes;
        bytes += 64;
    }
    bytes = (bytes + 127U) & ~127U;
    /* Each bank needs contiguous device addresses. Combining unrelated
     * banks forces a 16 MiB buddy allocation on the firmware-owned path. */
    unsigned first_block = port->dma.extra_count;
    /* Reserve peer queues with the rings, before desktop memory pressure.
     * At the current geometry the combined bank still fits the same DMA32
     * buddy order and the same number of SMMU blocks. */
    unsigned reo_offset = bytes;
    bytes += SURFACE_WCN_REO_POOL_BYTES;
    int rc = surface_pcie_smmu_alloc(&port->dma, dev, bytes, &dp->iova);
    if (rc)
        return rc;
    rc = surface_pcie_smmu_alloc(&port->dma, dev, LINK_COUNT * LINK_BYTES,
                                 &dp->link_descriptors);
    if (rc) {
        int rollback = surface_pcie_smmu_release_unpublished(&port->dma, first_block);
        if (rollback) {
            rc = rollback;
            goto fail;
        }
        dp->iova = 0;
        return rc;
    }
    dp->reo_queues = dp->iova + reo_offset;
    bytes += LINK_COUNT * LINK_BYTES;
    for (unsigned i = 0; i < SURFACE_WCN_LMAC_RINGS; i++) {
        dp->lmac[i].descriptors += dp->iova;
        dp->lmac[i].host_pointer += dp->iova;
        dp->lmac[i].device_pointer += dp->iova;
    }
    dp->shadow_first = qmi->shadow_count;
    for (unsigned i = 0; i < SURFACE_WCN_DP_RINGS; i++) {
        dp->ring[i].descriptors += dp->iova;
        dp->ring[i].remote_pointer += dp->iova;
        qmi->shadow[qmi->shadow_count++] = geometry[i].pointers + (geometry[i].destination ? 4 : 0);
    }
    /* A contiguous IOVA link-descriptor bank spans physically separate
     * pages. Fill the idle list exactly as one Linux bank, leaving one
     * ring slot empty. Hardware only reads these CPU-produced entries. */
    uint8_t entries[4096];
    for (unsigned first = 0; first < LINK_COUNT - 1; ) {
        unsigned count = LINK_COUNT - 1 - first;
        if (count > sizeof(entries)/8)
            count = sizeof(entries)/8;
        for (unsigned j = 0; j < count; j++) {
            unsigned index = first+j;
            unsigned cookie = ((LINK_COUNT-index+0x4000U) << 3);
            put32(entries+j*8, dp->link_descriptors+index*LINK_BYTES);
            put32(entries+j*8+4, (1U << 8) | (cookie << 12));
        }
        rc = surface_pcie_smmu_write(&port->dma, dp->ring[0].descriptors+first*8, entries, count*8);
        if (rc)
            goto fail;
        first += count;
    }
    /* REO TLV64 command descriptors reserve a stable command number. */
    for (unsigned i = 0; i < geometry[11].entries; i++) {
        put32(entries, i+1);
        rc = surface_pcie_smmu_write(&port->dma, dp->ring[11].descriptors+i*48+8, entries, 4);
        if (rc)
            goto fail;
    }
    dp->prepared = true;
    kinfo("[SURFACE-WCN] REO peer queue pool reserved: DMA=0x%x bytes=%u\n",
          dp->reo_queues, SURFACE_WCN_REO_POOL_BYTES);
    kinfo("[SURFACE-WCN] DP DMA: %u bytes, %u queues, 32768 link descriptors\n", bytes, SURFACE_WCN_DP_RINGS);
    return 0;
fail:
    dp->failed = true;
    return rc;
}

static int write_reg(struct surface_wcn_dp *dp, unsigned reg, uint32_t value)
{
    int rc = surface_wcn_reg_write32(dp->port, reg, value);
    if (rc)
        dp->failed = true;
    return rc;
}

static int update_reg(struct surface_wcn_dp *dp, unsigned reg, uint32_t clear, uint32_t set)
{
    uint32_t value;
    int rc = surface_wcn_reg_read32(dp->port, reg, &value);
    if (rc || value == 0xffffffffU)
        return rc ? rc : -EIO;
    return write_reg(dp, reg, (value & ~clear) | set);
}

static int start_ring(struct surface_wcn_dp *dp, unsigned i)
{
    const struct dp_geometry *g = &geometry[i];
    struct surface_wcn_dp_ring *r = &dp->ring[i];
    unsigned offsets[] = {0x10,0,4,8,0x4c};
    uint32_t values[] = {0, r->descriptors, g->entries*g->words << 8,
                        g->words | (g->destination ? g->ring_id << 8 : 0), 0};
    int rc = 0;
    for (unsigned j = 0; j < ARRAY_SIZE(offsets) && !rc; j++)
        rc = write_reg(dp, g->regs+offsets[j], values[j]);
    unsigned remote = g->destination ? 0x14 : 0x1c;
    if (!rc && i != 0)
        rc = write_reg(dp, g->regs+remote, r->remote_pointer);
    if (!rc && i != 0)
        rc = write_reg(dp, g->regs+remote+4, 0);
    if (!rc)
        rc = write_reg(dp, g->regs+(g->destination ? 0x24 : 0x30), 0);
    if (!rc && !g->destination)
        rc = write_reg(dp, g->regs+0x34, 0);
    if (!rc)
        rc = write_reg(dp, g->pointers, 0);
    if (!rc)
        rc = write_reg(dp, g->pointers+4, 0);
    unsigned misc = (1U << 6) | (g->destination ? 0 : 2U) | (i == 0 ? 1U : 0);
    if (!rc)
        rc = write_reg(dp, g->regs+0x10, misc);
    if (!rc) {
        uint32_t check;
        rc = surface_wcn_reg_read32(dp->port, g->regs+0x10, &check);
        if (!rc && (check == 0xffffffffU || (check & 0x43U) != misc))
            rc = -EIO;
    }
    return rc;
}

static int dscp_tables(struct surface_wcn_dp *dp)
{
    /* Linux's default dscp2tid() maps DSCP 0..63 into eight priorities. */
    uint8_t packed[24] = {0};
    for (unsigned dscp = 0; dscp < 64; dscp++) {
        unsigned bit = dscp*3, value = dscp >> 3;
        packed[bit/8] |= value << (bit%8);
        if (bit%8 > 5)
            packed[bit/8+1] |= value >> (8-bit%8);
    }
    int rc = update_reg(dp, TCL+0x20, 0, 1U << 23);
    for (unsigned table = 0; table < 32 && !rc; table++)
        for (unsigned offset = 0; offset < 24 && !rc; offset += 4) {
            uint32_t value = packed[offset] | (uint32_t)packed[offset+1] << 8 |
                             (uint32_t)packed[offset+2] << 16 | (uint32_t)packed[offset+3] << 24;
            rc = write_reg(dp, TCL+0x240+table*24+offset, value);
        }
    /* Restore the programming gate even after a partial table write. */
    int cleanup = update_reg(dp, TCL+0x20, 1U << 23, 0);
    return rc ? rc : cleanup;
}

int surface_wcn_dp_start(struct surface_wcn_dp *dp)
{
    if (!dp->prepared || dp->failed)
        return -ENODEV;
    if (dp->started)
        return 0;
    int rc = 0;
    for (unsigned i = 0; i < SURFACE_WCN_DP_RINGS && !rc; i++) {
        rc = start_ring(dp, i);
        if (rc)
            kwarn("[SURFACE-WCN] DP ring id=%u base=0x%x startup rc=%d\n",
                  geometry[i].ring_id, geometry[i].regs, rc);
    }
    if (!rc) {
        dp->ring[0].head = LINK_COUNT-1;
        rc = write_reg(dp, SHADOW_BASE+dp->shadow_first*4, (LINK_COUNT-1)*2);
    }
    if (!rc)
        rc = update_reg(dp, REO, 0, 0xc);
    if (!rc)
        rc = update_reg(dp, REO+0xb7c, 0x1fe0000U, 0); /* exception ring 0 */
    for (unsigned i = 0; i < 4 && !rc; i++)
        rc = write_reg(dp, REO+0xb08+i*4, i == 3 ? 40000 : 100000);
    if (!rc)
        rc = write_reg(dp, REO+0xc, 0x43214321U);
    if (!rc)
        rc = write_reg(dp, REO+0x10, 0x43214321U);
    if (!rc)
        rc = dscp_tables(dp);
    dp->failed = rc != 0;
    dp->started = !rc;
    if (!rc)
        kinfo("[SURFACE-WCN] DP common and REO queues started\n");
    return rc;
}

static unsigned get32(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

static int device_index(struct surface_wcn_dp *dp, unsigned i, unsigned *index)
{
    uint8_t pointer[4];
    int rc = surface_pcie_smmu_read(&dp->port->dma, dp->ring[i].remote_pointer, pointer, sizeof(pointer));
    if (rc)
        return rc;
    unsigned value = get32(pointer);
    if (value >= geometry[i].entries*geometry[i].words || value % geometry[i].words)
        return -EPROTO;
    *index = value / geometry[i].words;
    return 0;
}

int surface_wcn_dp_submit(struct surface_wcn_dp *dp, unsigned i, const void *entry, size_t bytes)
{
    if (!dp->started || dp->failed)
        return -ENODEV;
    if (!i || i >= SURFACE_WCN_DP_RINGS || geometry[i].destination ||
        !entry || bytes != geometry[i].words*4)
        return -EINVAL;
    const struct dp_geometry *g = &geometry[i];
    struct surface_wcn_dp_ring *r = &dp->ring[i];
    unsigned tail;
    int rc = device_index(dp, i, &tail);
    if (rc)
        goto fail;
    unsigned completed = (tail+g->entries-r->tail) % g->entries;
    unsigned pending = (r->head+g->entries-r->tail) % g->entries;
    if (completed > pending) {
        rc = -EPROTO;
        goto fail;
    }
    r->tail = tail;
    unsigned next = (r->head+1) % g->entries;
    if (next == r->tail)
        return -EAGAIN;
    rc = surface_pcie_smmu_write(&dp->port->dma, r->descriptors+r->head*bytes, entry, bytes);
    if (!rc) {
        r->head = next;
        rc = write_reg(dp, SHADOW_BASE+(dp->shadow_first+i)*4, r->head*g->words);
    }
fail:
    if (rc)
        dp->failed = true;
    return rc;
}

int surface_wcn_dp_receive(struct surface_wcn_dp *dp, unsigned i, void *entry, size_t capacity)
{
    if (!dp->started || dp->failed)
        return -ENODEV;
    if (i >= SURFACE_WCN_DP_RINGS || !geometry[i].destination || !entry)
        return -EINVAL;
    const struct dp_geometry *g = &geometry[i];
    struct surface_wcn_dp_ring *r = &dp->ring[i];
    unsigned bytes = g->words*4, head;
    if (capacity < bytes)
        return -ENOSPC;
    int rc = device_index(dp, i, &head);
    if (rc)
        goto fail;
    if (head == r->tail)
        return -EAGAIN;
    rc = surface_pcie_smmu_read(&dp->port->dma, r->descriptors+r->tail*bytes, entry, bytes);
    if (!rc) {
        r->tail = (r->tail+1) % g->entries;
        rc = write_reg(dp, SHADOW_BASE+(dp->shadow_first+i)*4, r->tail*g->words);
    }
fail:
    if (rc)
        dp->failed = true;
    return rc ? rc : (int)bytes;
}
#endif
