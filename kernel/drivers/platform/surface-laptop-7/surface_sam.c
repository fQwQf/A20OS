#include "surface_workers.h"
/* Romulus13 keyboard over Surface Serial Hub on Qualcomm GENI UART2.
 * Register layout: Linux qcom_geni_serial.c, qcom-geni-se.c and gcc-x1e80100.c.
 * Wire protocol: Linux driver-api/surface_aggregator/ssh.rst and surface_hid.c.
 */
#include "core/arch.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/poll.h"
#include "core/timer.h"
#include "core/timekeeping.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_class.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/core/workqueue.h"
#include "drivers/input/evdev.h"
#include "drivers/input/hid_keyboard.h"
#include "drivers/input/virtio_input.h"
#include "mm/slab.h"
#include "surface_ssh.h"
#include "surface_clocks.h"

#define GCC_QUP_SE2_POSTDIV 0x10
#define GCC_QUP_SE2_RCG 0x14
#define GCC_CLK_OFF (1U << 31)
#define GCC_PLL_LOCK (1U << 31)
#define GCC_RCG_UPDATE 1U
#define GCC_QUP_CLOCKS ((1U << 6) | (1U << 7) | (1U << 12))
#define TLMM_PIN_STRIDE 0x1000

#define GENI_FORCE_DEFAULT 0x020
#define GENI_OUTPUT_CTRL 0x024
#define GENI_CGC_CTRL 0x028
#define GENI_STATUS 0x040
#define GENI_M_CLK 0x048
#define GENI_S_CLK 0x04c
#define GENI_IF_DISABLE 0x064
#define GENI_FW_REVISION 0x068
#define GENI_CLK_SELECT 0x07c
#define GENI_LOOPBACK 0x22c
#define GENI_BYTE_GRAN 0x254
#define GENI_DMA_MODE 0x258
#define GENI_TX_CFG 0x25c
#define GENI_TX_PACK0 0x260
#define GENI_TX_PACK1 0x264
#define GENI_TX_BITS 0x268
#define GENI_TX_STOP_BITS 0x26c
#define GENI_TX_LEN 0x270
#define GENI_RX_CFG 0x280
#define GENI_RX_PACK0 0x284
#define GENI_RX_PACK1 0x288
#define GENI_RX_BITS 0x28c
#define GENI_RX_STALE 0x294
#define GENI_TX_PARITY 0x2a4
#define GENI_RX_PARITY 0x2a8
#define GENI_MANUAL_RFR 0x2ac
#define GENI_M_CMD 0x600
#define GENI_M_ABORT 0x604
#define GENI_M_IRQ 0x610
#define GENI_M_IRQ_ENABLE 0x614
#define GENI_M_IRQ_CLEAR 0x618
#define GENI_S_CMD 0x630
#define GENI_S_ABORT 0x634
#define GENI_S_IRQ 0x640
#define GENI_S_IRQ_ENABLE 0x644
#define GENI_S_IRQ_CLEAR 0x648
#define GENI_TX_FIFO 0x700
#define GENI_RX_FIFO 0x780
#define GENI_RX_FIFO_STATUS 0x804
#define GENI_RX_WATERMARK 0x810
#define GENI_RX_RFR 0x814
#define GENI_GSI_EVENT_ENABLE 0xe18
#define GENI_IRQ_ENABLE 0xe1c
#define GENI_TX_PARAM 0xe24
#define GENI_RX_PARAM 0xe28
#define GENI_DMA_STATUS 0xe40
#define GENI_M_ACTIVE 1U
#define GENI_S_ACTIVE (1U << 12)
#define GENI_ABORT 2U
#define GENI_START (1U << 27)
#define GENI_UART 2U
#define GENI_RX_LAST (1U << 31)
#define GENI_RX_WORDS 0x1ffffffU
#define GENI_RX_OVERRUN (1U << 25)

#define SAM_TARGET 1U
#define SAM_REGISTRY 0x21U
#define SAM_HID 0x15U
#define SAM_HID_INSTANCE 1U
#define SAM_HID_DESC 0x04U
#define SAM_EVENT_ENABLE 1U
#define SAM_EVENT_DISABLE 2U
#define SAM_KEYBOARD_REPORT_ID 1U
#define SAM_KEYBOARD_REPORT_SIZE 12U
#define SAM_KEY_COUNT 10U
#define SAM_EVENTS 128U

struct surface_sam {
    volatile uint8_t *se, *qup, *pins;
    volatile uint8_t *se_clock, *ahb_clock;
    struct surface_clock_client clocks;
    uint32_t pin_saved[4], clock_saved[4];
    unsigned pins_changed, clock_changed, uart_owned, rx_depth, tx_depth;
    unsigned clock_level;
    unsigned subscribed, ready, closing, reported_key;
    uint8_t seq;
    uint16_t request;
    uint8_t last_seq[8];
    unsigned seq_count, seq_next;
    uint8_t stream[SAM_MAX_FRAME];
    size_t have;
    uint8_t response[SAM_MAX_PAYLOAD - SAM_COMMAND_SIZE];
    size_t response_len;
    uint8_t reply_category, reply_command, reply_instance;
    uint16_t reply_request;
    int received;
    uint8_t previous[SAM_KEYBOARD_REPORT_SIZE];
    spinlock_t events_lock;
    struct input_event events[SAM_EVENTS];
    unsigned head, tail;
    struct driver_workqueue *queue;
    struct driver_work *work;
};

void input_mux_wake(void);

static int wait_reg(volatile uint8_t *base, unsigned reg, uint32_t mask,
                    uint32_t expected, unsigned milliseconds) {
    const uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(milliseconds);
    do {
        if ((readl_relaxed(base + reg) & mask) == expected)
            return 0;
        arch_cpu_relax();
    } while (timer_get_ticks() < deadline);
    return -ETIMEDOUT;
}

static int pll_ready(struct surface_sam *sam) {
    uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(4);
    for (unsigned spins = 0; spins < 10000; spins++) {
        uint32_t status;
        int rc = surface_clock_read(&sam->clocks, SURFACE_CLOCK_PLL, &status);
        if (rc || (status & GCC_PLL_LOCK)) return rc;
        if (timer_get_ticks() >= deadline) break;
        arch_cpu_relax();
    }
    return -ETIMEDOUT;
}

static int clock_apply(struct surface_sam *sam) {
    volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
    writel(readl(rcg) | GCC_RCG_UPDATE, rcg);
    return wait_reg(rcg, 0, GCC_RCG_UPDATE, 0, 4);
}

static int clock_select_dfs(struct surface_sam *sam) {
    volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
    for (unsigned level = 0; level < 8; level++) {
        uint32_t cfg = readl(rcg + 0x1c + level * 4);
        unsigned source = (cfg >> 8) & 7U;
        /* This port only owns the fixed GPLL0 parent rates. */
        if (source != 1 && source != 6)
            continue;
        uint32_t hid = cfg & 31U;
        uint32_t m = 1, n = 1;
        if ((cfg >> 12) & 3U) {
            m = readl(rcg + 0x5c + level * 4) & 0xffffU;
            n = (~readl(rcg + 0x9c + level * 4) & 0xffffU) + m;
        }
        uint64_t parent = source == 6 ? 300000000ULL : 600000000ULL;
        if (m && parent * 2U * m == 64000000ULL * (hid ? hid + 1 : 2) * n) {
            sam->clock_level = level;
            return 0;
        }
    }
    return -EOPNOTSUPP;
}

static int clock_set_64mhz(struct surface_sam *sam) {
    /* The x1e80100 QUP0 SE2 64-MHz entry is GPLL0-even (300 MHz),
     * prediv 1 and M/N = 16/75. Keep the fixed PLL configuration. */
    if (readl(sam->se_clock + GCC_QUP_SE2_POSTDIV) & 15U)
        return -EOPNOTSUPP;
    int rc = surface_clock_vote(&sam->clocks, 0x30, 1, true);
    if (!rc) rc = pll_ready(sam);
    if (rc)
        return rc;
    volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
    if (readl(rcg + 0x14) & 1U)
        return clock_select_dfs(sam);
    for (unsigned i = 0; i < 4; i++)
        sam->clock_saved[i] = readl(rcg + 4 + i * 4);
    sam->clock_changed = 1;
    writel((sam->clock_saved[1] & ~0xffffU) | 16U, rcg + 0x08);
    writel((sam->clock_saved[2] & ~0xffffU) | ((~(75U - 16U)) & 0xffffU),
           rcg + 0x0c);
    writel((sam->clock_saved[3] & ~0xffffU) | ((~75U) & 0xffffU), rcg + 0x10);
    const uint32_t mask = (1U << 20) | (3U << 12) | (7U << 8) | 31U;
    writel((sam->clock_saved[0] & ~mask) | (2U << 12) | (6U << 8) | 1U,
           rcg + 0x04);
    return clock_apply(sam);
}

static int geni_stop_engines(struct surface_sam *sam) {
    volatile uint8_t *se = sam->se;
    uint32_t active = readl(se + GENI_STATUS);
    if (active & GENI_M_ACTIVE)
        writel(GENI_ABORT, se + GENI_M_ABORT);
    if (active & GENI_S_ACTIVE)
        writel(GENI_ABORT, se + GENI_S_ABORT);
    int rc = wait_reg(se, GENI_STATUS, GENI_M_ACTIVE | GENI_S_ACTIVE, 0, 8);
    if (rc)
        return rc;
    return wait_reg(se, GENI_DMA_STATUS, 3, 0, 8);
}

static int geni_setup(struct surface_sam *sam) {
    int voted = surface_clock_vote(&sam->clocks, 0x20, GCC_QUP_CLOCKS, true);
    if (voted) return voted;
    if (wait_reg(sam->ahb_clock, 0, GCC_CLK_OFF, 0, 5) ||
        wait_reg(sam->ahb_clock, 4, GCC_CLK_OFF, 0, 5) ||
        wait_reg(sam->se_clock, 0, GCC_CLK_OFF, 0, 5))
        return -ETIMEDOUT;

    volatile uint8_t *se = sam->se;
    uint32_t version = readl(sam->qup + 4);
    uint32_t firmware = readl(se + GENI_FW_REVISION);
    uint32_t tx = readl(se + GENI_TX_PARAM);
    uint32_t rx = readl(se + GENI_RX_PARAM);
    unsigned depth_mask = (version >> 16) >= 0x300a ? 0xffU : 0x3fU;
    sam->tx_depth = (tx >> 16) & depth_mask;
    sam->rx_depth = (rx >> 16) & depth_mask;
    kinfo("[SURFACE-SAM] QUP %#x firmware %#x FIFO TX=%u RX=%u\n",
          version, firmware, sam->tx_depth, sam->rx_depth);
    if (version < 0x20050000U || ((firmware >> 8) & 0xff) != GENI_UART ||
        (readl(se + GENI_IF_DISABLE) & 1U) || ((tx >> 24) & 0x3f) != 32 ||
        sam->tx_depth < 8 || sam->rx_depth < 8)
        return -EOPNOTSUPP;

    sam->uart_owned = 1;
    int rc = geni_stop_engines(sam);
    if (rc)
        return rc;
    rc = clock_set_64mhz(sam);
    if (rc)
        return rc;

    for (unsigned i = 0; i < 4; i++) {
        volatile uint8_t *pin = sam->pins + i * TLMM_PIN_STRIDE;
        sam->pin_saved[i] = readl(pin);
        /* GPIO8..11, ALT1 QUP0 SE2, no pull, 2 mA. */
        writel((sam->pin_saved[i] & ~0x1ffU) | (1U << 2), pin);
        sam->pins_changed++;
    }

    writel(0, se + GENI_GSI_EVENT_ENABLE);
    writel(0, se + GENI_IRQ_ENABLE);
    writel(0, se + GENI_M_IRQ_ENABLE);
    writel(0, se + GENI_S_IRQ_ENABLE);
    writel(~0U, se + GENI_M_IRQ_CLEAR);
    writel(~0U, se + GENI_S_IRQ_CLEAR);
    writel(0, se + GENI_DMA_MODE);
    writel(readl(se + GENI_CGC_CTRL) | 0x7fU, se + GENI_CGC_CTRL);
    writel(0x7f, se + GENI_OUTPUT_CTRL);
    writel(1, se + GENI_FORCE_DEFAULT);

    /* 64 MHz / 16 samples, 8N1, hardware RTS/CTS. */
    writel(sam->clock_level, se + GENI_CLK_SELECT);
    writel(0x11, se + GENI_M_CLK);
    writel(0x11, se + GENI_S_CLK);
    writel(0, se + GENI_LOOPBACK);
    writel(0, se + GENI_TX_CFG);
    writel(0, se + GENI_RX_CFG);
    writel(0, se + GENI_TX_PARITY);
    writel(0, se + GENI_RX_PARITY);
    writel(8, se + GENI_TX_BITS);
    writel(8, se + GENI_RX_BITS);
    writel(0, se + GENI_TX_STOP_BITS);
    writel(0, se + GENI_MANUAL_RFR);
    writel(160, se + GENI_RX_STALE);
    /* Four LSB-first 8-bit words per FIFO entry. */
    const uint32_t pack0 = 14U | ((256U | 14U) << 10);
    const uint32_t pack1 = (512U | 14U) | ((768U | 15U) << 10);
    writel(0, se + GENI_BYTE_GRAN);
    writel(pack0, se + GENI_TX_PACK0);
    writel(pack1, se + GENI_TX_PACK1);
    writel(pack0, se + GENI_RX_PACK0);
    writel(pack1, se + GENI_RX_PACK1);
    writel(2, se + GENI_RX_WATERMARK);
    writel(sam->rx_depth - 2, se + GENI_RX_RFR);
    writel(GENI_START, se + GENI_S_CMD);
    return wait_reg(se, GENI_STATUS, GENI_S_ACTIVE, GENI_S_ACTIVE, 5);
}

static int geni_send(struct surface_sam *sam, const uint8_t *data, size_t len) {
    volatile uint8_t *se = sam->se;
    if (len > sam->tx_depth * 4U)
        return -EMSGSIZE;
    int rc = wait_reg(se, GENI_STATUS, GENI_M_ACTIVE, 0, 3);
    if (rc)
        return rc;
    writel(~0U, se + GENI_M_IRQ_CLEAR);
    writel(len, se + GENI_TX_LEN);
    writel(GENI_START, se + GENI_M_CMD);
    for (size_t i = 0; i < len; i += 4) {
        uint32_t word = 0;
        for (unsigned b = 0; b < 4 && i + b < len; b++)
            word |= (uint32_t)data[i + b] << (b * 8);
        writel(word, se + GENI_TX_FIFO);
    }
    return 0;
}

static void ev_push(struct surface_sam *sam, unsigned type, unsigned code,
                    int value) {
    unsigned next = (sam->head + 1) % SAM_EVENTS;
    if (next == sam->tail)
        sam->tail = (sam->tail + 1) % SAM_EVENTS;
    sam->events[sam->head] = (struct input_event){
        .type = type, .code = code, .value = value,
    };
    sam->head = next;
}

static void keyboard_report(struct surface_sam *sam, const uint8_t *report,
                            size_t len) {
    if (!sam->ready || len != SAM_KEYBOARD_REPORT_SIZE ||
        report[0] != SAM_KEYBOARD_REPORT_ID)
        return;
    const uint8_t *keys = report + 2;
    const uint8_t *previous = sam->previous + 2;
    for (unsigned i = 0; i < SAM_KEY_COUNT; i++)
        if (keys[i] && keys[i] <= 3) /* HID rollover reports retain old state. */
            return;
    if (!memcmp(sam->previous + 1, report + 1, len - 1))
        return;
    uint8_t translated[SAM_KEY_COUNT];
    unsigned count = 0;
    unsigned changed = (report[1] ^ sam->previous[1]);
    uint64_t flags = spin_lock_irqsave(&sam->events_lock);
    for (unsigned bit = 0; bit < 8; bit++)
        if (changed & (1U << bit))
            ev_push(sam, EV_KEY, hid_keyboard_modifiers[bit],
                    !!(report[1] & (1U << bit)));
    for (unsigned usage = 4; usage < ARRAY_SIZE(hid_usage_to_linux); usage++) {
        if (!hid_usage_to_linux[usage])
            continue;
        int now = memchr(keys, usage, SAM_KEY_COUNT) != NULL;
        int old = memchr(previous, usage, SAM_KEY_COUNT) != NULL;
        if (now != old) {
            ev_push(sam, EV_KEY, hid_usage_to_linux[usage], now);
            if (now)
                translated[count++] = usage;
        }
    }
    ev_push(sam, EV_SYN, SYN_REPORT, 0);
    memcpy(sam->previous, report, len);
    spin_unlock_irqrestore(&sam->events_lock, flags);
    input_mux_wake();
    for (unsigned i = 0; i < count; i++)
        hid_keyboard_console_key(translated[i], report[1]);
    if (count && !sam->reported_key) {
        sam->reported_key = 1;
        kinfo("[SURFACE-SAM] first keyboard input delivered\n");
    }
}

static int handle_frame(struct surface_sam *sam, const uint8_t *frame) {
    uint8_t type = frame[2], seq = frame[5];
    size_t length = sam_le16(frame + 3);
    if (type == SAM_FRAME_NAK)
        return -EIO;
    if (type != SAM_FRAME_SEQ && type != SAM_FRAME_UNSEQ)
        return 0;
    if (type == SAM_FRAME_SEQ) {
        uint8_t ack[SAM_FRAME_OVERHEAD];
        size_t bytes = sam_make_frame(ack, SAM_FRAME_ACK, seq, NULL, 0);
        int rc = geni_send(sam, ack, bytes);
        if (rc)
            return rc;
        if (memchr(sam->last_seq, seq, sam->seq_count))
            return 0;
        sam->last_seq[sam->seq_next] = seq;
        sam->seq_next = (sam->seq_next + 1) % ARRAY_SIZE(sam->last_seq);
        if (sam->seq_count < ARRAY_SIZE(sam->last_seq))
            sam->seq_count++;
    }
    const uint8_t *payload = frame + SAM_HEADER_SIZE;
    if (length < SAM_COMMAND_SIZE || payload[0] != SAM_COMMAND ||
        payload[2] != 0 || payload[3] != SAM_TARGET)
        return 0;
    size_t len = length - SAM_COMMAND_SIZE;
    const uint8_t *data = payload + SAM_COMMAND_SIZE;
    uint16_t request = sam_le16(payload + 5);
    if (payload[1] == SAM_HID && request == SAM_HID &&
        payload[4] == SAM_HID_INSTANCE && !payload[7]) {
        keyboard_report(sam, data, len);
    } else if (request == sam->reply_request && payload[1] == sam->reply_category &&
               payload[7] == sam->reply_command && payload[4] == sam->reply_instance) {
        memcpy(sam->response, data, len);
        sam->response_len = len;
        sam->received = 1;
    }
    return 0;
}

static int geni_drain(struct surface_sam *sam) {
    volatile uint8_t *se = sam->se;
    uint32_t irq = readl(se + GENI_S_IRQ);
    uint32_t status = readl(se + GENI_RX_FIFO_STATUS);
    unsigned words = status & GENI_RX_WORDS;
    if (words > sam->rx_depth)
        return -EIO;
    if (irq)
        writel(irq, se + GENI_S_IRQ_CLEAR);
    if (irq & GENI_RX_OVERRUN)
        sam->have = 0;
    int result = 0;
    for (unsigned i = 0; i < words; i++) {
        uint32_t word = readl_relaxed(se + GENI_RX_FIFO);
        unsigned bytes = 4;
        if (i + 1 == words && (status & GENI_RX_LAST)) {
            unsigned valid = (status >> 28) & 7;
            if (valid && valid < 4)
                bytes = valid;
        }
        for (unsigned b = 0; b < bytes; b++) {
            sam->stream[sam->have++] = word >> (8 * b);
            int frame;
            while ((frame = sam_frame_size(sam->stream, sam->have)) != 0) {
                if (frame > 0) {
                    int rc = handle_frame(sam, sam->stream);
                    if (rc)
                        result = rc;
                } else {
                    frame = 1;
                }
                sam->have -= frame;
                memmove(sam->stream, sam->stream + frame, sam->have);
            }
        }
    }
    return result;
}

static int sam_exchange(struct surface_sam *sam, uint8_t category, uint8_t command,
                        const uint8_t *data, size_t len) {
    uint8_t instance = category == SAM_HID ? SAM_HID_INSTANCE : 0;
    uint8_t payload[SAM_COMMAND_SIZE + 10] = {
        SAM_COMMAND, category, SAM_TARGET, 0, instance, 0, 0, command,
    };
    uint8_t frame[sizeof(payload) + SAM_FRAME_OVERHEAD];
    if (len > 10)
        return -EINVAL;
    if (++sam->request < 39)
        sam->request = 39;
    sam_put16(payload + 5, sam->request);
    if (len)
        memcpy(payload + SAM_COMMAND_SIZE, data, len);
    size_t bytes = sam_make_frame(frame, SAM_FRAME_SEQ, sam->seq++, payload,
                                  SAM_COMMAND_SIZE + len);
    sam->reply_category = category;
    sam->reply_command = command;
    sam->reply_instance = instance;
    sam->reply_request = sam->request;
    sam->received = 0;
    int rc = -ETIMEDOUT;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        rc = geni_send(sam, frame, bytes);
        if (rc)
            break;
        const uint64_t deadline = timer_get_ticks() + MS_TO_TICKS(110);
        do {
            rc = geni_drain(sam);
            if (rc || sam->received)
                break;
            arch_cpu_relax();
        } while (timer_get_ticks() < deadline);
        if (sam->received || (rc && rc != -EIO))
            break;
        rc = -ETIMEDOUT;
    }
    sam->reply_request = 0;
    return sam->received && !rc ? 0 : rc ? rc : -ETIMEDOUT;
}

static int sam_subscribe(struct surface_sam *sam, uint8_t command) {
    static const uint8_t data[] = {SAM_HID, 0, SAM_HID, 0, SAM_HID_INSTANCE};
    int rc = sam_exchange(sam, SAM_REGISTRY, command, data, sizeof(data));
    if (rc)
        return rc;
    return sam->response_len == 1 && !sam->response[0] ? 0 : -EIO;
}

static int sam_check_keyboard(struct surface_sam *sam) {
    /* Match the first keyboard input collection of 045e:006c as observed
     * on Romulus13: report ID 1, 8 modifiers and ten usage bytes. */
    static const uint8_t prefix[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
        0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x81, 0x02,
        0x75, 0x08, 0x95, 0x0a, 0x19, 0x00, 0x29, 0x91,
        0x26, 0xff, 0x00, 0x81, 0x00,
    };
    const uint8_t request[] = {1, 0, 0, 0, 0, 0x76, 0, 0, 0, 0};
    int rc = sam_exchange(sam, SAM_HID, SAM_HID_DESC, request, sizeof(request));
    if (rc)
        return rc;
    if (sam->response_len < sizeof(request) + sizeof(prefix) ||
        sam->response[0] != 1 || sam_le16(sam->response + 1) ||
        sam_le16(sam->response + 3) ||
        memcmp(sam->response + sizeof(request), prefix, sizeof(prefix)))
        return -EPROTONOSUPPORT;
    return 0;
}

static void sam_seed_wallclock(struct surface_sam *sam)
{
    if (timekeeping_wallclock_from_hw())
        return;
    /* SAM category 1, instance 0, command 0x10 returns LE Unix seconds. */
    int rc = sam_exchange(sam, 1, 0x10, NULL, 0);
    if (!rc && sam->response_len == 4) {
        uint32_t seconds = sam_le16(sam->response) |
                           (uint32_t)sam_le16(sam->response + 2) << 16;
        if (seconds >= 946684800U) {
            timekeeping_wallclock_set_hw(seconds);
            return;
        }
    }
    kwarn("[SURFACE-SAM] RTC unavailable or uninitialized\n");
}

static void surface_poll(void *context) {
    struct surface_sam *sam = context;
    if (__atomic_load_n(&sam->closing, __ATOMIC_ACQUIRE))
        return;
    (void)geni_drain(sam);
    (void)driver_work_schedule(sam->work, timer_get_ticks() + MS_TO_TICKS(5));
}

static int surface_stop(void *context) {
    struct surface_sam *sam = context;
    __atomic_store_n(&sam->closing, 1, __ATOMIC_RELEASE);
    if (sam->queue) {
        int rc = driver_workqueue_destroy(&sam->queue,
                                         timer_get_ticks() + MS_TO_TICKS(1000));
        if (rc)
            return rc;
    }
    sam->ready = 0;
    if (sam->subscribed) {
        int rc = sam_subscribe(sam, SAM_EVENT_DISABLE);
        if (rc)
            return rc;
        sam->subscribed = 0;
    }
    if (sam->uart_owned) {
        int rc = geni_stop_engines(sam);
        if (rc)
            return rc;
        sam->uart_owned = 0;
    }
    while (sam->pins_changed) {
        unsigned index = --sam->pins_changed;
        writel(sam->pin_saved[index], sam->pins + index * TLMM_PIN_STRIDE);
    }
    if (sam->clock_changed) {
        volatile uint8_t *rcg = sam->se_clock + GCC_QUP_SE2_RCG;
        for (unsigned i = 0; i < 4; i++)
            writel(sam->clock_saved[i], rcg + 4 + i * 4);
        int rc = clock_apply(sam);
        if (rc)
            return rc;
        sam->clock_changed = 0;
    }
    return surface_clock_put(&sam->clocks);
}

static void surface_release(void *context) {
    struct surface_sam *sam = context;
    if (sam->work)
        driver_work_put(sam->work);
    kfree(sam);
}

static int surface_probe(device_t *dev) {
    if (!surface_workers_ready())
        return -EPROBE_DEFER;
    int rc = device_probe_use_remove(dev);
    if (rc)
        return rc;
    struct surface_sam *sam = kcalloc(1, sizeof(*sam));
    if (!sam)
        return -ENOMEM;
    spin_init(&sam->events_lock);
    sam->seq = (uint8_t)timer_get_ticks();
    sam->request = 0x200;
    sam->se = device_map_mmio(dev, 0);
    sam->qup = device_map_mmio(dev, 1);
    sam->pins = device_map_mmio(dev, 2);
    sam->se_clock = device_map_mmio(dev, 3);
    sam->ahb_clock = device_map_mmio(dev, 4);
    if (!sam->se || !sam->qup || !sam->pins || !sam->se_clock ||
        !sam->ahb_clock) {
        kfree(sam);
        return -ENXIO;
    }
    rc = device_add_execution_action(dev, surface_stop, surface_release, sam);
    if (rc) {
        kfree(sam);
        return rc;
    }
    dev->drv_priv = sam;
    rc = surface_clock_get(dev, &sam->clocks);
    if (rc) return rc;

    rc = geni_setup(sam);
    if (rc) {
        kwarn("[SURFACE-SAM] GENI UART setup failed (%d)\n", rc);
        return rc;
    }
    /* The EC can queue input while the display is marked off. */
    rc = sam_exchange(sam, 1, 0x16, NULL, 0);
    if (rc)
        kwarn("[SURFACE-SAM] display-on handshake failed (%d)\n", rc);
    sam_seed_wallclock(sam);
    rc = sam_check_keyboard(sam);
    if (rc) {
        kwarn("[SURFACE-SAM] keyboard descriptor request failed (%d)\n", rc);
        return rc;
    }
    rc = sam_subscribe(sam, SAM_EVENT_ENABLE);
    if (rc) {
        kwarn("[SURFACE-SAM] keyboard subscription failed (%d)\n", rc);
        return rc;
    }
    sam->subscribed = 1;
    sam->queue = driver_workqueue_create();
    if (!sam->queue)
        return -ENOMEM;
    sam->work = driver_work_create(sam->queue, surface_poll, sam);
    if (!sam->work)
        return -ENOMEM;
    sam->ready = 1;
    rc = driver_work_schedule(sam->work, 0);
    if (rc < 0)
        return rc;
    kinfo("[SURFACE-SAM] keyboard ready, GENI UART2 at 4000000 baud\n");
    return 0;
}

static int surface_remove(device_t *dev) {
    dev->drv_priv = NULL;
    return 0;
}

static int surface_read(device_t *dev, void *buf, size_t count) {
    struct surface_sam *sam = dev->drv_priv;
    struct input_event *events = buf;
    size_t written = 0;
    uint64_t flags = spin_lock_irqsave(&sam->events_lock);
    while (sam->head != sam->tail && count - written >= sizeof(*events)) {
        *events++ = sam->events[sam->tail];
        sam->tail = (sam->tail + 1) % SAM_EVENTS;
        written += sizeof(*events);
    }
    spin_unlock_irqrestore(&sam->events_lock, flags);
    return written;
}

static int surface_ioctl(device_t *dev, unsigned long req, void *buf) {
    (void)dev;
    if (req != INPUT_IOCTL_GET_INFO)
        return -ENOTTY;
    struct input_device_info *info = buf;
    memset(info, 0, sizeof(*info));
    strncpy(info->name, "Surface SAM keyboard", sizeof(info->name) - 1);
    info->id = (struct input_id){.bustype = 0x19, .vendor = 0x045e, .product = 0x006c};
    input_info_bit(info, EV_SYN, SYN_REPORT);
    for (unsigned i = 0; i < ARRAY_SIZE(hid_usage_to_linux); i++)
        if (hid_usage_to_linux[i])
            input_info_bit(info, EV_KEY, hid_usage_to_linux[i]);
    for (unsigned i = 0; i < ARRAY_SIZE(hid_keyboard_modifiers); i++)
        input_info_bit(info, EV_KEY, hid_keyboard_modifiers[i]);
    return 0;
}

static int surface_input_poll(device_t *dev, short events) {
    struct surface_sam *sam = dev->drv_priv;
    uint64_t flags = spin_lock_irqsave(&sam->events_lock);
    int ready = sam->head != sam->tail;
    spin_unlock_irqrestore(&sam->events_lock, flags);
    return ready ? events & POLLIN : 0;
}

static const input_dev_ops_t surface_input_ops = {
    .read = surface_read,
    .ioctl = surface_ioctl,
    .poll = surface_input_poll,
};

static const firmware_device_id_t surface_ids[] = {
    {.id = "a20,romulus13-geni-sam"}, {0},
};

static driver_t surface_sam_driver = {
    .name = "surface-sam-keyboard",
    .bus = &platform_bus,
    .firmware_ids = surface_ids,
    .probe = surface_probe,
    .remove = surface_remove,
    .class_type = DEV_CLASS_INPUT,
    .class_ops = &surface_input_ops,
};
DRIVER_REGISTER(surface_sam_driver);
