/* SPDX-License-Identifier: Apache-2.0 */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "surface_wcn_mhi.h"
#include "surface_wcn_qrtr.h"

#ifdef CONFIG_SURFACE_DRIVERS
#define QRTR_CONTROL 0xfffffffeU
#define QRTR_BROADCAST 0xffffffffU
#define QRTR_HELLO 2U
#define QRTR_BYE 3U
#define QRTR_NEW_SERVER 4U
#define QRTR_DEL_SERVER 5U
#define QRTR_RESUME_TX 7U
#define QRTR_LOCAL 1U
#define QRTR_CONTROL_LEGACY 0xffffU
#define WLFW_SERVICE 0x45U

/* QRTR encodes integers little-endian and allows unaligned payloads. */
static uint32_t u32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint16_t u16(const uint8_t *data)
{
    return data[0] | ((uint16_t)data[1] << 8);
}

int surface_wcn_qrtr_send_data(struct surface_wcn_qrtr *r, const void *payload, size_t bytes)
{
    if (!r->wlfw_port)
        return -ENOTCONN;
    if (!payload || bytes > 1024)
        return -EMSGSIZE;
    /* Preserve control-message ordering before the first QMI request. */
    if (r->read != r->write)
        return -EAGAIN;
    uint32_t packet[264] = {1, 1, QRTR_LOCAL, SURFACE_WCN_QMI_PORT, 0, bytes, r->node, r->wlfw_port};
    memcpy((uint8_t *)packet + 32, payload, bytes);
    size_t wire = 32 + ((bytes + 3U) & ~3U);
    return surface_wcn_mhi_send(r->bar, r->arena, packet, wire);
}

static int queue_control(struct surface_wcn_qrtr *r, const uint32_t packet[13])
{
    unsigned next = (r->write + 1) % 256;
    if (next == r->read)
        return -ENOBUFS;
    memcpy(r->outgoing[r->write], packet, sizeof(r->outgoing[0]));
    r->write = next;
    return 0;
}

int surface_wcn_qrtr_flush(struct surface_wcn_qrtr *r)
{
    if (r->read == r->write)
        return 0;
    int rc = surface_wcn_mhi_send(r->bar, r->arena, r->outgoing[r->read],
                                  sizeof(r->outgoing[0]));
    if (!rc)
        r->read = (r->read + 1) % 256;
    return rc == -EAGAIN ? 0 : rc;
}

static int queue_hello(struct surface_wcn_qrtr *r, uint32_t node, uint32_t port)
{
    const uint32_t packet[13] = {1, QRTR_HELLO, QRTR_LOCAL, QRTR_CONTROL, 0, 20,
                                 node, port, QRTR_HELLO};
    return queue_control(r, packet);
}

int surface_wcn_qrtr_hello(struct surface_wcn_qrtr *r)
{
    return queue_hello(r, QRTR_BROADCAST, QRTR_CONTROL);
}

int surface_wcn_qrtr_receive(void *context, const void *packet, size_t length)
{
    struct surface_wcn_qrtr *r = context;
    const uint8_t *p = packet;
    uint32_t type, node, port, dst, dst_port, size;
    unsigned header;
    bool confirm;
    if (length >= 32 && u32(p) == 1) {
        type = u32(p + 4);
        node = u32(p + 8);
        port = u32(p + 12);
        confirm = u32(p + 16) != 0;
        size = u32(p + 20);
        dst = u32(p + 24);
        dst_port = u32(p + 28);
        header = 32;
    } else if (length >= 16 && p[0] == 3) {
        type = p[1];
        confirm = (p[2] & 1U) != 0;
        size = u32(p + 4);
        node = u16(p + 8);
        port = u16(p + 10);
        dst = u16(p + 12);
        dst_port = u16(p + 14);
        if (dst_port == (uint16_t)QRTR_CONTROL || dst_port == QRTR_CONTROL_LEGACY)
            dst_port = QRTR_CONTROL;
        if (port == (uint16_t)QRTR_CONTROL)
            port = QRTR_CONTROL;
        if (dst == 0xffffU)
            dst = QRTR_BROADCAST;
        header = 16U + p[3];
    } else {
        goto malformed;
    }
    if (dst_port == QRTR_CONTROL_LEGACY)
        dst_port = QRTR_CONTROL;
    if (header > length || !size || size > length - header || size > 8192U ||
        ((size + 3U) & ~3U) != length - header ||
        node == QRTR_BROADCAST || node == QRTR_LOCAL)
        goto malformed;
    if (dst != QRTR_LOCAL && dst != QRTR_BROADCAST)
        return 0;
    p += header;
    if (dst_port == QRTR_CONTROL && (size < 4 || u32(p) != type))
        goto malformed;
    if ((type == QRTR_NEW_SERVER || type == QRTR_DEL_SERVER) && size < 20)
        goto malformed;
    if (confirm) {
        /* QRTR credits identify the receiving local socket. The resume
         * packet goes back to the original sender's data port. */
        const uint32_t resume[13] = {1, QRTR_RESUME_TX, dst, dst_port, 0, 20,
                                      node, port, QRTR_RESUME_TX, dst, dst_port};
        int rc = queue_control(r, resume);
        if (rc)
            return rc;
    }
    if (type == 1 && dst_port == SURFACE_WCN_QMI_PORT &&
        r->wlfw_port && node == r->node && port == r->wlfw_port) {
        int rc = surface_wcn_qmi_receive(&r->qmi, p, size);
        if (rc == -EPROTO)
            goto malformed;
        return rc;
    }
    if (dst_port != QRTR_CONTROL)
        return 0;
    if (type == QRTR_HELLO) {
        /* A broadcast probe and a reply to the adjacent router have
         * different destinations. Give each IPCR connection one reply. */
        if (!r->hello_replied) {
            int rc = queue_hello(r, node, port);
            if (rc)
                return rc;
            r->hello_replied = true;
            kinfo("[SURFACE-WCN] QRTR peer node=%u ready\n", node);
        }
    } else if (type == QRTR_NEW_SERVER || type == QRTR_DEL_SERVER) {
        /* Linux ath12k uses WLFW v1, instance 1 on WCN7850. */
        if (u32(p + 4) == WLFW_SERVICE && u32(p + 8) == 0x101U) {
            uint32_t server_node = u32(p + 12), server_port = u32(p + 16);
            if (server_node == QRTR_LOCAL || server_node == QRTR_BROADCAST ||
                !server_port || server_port == QRTR_CONTROL)
                goto malformed;
            if (type == QRTR_NEW_SERVER) {
                if (!r->wlfw_port) {
                    surface_wcn_qmi_reset(&r->qmi);
                    r->node = server_node;
                    r->wlfw_port = server_port;
                    kinfo("[SURFACE-WCN] QMI WLFW v1 instance=1 at %u:%u\n",
                          r->node, r->wlfw_port);
                }
            } else if (r->node == server_node && r->wlfw_port == server_port) {
                return -ECONNRESET; /* Existing firmware queues must be retired. */
            }
        }
    } else if (type == QRTR_BYE && r->wlfw_port && r->node == node) {
        return -ECONNRESET;
    }
    return 0;

malformed:
    /* Recycle this transfer as Linux's QRTR MHI callback does. Pending
     * WLFW requests retain their own timeout and generation checks. */
    if (!r->dropped_bad_packet) {
        r->dropped_bad_packet = true;
        kwarn("[SURFACE-WCN] Dropped malformed QRTR/QMI packet (%lu bytes)\n", (unsigned long)length);
    }
    return 0;
}
#endif
