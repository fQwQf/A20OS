#ifdef CONFIG_BOARD_PARA_KVM

#include "board.h"
#include "core/arch.h"
#include "drivers/at32f405_io.h"
#include "drivers/kvm_leaf.h"
#include "mcu/leaf.h"

#define CLUSTER_HS_RX_RING_BYTES 2048U
#define DEMUX_NONE               0U
#define DEMUX_CLX_SLIP           1U
#define DEMUX_PKV1_RAW           2U
#define DEMUX_CH9329             3U

static uint8_t g_hs_rx[CLUSTER_HS_RX_RING_BYTES];
static volatile uint32_t g_hs_head;
static volatile uint32_t g_hs_tail;
static volatile uint32_t g_hs_drops;

/* Zero-heap streaming first-packet protocol demuxer (CLX SLIP vs PKV1 vs CH9329) */
static uint8_t  g_demux_state;
static uint8_t  g_demux_buf[72];
static uint32_t g_demux_len;
static uint32_t g_demux_target;

static void hs_ring_push(uint8_t byte)
{
    uint32_t next = (g_hs_head + 1U) % CLUSTER_HS_RX_RING_BYTES;
    if (next == g_hs_tail) {
        g_hs_drops++;
    } else {
        g_hs_rx[g_hs_head] = byte;
        g_hs_head = next;
    }
}

static void hs_tx_reply(const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0U; i < len; i++)
        (void)at32f405_otghs_send_byte(buf[i], 120000U);
}

static int para_kvm_cluster_send(void *ctx, uint8_t byte)
{
    (void)ctx;
    return at32f405_otghs_send_byte(byte, 120000U);
}

static int para_kvm_cluster_recv(void *ctx)
{
    (void)ctx;
    uint32_t flags = arch_irq_save();
    int val = -1;
    if (g_hs_tail != g_hs_head) {
        val = g_hs_rx[g_hs_tail];
        g_hs_tail = (g_hs_tail + 1U) % CLUSTER_HS_RX_RING_BYTES;
    }
    arch_irq_restore(flags);
    return val;
}

int para_kvm_cluster_usb_hs_init(void)
{
    g_hs_head = 0U;
    g_hs_tail = 0U;
    g_hs_drops = 0U;
    g_demux_state = DEMUX_NONE;
    g_demux_len = 0U;
    g_demux_target = 0U;
    if (at32f405_otghs_init() != 0)
        return -1;
    if (a20_mcu_leaf_set_io(para_kvm_cluster_send, para_kvm_cluster_recv, NULL) != 0)
        return -1;
    return 0;
}

static void hs_demux_feed_byte(uint8_t byte)
{
    uint8_t reply[24];

    if (g_demux_state == DEMUX_CLX_SLIP) {
        hs_ring_push(byte);
        if (byte == 0xC0U)
            g_demux_state = DEMUX_NONE;
        return;
    }

    if (g_demux_state == DEMUX_PKV1_RAW) {
        static const uint8_t pkv_sig[4] = { 0x31U, 0x56U, 0x4BU, 0x50U };
        if (g_demux_len < 4U && byte != pkv_sig[g_demux_len]) {
            g_demux_state = DEMUX_NONE;
            g_demux_len = 0U;
        } else {
            g_demux_buf[g_demux_len++] = byte;
            if (g_demux_len == PARA_KVM_LEAF_RPC_BYTES) {
                uint32_t rlen = para_kvm_handle_raw_pkv1_frame(g_demux_buf, reply);
                hs_tx_reply(reply, rlen);
                g_demux_state = DEMUX_NONE;
                g_demux_len = 0U;
            }
            return;
        }
    }

    if (g_demux_state == DEMUX_CH9329) {
        if (g_demux_len == 1U && byte != PARA_KVM_CH9329_HDR1) {
            g_demux_state = DEMUX_NONE;
            g_demux_len = 0U;
        } else {
            g_demux_buf[g_demux_len++] = byte;
            if (g_demux_len == 5U) {
                if (byte > PARA_KVM_CH9329_MAX_DATA) {
                    g_demux_state = DEMUX_NONE;
                    g_demux_len = 0U;
                    return;
                }
                g_demux_target = 6U + (uint32_t)byte;
            }
            if (g_demux_len >= 6U && g_demux_len == g_demux_target) {
                uint32_t rlen = para_kvm_handle_ch9329_frame(g_demux_buf, g_demux_len, reply);
                hs_tx_reply(reply, rlen);
                g_demux_state = DEMUX_NONE;
                g_demux_len = 0U;
            }
            return;
        }
    }

    /* Frame boundary: auto-detect first byte (0xC0 CLX SLIP vs 0x31 PKV1 vs 0x57 CH9329) */
    if (byte == 0xC0U) {
        para_kvm_note_clx_slip_activity();
        hs_ring_push(byte);
        g_demux_state = DEMUX_CLX_SLIP;
    } else if (byte == 0x31U) {
        g_demux_state = DEMUX_PKV1_RAW;
        g_demux_buf[0] = byte;
        g_demux_len = 1U;
    } else if (byte == PARA_KVM_CH9329_HDR0) {
        g_demux_state = DEMUX_CH9329;
        g_demux_buf[0] = byte;
        g_demux_len = 1U;
        g_demux_target = 6U;
    }
}

void para_kvm_cluster_usb_hs_irq(void)
{
    uint8_t byte;
    while (at32f405_otghs_poll_byte(&byte) > 0)
        hs_demux_feed_byte(byte);
}

uint32_t para_kvm_cluster_usb_hs_rx_drops(void)
{
    return g_hs_drops;
}

#endif /* CONFIG_BOARD_PARA_KVM */
