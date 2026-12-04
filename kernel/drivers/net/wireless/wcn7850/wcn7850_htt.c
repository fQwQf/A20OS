/* SPDX-License-Identifier: Apache-2.0 */
/* Linux ath12k/dp_htt.c control transport, WCN7850 single-pdev station. */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "wcn7850_htt.h"
#include "wcn7850_htc.h"
#include "wcn7850_dp.h"
#include "wcn7850_bus.h"
#include "wcn7850_wmi.h"
#include "wcn7850_rx_wire.h"

static uint32_t get32(const void *buffer)
{
    const uint8_t *p = buffer;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = v >> (8*i);
}

int wcn7850_htt_receive(struct wcn7850_htt *htt, const void *buffer, size_t bytes)
{
    const uint8_t *p = buffer;
    if (!p || bytes < 4)
        return -EPROTO;
    uint32_t info = get32(p);
    unsigned type = info & 255U;
    if (type == 0) { /* VERSION_CONF */
        unsigned major = (info >> 16) & 255U, minor = (info >> 8) & 255U;
        /* ath12k consumes the first LE32. The firmware may append words
         * inside the HTC payload, in addition to any outer HTC padding. */
        if (!htt->version_sent) {
            klog_event(KLOG_WARN, "SURFACE-WCN", "HTT unsolicited VERSION_CONF word=0x%x bytes=%u\n",
                       info, (unsigned)bytes);
            return 0; /* Wait for the reply to our negotiated metadata version. */
        }
        if (major != 3)
            return -EOPNOTSUPP;
        if (htt->version_ready) {
            if (major != htt->major || minor != htt->minor)
                return -EPROTO;
            if (htt->probe_sent && !htt->probe_answered) {
                htt->probe_answered = true;
                klog_event(KLOG_INFO, "SURFACE-WCN", "HTT VERSION_CONF received after WMI stall probe\n");
            }
            return 0;
        }
        htt->major = major; htt->minor = minor; htt->version_ready = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "HTT VERSION_CONF protocol=%u.%u word=0x%x bytes=%u\n",
                   major, minor, info, (unsigned)bytes);
        return 0;
    }
    if (type == 3 || type == 0x1e || type == 0x2b) {
        if (bytes < (type == 3 ? 12U : 16U) || !htt->version_ready)
            return -EPROTO;
        unsigned vdev = (info >> 8) & 255U, id = info >> 16;
        if (vdev >= 4 || (p[4] & 1U))
            return -EPROTO;
        unsigned nonzero = 0;
        for (unsigned i = 4; i < 10; i++)
            nonzero |= p[i];
        if (!nonzero)
            return -EPROTO;
        unsigned slot = 16;
        for (unsigned i = 0; i < 16; i++) {
            if (htt->peer[i].valid && htt->peer[i].id == id) {
                if (htt->peer[i].vdev != vdev || memcmp(htt->peer[i].mac, p+4, 6))
                    return -EPROTO;
                slot = i; break;
            }
            if (!htt->peer[i].valid && slot == 16)
                slot = i;
        }
        if (slot == 16)
            return -ENOSPC;
        if (!htt->peer[slot].valid) {
            if (htt->peer_generation == 0xffffffffU)
                return -EOVERFLOW;
            htt->peer[slot].generation = ++htt->peer_generation;
        }
        htt->peer[slot].valid = true;
        htt->peer[slot].id = id; htt->peer[slot].vdev = vdev;
        memcpy(htt->peer[slot].mac, p+4, 6);
        htt->peer[slot].ast_hash = type == 3 ? 0 : type == 0x2b ? get32(p+12) >> 16 : get32(p+12) & 0xffffU;
        htt->peer[slot].ast_index = type == 3 ? 0 : type == 0x2b ? get32(p+12) & 0xffffU : get32(p+8) >> 16;
        htt->peer[slot].ast_valid = type != 3;
    } else if (type == 4 || type == 0x1f) {
        unsigned id = info >> 16;
        for (unsigned i = 0; i < 16; i++)
            if (htt->peer[i].valid && htt->peer[i].id == id)
                htt->peer[i].valid = false;
    }
    return 0;
}

static int send_ring(struct wcn7850_htt *htt, unsigned i)
{
    const typeof(htt->dp->lmac[0]) *r = &htt->dp->lmac[i];
    uint8_t packet[52] = {0};
    unsigned type = i == 0 ? 2 : r->destination ? 0 : 1;
    bool monitor = i >= WCN7850_MON_FIRST;
    unsigned id = i == 0 ? 5 : r->destination ? 7 : monitor ? 1 : 0;
    unsigned pdev = i == 0 ? 0 : r->mac+1;
    put32(packet, 0xb | pdev << 8 | id << 16 | type << 24);
    put32(packet+4, r->descriptors);
    put32(packet+12, r->entries*r->words | r->words << 16 | (type == 1 ? 1U << 25 : 0));
    put32(packet+16, r->destination ? r->device_pointer : r->host_pointer);
    put32(packet+24, r->destination ? r->host_pointer : r->device_pointer);
    /* WCN7850 host2rxdma has no MSI group. Monitor status uses DP groups
     * 4 and 5, mapped to vectors 12 and 13 of the verified PCI MSI route. */
    if (monitor) {
        struct wcn7850_msi msi;
        if (!htt->dp->port || !wcn7850_bus_msi(htt->dp->port, 12 + r->mac, &msi))
            return -ENODEV;
        put32(packet+32, msi.address);
        put32(packet+40, msi.data);
    }
    unsigned batch_words = (monitor || r->destination) ? r->words : 0;
    unsigned timer_us = r->destination ? 256 : 200;
    put32(packet+44, ((timer_us >> 3) << 16) | batch_words);
    if (!r->destination)
        put32(packet+48, (r->entries >> 3) * r->words);
    int rc = wcn7850_htc_send(htt->htc, WCN7850_HTC_HTT, packet, sizeof(packet));
    if (!rc)
        kinfo("[SURFACE-WCN] HTT RX ring=%u pdev=%u fw_id=%u type=%u entries=%u words=%u base=0x%x hp_addr=0x%x tp_addr=0x%x\n",
              i, pdev, id, type, r->entries, r->words, r->descriptors,
              get32(packet+16), get32(packet+24));
    return rc;
}

static int send_filter(struct wcn7850_htt *htt, unsigned mac)
{
    uint8_t packet[68] = {0};
    put32(packet, 0xc | (mac+1) << 8 | (1U << 26) | (1U << 28));
    put32(packet+4, 2048);
    put32(packet+16, 1U << 24); /* BAR */
    put32(packet+20, (1U << 18) | (1U << 21) | (1U << 24));
    put32(packet+24, 1U | (1U << 2) | (1U << 3)); /* MPDU, packet, MSDU-end */
    put32(packet+28, sizeof(struct wcn_hal_rx_desc_wcn7850) |
          __builtin_offsetof(struct wcn_hal_rx_desc_wcn7850, pkt_hdr_tlv) << 16);
    put32(packet+32, __builtin_offsetof(struct wcn_hal_rx_desc_wcn7850, mpdu_start_tag) << 16);
    put32(packet+36, __builtin_offsetof(struct wcn_hal_rx_desc_wcn7850, msdu_end_tag));
    return wcn7850_htc_send(htt->htc, WCN7850_HTC_HTT, packet, sizeof(packet));
}

int wcn7850_htt_step(struct wcn7850_htt *htt, const struct wcn7850_wmi *wmi, uint64_t now_ms)
{
    if (!wmi->ready || !wmi->mode_sent || !htt->dp || !htt->dp->started || !htt->htc || !htt->htc->started)
        return 0;
    const uint8_t request[8] = {0,0,0,0,5,4,2,0}; /* TCL metadata v2 */
    int rc;
    if (htt->configured) {
        if (!htt->htc->wmi_blocked)
            htt->blocked_since = 0;
        else if (!htt->blocked_since)
            htt->blocked_since = now_ms;
        else if (!htt->probe_sent && !htt->probe_error && now_ms - htt->blocked_since >= 250) {
            rc = wcn7850_htc_send(htt->htc, WCN7850_HTC_HTT, request, sizeof(request));
            if (rc == -EAGAIN)
                return 0;
            htt->probe_error = rc;
            htt->probe_sent = !rc;
            klog_event(KLOG_INFO, "SURFACE-WCN", "HTT VERSION_REQ WMI stall probe CE4 rc=%d\n", rc);
        }
        return 0;
    }
    if (!htt->version_sent) {
        rc = wcn7850_htc_send(htt->htc, WCN7850_HTC_HTT, request, sizeof(request));
        if (!rc) {
            htt->version_sent = true;
            htt->sent_at = now_ms;
            klog_event(KLOG_INFO, "SURFACE-WCN",
                       "HTT VERSION_REQ posted on endpoint %u\n", htt->htc->htt_endpoint);
        }
    } else if (!htt->version_ready) {
        return now_ms - htt->sent_at >= 3000 ? -ETIMEDOUT : 0;
    } else if (htt->rings_sent < WCN7850_LMAC_RINGS) {
        rc = send_ring(htt, htt->rings_sent);
        if (!rc)
            htt->rings_sent++;
    } else if (htt->filters_sent < 2) {
        rc = send_filter(htt, htt->filters_sent);
        if (!rc)
            htt->filters_sent++;
    } else {
        htt->configured = true;
        klog_event(KLOG_INFO, "SURFACE-WCN", "HTT posted 6 RX ring and 2 filter commands\n");
        return 0;
    }
    return rc == -EAGAIN ? 0 : rc;
}
