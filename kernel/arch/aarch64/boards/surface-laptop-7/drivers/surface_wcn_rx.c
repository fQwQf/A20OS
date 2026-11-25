/* SPDX-License-Identifier: Apache-2.0 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "surface_wcn_rx.h"
#include "surface_wcn_rx_wire.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_pcie.h"

#ifdef CONFIG_SURFACE_DRIVERS
_Static_assert(SURFACE_WCN_DP_RINGS == 13 + A20_WCN_RX_RING_COUNT, "REO ring count");
static unsigned get16(const void *v)
{
    const uint8_t *p = v;
    return p[0] | (unsigned)p[1] << 8;
}
static uint32_t get32(const void *v)
{
    return get16(v) | (uint32_t)get16((const uint8_t *)v+2) << 16;
}
static uint64_t get64(const void *v)
{
    return get32(v) | (uint64_t)get32((const uint8_t *)v+4) << 32;
}
static void put32(uint8_t *p, unsigned v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = v >> (8*i);
}
#define FIELD(p,type,member) ((p)+__builtin_offsetof(struct type,member))

static uint32_t buffer_address(const struct surface_wcn_rx *rx, unsigned slot)
{
    return rx->buffers[slot / SURFACE_WCN_RX_BUFFERS_PER_BLOCK] +
           (slot % SURFACE_WCN_RX_BUFFERS_PER_BLOCK) * SURFACE_WCN_RX_BYTES;
}

int surface_wcn_rx_prepare(struct surface_wcn_rx *rx, struct surface_wcn_dp *dp,
                            struct surface_wcn_cc *cc, struct device *dev)
{
    if (rx->failed)
        return -ENODEV;
    if (rx->prepared)
        return rx->dp == dp && rx->cc == cc ? 0 : -EBUSY;
    if (!dp->started || !cc->enabled)
        return -ENODEV;
    struct surface_pcie_smmu *dma = &dp->port->dma;
    if (surface_pcie_dma_blocks_free(dma) < SURFACE_WCN_RX_BLOCKS + 2)
        return -ENOSPC;
    /* Each descriptor carries its own bus address. Keep the allocation
     * viable even when firmware owns the SMMU and RAM is fragmented. */
    for (unsigned block = 0; block < SURFACE_WCN_RX_BLOCKS; block++) {
        int rc = surface_pcie_smmu_alloc(dma, dev, SURFACE_PCIE_DMA_BLOCK, &rx->buffers[block]);
        if (rc) {
            /* The DMA domain releases any acquired blocks at shutdown. */
            rx->failed = true;
            return rc;
        }
    }
    for (unsigned mac = 0; mac < 2; mac++) {
        const typeof(dp->lmac[0]) *r = &dp->lmac[SURFACE_WCN_MON_FIRST + mac];
        int rc = surface_pcie_smmu_alloc(dma, dev, r->entries * SURFACE_WCN_RX_BYTES,
                                         &rx->monitor_buffers[mac]);
        for (unsigned slot = 0; !rc && slot < r->entries; slot++) {
            uint8_t desc[8];
            put32(desc, rx->monitor_buffers[mac] + slot * SURFACE_WCN_RX_BYTES);
            put32(desc + 4, (6U << 8) | slot << 12);
            rc = surface_pcie_smmu_write(dma, r->descriptors + slot * 8, desc, sizeof(desc));
        }
        rx->monitor_head[mac] = r->entries - 1;
        uint8_t hp[4];
        put32(hp, rx->monitor_head[mac] * r->words);
        if (!rc)
            rc = surface_pcie_smmu_write(dma, r->host_pointer, hp, sizeof(hp));
        if (rc) {
            rx->failed = true;
            return rc;
        }
    }
    rx->dp = dp; rx->cc = cc;
    for (unsigned i = 0; i < SURFACE_WCN_RX_BUFFERS; i++)
        rx->free[i] = SURFACE_WCN_RX_BUFFERS-1-i;
    rx->free_count = SURFACE_WCN_RX_BUFFERS;
    rx->prepared = true;
    kinfo("[SURFACE-WCN] RX pool: %u buffers, %u bytes each\n", SURFACE_WCN_RX_BUFFERS, SURFACE_WCN_RX_BYTES);
    return 0;
}

static int refill(struct surface_wcn_rx *rx)
{
    struct surface_wcn_dp *dp = rx->dp;
    uint8_t raw[8];
    int rc = surface_pcie_smmu_read(&dp->port->dma, dp->lmac[0].device_pointer, raw, 4);
    if (rc)
        return rc;
    unsigned tail = get32(raw), entries = dp->lmac[0].entries;
    if (tail >= entries*2 || tail % 2)
        return -EPROTO;
    tail /= 2;
    unsigned completed = (tail+entries-rx->refill_tail) % entries;
    unsigned pending = (rx->refill_head+entries-rx->refill_tail) % entries;
    if (completed > pending)
        return -EPROTO;
    rx->refill_tail = tail;
    bool changed = false;
    for (unsigned budget = 0; budget < 64 && rx->free_count; budget++) {
        unsigned head = (rx->refill_head+1) % entries;
        if (head == tail) {
            rx->refill_primed = true;
            break;
        }
        unsigned slot = rx->free[rx->free_count-1];
        if (slot >= SURFACE_WCN_RX_BUFFERS || rx->posted[slot])
            return -EPROTO;
        unsigned generation = rx->generation[slot] % 4095 + 1;
        unsigned cookie = SURFACE_WCN_CC_TX_COUNT+slot;
        rc = surface_wcn_cc_set(rx->cc, cookie, generation);
        if (rc)
            return rc;
        put32(raw, buffer_address(rx, slot));
        put32(raw+4, (6U << 8) | cookie << 12); /* WCN7850 RX RBM SW1 */
        rc = surface_pcie_smmu_write(&dp->port->dma, dp->lmac[0].descriptors+rx->refill_head*8, raw, 8);
        if (rc)
            return rc;
        rx->generation[slot] = generation;
        rx->posted[slot] = true;
        rx->free_count--;
        rx->refill_head = head;
        changed = true;
    }
    if (changed) {
        put32(raw, rx->refill_head*2);
        return surface_pcie_smmu_write(&dp->port->dma, dp->lmac[0].host_pointer, raw, 4);
    }
    return 0;
}

static int buffer_slot(struct surface_wcn_rx *rx, uint64_t token, unsigned cookie,
                        uint32_t physical, unsigned *slot)
{
    unsigned generation;
    if (token) {
        unsigned decoded;
        int rc = surface_wcn_cc_decode(rx->cc, token, true, &decoded, &generation);
        if (rc || decoded != cookie)
            return -EPROTO;
    } else {
        /* Hardware cookie-conversion failure uses the original cookie and
         * DMA address. Both must match an actually posted host buffer. */
        if (cookie < SURFACE_WCN_CC_TX_COUNT || cookie >= SURFACE_WCN_CC_COUNT)
            return -EPROTO;
        generation = rx->generation[cookie-SURFACE_WCN_CC_TX_COUNT];
    }
    if (cookie < SURFACE_WCN_CC_TX_COUNT || cookie >= SURFACE_WCN_CC_COUNT)
        return -EPROTO;
    *slot = cookie-SURFACE_WCN_CC_TX_COUNT;
    if (!rx->posted[*slot] || generation != rx->generation[*slot] ||
        physical != buffer_address(rx, *slot))
        return -EPROTO;
    return 0;
}

static int recycle(struct surface_wcn_rx *rx, unsigned slot)
{
    if (!rx->posted[slot] || rx->free_count >= SURFACE_WCN_RX_BUFFERS)
        return -EPROTO;
    rx->posted[slot] = false;
    rx->free[rx->free_count++] = slot;
    rx->recycled++;
    return 0;
}

static int release_link(struct surface_wcn_rx *rx, const uint8_t *entry)
{
    unsigned address = get32(entry), info = get32(entry+4), cookie = info >> 12;
    struct surface_wcn_dp *dp = rx->dp;
    if ((info & 255U) || address < dp->link_descriptors ||
        address-dp->link_descriptors >= 32768U*128 || (address-dp->link_descriptors) % 128)
        return -EPROTO;
    unsigned index = (address-dp->link_descriptors)/128;
    if (cookie != ((32768-index+0x4000U) << 3))
        return -EPROTO;
    uint8_t command[32] = {0};
    memcpy(command, entry, 8);
    /* SW releases an MSDU link: WBM returns its buffers through the RX
     * release ring, then puts the link back in its idle list. */
    put32(command+8, 4U | (1U << 3) | (1U << 6));
    int rc = surface_wcn_dp_submit(dp, 1, command, sizeof(command));
    if (rc == -EAGAIN) {
        memcpy(rx->pending_link, command, sizeof(command));
        rx->link_pending = true;
        return 0;
    }
    return rc;
}

static bool deliver_msdu(struct surface_wcn_rx *rx, unsigned ring, const uint8_t *packet,
                         unsigned capacity, unsigned boundary)
{
    const uint8_t *end = FIELD(packet, wcn_hal_rx_desc_wcn7850, msdu_end);
    const uint8_t *mpdu = FIELD(packet, wcn_hal_rx_desc_wcn7850, mpdu_start);
    unsigned info13 = get32(FIELD(end, wcn_rx_msdu_end_qcn9274, info13));
    unsigned info14 = get32(FIELD(end, wcn_rx_msdu_end_qcn9274, info14));
    unsigned info11 = get32(FIELD(end, wcn_rx_msdu_end_qcn9274, info11));
    unsigned length = get32(FIELD(end, wcn_rx_msdu_end_qcn9274, info10)) & 0x3fffU;
    unsigned padding = (get16(FIELD(end, wcn_rx_msdu_end_qcn9274, info5)) >> 10) & 3U;
    unsigned offset = sizeof(struct wcn_hal_rx_desc_wcn7850)+padding;
    const uint32_t errors = (1U << 12) | (1U << 15) | (3U << 16) | (1U << 22) | (0x3fU << 26);
    if (!(info14 & (1U << 31)) || (info13 & errors) || !length ||
        length > A20_WCN_RX_MAX_MSDU || offset > capacity || length > capacity-offset)
        return false;

    struct surface_wcn_rx_info metadata = {
        .payload_offset = offset, .payload_bytes = length,
        .frequency = get32(FIELD(end, wcn_rx_msdu_end_qcn9274, phy_meta_data)) >> 16,
        .peer = get16(FIELD(mpdu, wcn_rx_mpdu_start_qcn9274, sw_peer_id)),
        .decapsulation = (info11 >> 8) & 3U,
        .tid = (get32(FIELD(mpdu, wcn_rx_mpdu_start_qcn9274, info2)) >> 15) & 15U,
        .decrypted = ((info14 >> 10) & 7U) == 0,
        .flags = A20_WCN_RX_VALID | (ring << A20_WCN_RX_RING_SHIFT) | boundary,
        .sequence = rx->ring_sequence[ring],
    };
    if (rx->deliver)
        rx->deliver(rx->context, packet, offset+length, &metadata);
    rx->received++;
    return true;
}

/* As in ath12k_wifi7_dp_rx_msdu_coalesce, keep MPDU_START from the
 * first buffer, but take MSDU_END (including length/pad) from the last.
 * The broker bounds an MSDU to two buffers and copies data before recycling. */
static bool complete_partial(struct surface_wcn_rx *rx, unsigned ring, const uint8_t *last)
{
    struct surface_wcn_rx_partial *partial = &rx->partial[ring];
    const size_t header = sizeof(struct wcn_hal_rx_desc_wcn7850);
    const uint8_t *end = FIELD(last, wcn_hal_rx_desc_wcn7850, msdu_end);
    unsigned info5 = get16(FIELD(end, wcn_rx_msdu_end_qcn9274, info5));
    unsigned first_bytes = SURFACE_WCN_RX_BYTES-header-((info5>>10)&3U);
    unsigned payload = get32(FIELD(end, wcn_rx_msdu_end_qcn9274, info10)) & 0x3fffU;
    if (payload <= first_bytes || payload > A20_WCN_RX_MAX_MSDU)
        return false;
    unsigned tail_bytes = payload-first_bytes;
    if (tail_bytes > SURFACE_WCN_RX_BYTES-header ||
        tail_bytes > sizeof(partial->packet)-SURFACE_WCN_RX_BYTES)
        return false;

    memcpy(partial->packet,last,__builtin_offsetof(struct wcn_hal_rx_desc_wcn7850,rx_padding0));
    memcpy(partial->packet+SURFACE_WCN_RX_BYTES,last+header,tail_bytes);
    unsigned boundary = (info5>>12)&(A20_WCN_RX_FIRST|A20_WCN_RX_LAST);
    return deliver_msdu(rx,ring,partial->packet,SURFACE_WCN_RX_BYTES+tail_bytes,boundary);
}

static int receive_packet(struct surface_wcn_rx *rx, unsigned ring, const uint8_t *entry)
{
    struct surface_wcn_rx_partial *partial = &rx->partial[ring];
    uint32_t flags = get32(entry+28);
    if (flags & 1U) {
        /* An unexpected link breaks an in-flight MSDU. Skip its tail too. */
        partial->discard |= partial->active;
        partial->active = false;
        ++rx->ring_sequence[ring];
        return release_link(rx, entry);
    }
    unsigned info = get32(entry+4), cookie = info >> 12, slot;
    if (info & 255U)
        return -EPROTO;
    int rc = buffer_slot(rx, get64(entry+20), cookie, get32(entry), &slot);
    if (rc)
        return rc;
    unsigned msdu = get32(entry+16);
    bool continued = msdu & 4U;
    bool routed = ((flags>>1)&3U)==1;
    uint32_t peer_metadata = get32(entry+12);
    unsigned tid = get32(entry+8)>>28;
    if (!routed || (partial->active && (continued || partial->peer_metadata!=peer_metadata ||
                                                  partial->tid!=tid))) {
        partial->discard = true;
        partial->active = false;
    }

    uint8_t packet[SURFACE_WCN_RX_BYTES];
    if (!partial->discard) {
        rc = surface_pcie_smmu_read(&rx->dp->port->dma, buffer_address(rx, slot),
                                   packet,sizeof(packet));
        if (rc)
            return rc;
        if (continued) {
            memcpy(partial->packet,packet,sizeof(packet));
            partial->peer_metadata=peer_metadata;
            partial->tid=tid;
            partial->active=true;
        }
    }

    if (!continued) {
        ++rx->ring_sequence[ring];
        bool delivered = false;
        if (!partial->discard) {
            if (partial->active)
                delivered = complete_partial(rx,ring,packet);
            else
                delivered = deliver_msdu(rx,ring,packet,sizeof(packet),
                                         msdu&(A20_WCN_RX_FIRST|A20_WCN_RX_LAST));
        }
        partial->active=partial->discard=false;
        if (!delivered)
            rx->dropped++;
    }
    return recycle(rx, slot);
}

static int receive_release(struct surface_wcn_rx *rx, const uint8_t *entry)
{
    unsigned flags = get32(entry+8), type = (flags >> 6) & 7U;
    if (type == 1)
        return release_link(rx, entry);
    if (type != 0)
        return -EPROTO;
    bool converted = flags & (1U << 16);
    unsigned cookie, physical, slot;
    uint64_t token = 0;
    if (converted) {
        token = get64(entry);
        cookie = (get32(entry+28) >> 8) & 0xfffffU;
        if (get32(entry+28) & 255U)
            return -EPROTO;
        physical = get32(entry+24);
    } else {
        cookie = get32(entry+4) >> 12;
        if (get32(entry+4) & 255U)
            return -EPROTO;
        physical = get32(entry);
    }
    int rc = buffer_slot(rx, token, cookie, physical, &slot);
    if (rc)
        return rc;
    rx->dropped++;
    return recycle(rx, slot);
}

static int receive_lmac_error(struct surface_wcn_rx *rx)
{
    uint8_t entry[32];
    typeof(rx->dp->lmac[0]) *ring = &rx->dp->lmac[3];
    int rc = surface_pcie_smmu_read(&rx->dp->port->dma, ring->device_pointer, entry, 4);
    if (rc)
        return rc;
    unsigned head = get32(entry);
    if (head >= ring->entries*ring->words || head % ring->words)
        return -EPROTO;
    if (head/ring->words == rx->error_tail)
        return 0;
    rc = surface_pcie_smmu_read(&rx->dp->port->dma, ring->descriptors+rx->error_tail*32, entry, sizeof(entry));
    if (!rc)
        rc = release_link(rx, entry);
    if (rc)
        return rc;
    rx->error_tail = (rx->error_tail+1) % ring->entries;
    put32(entry, rx->error_tail*ring->words);
    return surface_pcie_smmu_write(&rx->dp->port->dma, ring->host_pointer, entry, 4);
}

/* Each slot owns a permanent, aligned DMA buffer. TP alone does not
 * complete a monitor DMA. Wait for HAL_RX_STATUS_BUFFER_DONE before reuse. */
static int refill_monitor(struct surface_wcn_rx *rx, unsigned mac)
{
    struct surface_pcie_smmu *dma = &rx->dp->port->dma;
    const typeof(rx->dp->lmac[0]) *r = &rx->dp->lmac[SURFACE_WCN_MON_FIRST + mac];
    uint8_t raw[4];
    int rc = surface_pcie_smmu_read(dma, r->device_pointer, raw, sizeof(raw));
    if (rc)
        return rc;
    unsigned tp = get32(raw);
    if (tp >= r->entries * r->words || tp % r->words)
        return -EPROTO;
    unsigned head = rx->monitor_head[mac];
    for (unsigned budget = 0; budget < 32; budget++) {
        unsigned next = (head + 1) % r->entries;
        if (next == tp / r->words)
            break;
        if (rx->monitor_wrapped[mac]) {
            uint32_t buffer = rx->monitor_buffers[mac] + head * SURFACE_WCN_RX_BYTES;
            rc = surface_pcie_smmu_read(dma, buffer, raw, sizeof(raw));
            if (rc)
                return rc;
            if (((get32(raw) >> 1) & 0x1ff) != 294)
                break;
            put32(raw, 0);
            rc = surface_pcie_smmu_write(dma, buffer, raw, sizeof(raw));
            if (rc)
                return rc;
        }
        head = next;
        if (!head)
            rx->monitor_wrapped[mac] = true;
    }
    if (head == rx->monitor_head[mac])
        return 0;
    rx->monitor_head[mac] = head;
    put32(raw, head * r->words);
    return surface_pcie_smmu_write(dma, r->host_pointer, raw, sizeof(raw));
}

void surface_wcn_rx_report(const struct surface_wcn_rx *rx)
{
    if (!rx->prepared)
        return;
    for (unsigned i = 0; i < SURFACE_WCN_LMAC_RINGS; i++) {
        const typeof(rx->dp->lmac[0]) *r = &rx->dp->lmac[i];
        uint8_t host[4] = {0}, device[4] = {0};
        int a = surface_pcie_smmu_read(&rx->dp->port->dma, r->host_pointer, host, sizeof(host));
        int b = surface_pcie_smmu_read(&rx->dp->port->dma, r->device_pointer, device, sizeof(device));
        kinfo("[SURFACE-WCN] HTT RX ring=%u shared host_%s=%u rc=%d device_%s=%u rc=%d\n",
              i, r->destination ? "TP" : "HP", get32(host), a,
              r->destination ? "HP" : "TP", get32(device), b);
    }
}

int surface_wcn_rx_poll(struct surface_wcn_rx *rx)
{
    if (!rx->prepared || rx->failed)
        return -ENODEV;
    int rc = 0;
    if (rx->link_pending) {
        rc = surface_wcn_dp_submit(rx->dp, 1, rx->pending_link, sizeof(rx->pending_link));
        if (rc == -EAGAIN)
            return 0;
        if (!rc)
            rx->link_pending = false;
    }
    unsigned budget = 128;
    for (unsigned ring = 9; ring < SURFACE_WCN_DP_RINGS && !rc && budget && !rx->link_pending; ring++) {
        if (ring == 11 || ring == 12)
            continue;
        while (budget && !rx->link_pending) {
            budget--;
            uint8_t entry[32];
            int bytes = surface_wcn_dp_receive(rx->dp, ring, entry, sizeof(entry));
            if (bytes == -EAGAIN)
                break;
            if (bytes < 0) {rc = bytes; break;}
            if (bytes != 32) {rc = -EPROTO; break;}
            rc = ring == 9 ? receive_release(rx, entry) : ring == 10 ?
                 release_link(rx, entry) : receive_packet(rx, ring-13, entry);
            if (rc || !budget)
                break;
        }
    }
    if (!rc && !rx->link_pending)
        rc = receive_lmac_error(rx);
    if (!rc)
        rc = refill(rx);
    for (unsigned mac = 0; !rc && mac < 2; mac++)
        rc = refill_monitor(rx, mac);
    if (rc)
        rx->failed = true;
    return rc;
}
#endif
