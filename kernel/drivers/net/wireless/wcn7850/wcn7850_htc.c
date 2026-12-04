/* SPDX-License-Identifier: Apache-2.0 */
/* HTC control and credit framing, following Linux ath12k/htc.{c,h}. */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "wcn7850_ce.h"
#include "wcn7850_htc.h"

static unsigned get16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static void put16(uint8_t *p, unsigned value)
{
    p[0] = value; p[1] = value >> 8;
}

static int send_endpoint(struct wcn7850_htc *htc, unsigned eid,
                          const void *payload, size_t length)
{
    struct wcn7850_htc_endpoint *ep = &htc->endpoint[eid];
    unsigned pipe = !eid ? 0 : ep->service == WCN7850_HTC_WMI ? 3 : 4;
    unsigned capacity = pipe == 4 ? 256 : 2048;
    if (!payload || !length || length > capacity - 8 || (eid && length > ep->maximum))
        return -EMSGSIZE;
    unsigned credits = eid && ep->service == WCN7850_HTC_WMI ?
        (length + 8 + htc->credit_size - 1) / htc->credit_size : 0;
    if (credits > ep->credits)
        return -EAGAIN;
    uint8_t packet[2048] = {0};
    packet[0] = eid;
    packet[1] = credits ? 1 : 0;
    put16(packet + 2, length);
    packet[5] = ep->sequence;
    memcpy(packet + 8, payload, length);
    int rc = wcn7850_ce_send(htc->ce, pipe, eid, packet, length + 8);
    if (!rc) {
        ep->sequence++;
        ep->credits -= credits;
    }
    return rc;
}

int wcn7850_htc_send(struct wcn7850_htc *htc, unsigned service,
                         const void *payload, size_t length)
{
    if (!htc->started)
        return -ENODEV;
    unsigned eid = service == WCN7850_HTC_WMI ? htc->wmi_endpoint :
                   service == WCN7850_HTC_HTT ? htc->htt_endpoint : 0;
    if (!eid)
        return -EINVAL;
    int rc = send_endpoint(htc, eid, payload, length);
    if (service == WCN7850_HTC_WMI && payload && length >= 4) {
        const uint8_t *p = payload;
        unsigned cmd = get16(p) | (unsigned)p[2] << 16;
        bool blocked = rc == -EAGAIN;
        if ((!htc->wmi_blocked && (blocked || cmd == 0x4003 || cmd == 0x3003 || cmd == 0x5001 || cmd == 0x5008)) ||
            (htc->wmi_blocked && !blocked)) {
            unsigned param = (cmd == 0x4003 || cmd == 0x5008) && length >= 20 ? get16(p + 12) : 0;
            klog_event(KLOG_INFO, "SURFACE-WCN",
                       "WMI submit cmd=0x%x param=%u rc=%d eid=%u seq_next=%u credits_left=%u/%u\n",
                       cmd, param, rc, eid, htc->endpoint[eid].sequence,
                       htc->endpoint[eid].credits, htc->total_credits);
        }
        htc->wmi_blocked = blocked;
    }
    return rc;
}

int wcn7850_htc_step(struct wcn7850_htc *htc, uint64_t now_ms)
{
    if (!htc->ce || !htc->ce->started)
        return -ENODEV;
    if (htc->started)
        return 0;
    if (htc->timer_armed && now_ms - htc->sent_at >= 10000) {
        klog_event(KLOG_WARN, "SURFACE-WCN", "HTC timeout ready=%u pending_service=0x%x HTT=%u WMI=%u\n",
                   htc->ready, htc->pending_service, htc->htt_endpoint, htc->wmi_endpoint);
        return -ETIMEDOUT;
    }
    if (!htc->ready || htc->pending_service) {
        if (!htc->timer_armed) {
            htc->sent_at = now_ms;
            htc->timer_armed = true;
        }
        return 0;
    }
    unsigned service = !htc->htt_endpoint ? WCN7850_HTC_HTT :
                       !htc->wmi_endpoint ? WCN7850_HTC_WMI : 0;
    uint8_t payload[12] = {0};
    payload[0] = service ? 2 : 5; /* CONNECT_SERVICE / SETUP_COMPLETE_EX */
    if (service) {
        put16(payload + 2, service);
        put16(payload + 4, service == WCN7850_HTC_WMI ? htc->total_credits << 8 : 8);
    }
    int rc = send_endpoint(htc, 0, payload, service ? 8 : 12);
    if (rc == -EAGAIN)
        return 0;
    if (!rc) {
        htc->pending_service = service;
        htc->sent_at = now_ms;
        htc->timer_armed = service != 0;
        htc->started = !service;
        if (htc->started)
            klog_event(KLOG_INFO, "SURFACE-WCN", "HTC HTT/WMI services connected\n");
    }
    return rc;
}

static int trailer(struct wcn7850_htc *next, const uint8_t *p, size_t bytes)
{
    while (bytes) {
        if (bytes < 4 || p[1] > bytes - 4)
            return -EPROTO;
        unsigned record = p[0], length = p[1];
        p += 4; bytes -= 4;
        if (record == 1) {
            if (!length || length % 4)
                return -EPROTO;
            for (unsigned i = 0; i < length; i += 4) {
                unsigned eid = p[i], credits = p[i + 1];
                if (eid >= WCN7850_HTC_ENDPOINTS)
                    return -EPROTO;
                /* HTC can report credits for control and HTT alongside
                 * WMI. Those endpoints do not consume host credits. */
                if (next->endpoint[eid].service != WCN7850_HTC_WMI)
                    continue;
                if (credits > next->total_credits - next->endpoint[eid].credits)
                    return -EPROTO;
                next->endpoint[eid].credits += credits;
                next->returned_credits += credits;
            }
        }
        p += length; bytes -= length;
    }
    return 0;
}

int wcn7850_htc_receive(void *context, unsigned pipe, const void *packet, size_t bytes)
{
    struct wcn7850_htc *htc = context;
    const uint8_t *p = packet;
    if (!p || bytes < 8 || (pipe != 1 && pipe != 2))
        return -EPROTO;
    unsigned eid = p[0], flags = p[1], length = get16(p + 2);
    if (eid >= WCN7850_HTC_ENDPOINTS || length > bytes - 8)
        return -EPROTO;
    /* Bundling was not negotiated. Reject extra bundled packets instead of
     * silently discarding them. Hardware alignment padding may be present. */
    if (flags & 0xf0U)
        return -EOPNOTSUPP;
    struct wcn7850_htc next = *htc;
    if (eid && !next.endpoint[eid].service)
        return -EPROTO;
    if (flags & 2U) {
        unsigned tail = p[4];
        if (tail < 4 || tail > length)
            return -EPROTO;
        int rc = trailer(&next, p + 8 + length - tail, tail);
        if (rc)
            return rc;
        length -= tail;
    }
    p += 8;
    if (!eid && length) {
        if (length < 2)
            return -EPROTO;
        unsigned message = get16(p);
        if (message == 1) {
            if (length < 8)
                return -EPROTO;
            unsigned count = get16(p + 2), size = get16(p + 4), endpoints = p[6];
            if (htc->ready || !count || count > 255 || !size || endpoints < 3)
                return -EPROTO;
            next.total_credits = count;
            next.credit_size = size;
            next.endpoint_limit = endpoints;
            next.ready = true;
            next.timer_armed = false;
            klog_event(KLOG_INFO, "SURFACE-WCN",
                       "HTC ready: credits=%u size=%u endpoints=%u\n", count, size, endpoints);
        } else if (message == 3) {
            if (length < 12)
                return -EPROTO;
            unsigned service = get16(p + 2), endpoint = p[5], maximum = get16(p + 6);
            if (p[4] || !htc->pending_service || service != htc->pending_service ||
                !endpoint || endpoint >= WCN7850_HTC_ENDPOINTS ||
                endpoint >= htc->endpoint_limit || htc->endpoint[endpoint].service ||
                !maximum || p[8] > length - 12)
                return -EPROTO;
            next.endpoint[endpoint].service = service;
            next.endpoint[endpoint].maximum = maximum;
            if (service == WCN7850_HTC_WMI) {
                next.wmi_endpoint = endpoint;
                next.endpoint[endpoint].credits = next.total_credits;
            } else if (service == WCN7850_HTC_HTT) {
                next.htt_endpoint = endpoint;
            } else {
                return -EPROTO;
            }
            klog_event(KLOG_INFO, "SURFACE-WCN", "HTC service=0x%x endpoint=%u maximum=%u\n",
                       service, endpoint, maximum);
            next.pending_service = 0;
            next.timer_armed = false;
        }
        /* Like ath12k, don't fail the transport for unsolicited EP0
         * events. This driver does not wait for HTC suspend notifications. */
    }
    if (eid && length) {
        /* Credit-only frames have no service payload to route. */
        if (pipe != (next.endpoint[eid].service == WCN7850_HTC_WMI ? 2U : 1U))
            return -EPROTO;
        if (!htc->receive)
            return -ENODEV;
        int rc = htc->receive(htc->context, htc->endpoint[eid].service, p, length);
        if (rc)
            return rc;
    }
    if (next.returned_credits != htc->returned_credits &&
        (htc->returned_credits < 16 || htc->wmi_blocked))
        klog_event(KLOG_INFO, "SURFACE-WCN",
                   "HTC WMI credit return CE%u packet_eid=%u delta=%u total_returned=%u available=%u\n",
                   pipe, eid, next.returned_credits - htc->returned_credits, next.returned_credits,
                   next.endpoint[next.wmi_endpoint].credits);
    *htc = next;
    return 0;
}
