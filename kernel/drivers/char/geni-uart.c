/* Qualcomm GENI FIFO UART, 8N1 with hardware flow control. */
#include "geni-uart.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/arch.h"
#include "core/timer.h"
#include "drivers/core/driver_hwapi.h"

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

static int quiesce(struct geni_uart *uart) {
    volatile uint8_t *se = uart->se;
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

int geni_uart_stop(struct geni_uart *uart)
{
    if (!uart->owned)
        return 0;
    int rc = quiesce(uart);
    if (!rc)
        uart->owned = false;
    return rc;
}

int geni_uart_claim(struct geni_uart *uart) {
    volatile uint8_t *se = uart->se;
    uint32_t version = readl(uart->qup + 4);
    uint32_t firmware = readl(se + GENI_FW_REVISION);
    uint32_t tx = readl(se + GENI_TX_PARAM);
    uint32_t rx = readl(se + GENI_RX_PARAM);
    unsigned depth_mask = (version >> 16) >= 0x300a ? 0xffU : 0x3fU;
    uart->tx_depth = (tx >> 16) & depth_mask;
    uart->rx_depth = (rx >> 16) & depth_mask;
    klog_event(KLOG_INFO, "SURFACE-SAM", "QUP %#x firmware %#x FIFO TX=%u RX=%u\n",
               version, firmware, uart->tx_depth, uart->rx_depth);
    if (version < 0x20050000U || ((firmware >> 8) & 0xff) != GENI_UART ||
        (readl(se + GENI_IF_DISABLE) & 1U) || ((tx >> 24) & 0x3f) != 32 ||
        uart->tx_depth < 8 || uart->rx_depth < 8)
        return -EOPNOTSUPP;

    uart->owned = 1;
    return quiesce(uart);
}

int geni_uart_start(struct geni_uart *uart, unsigned clock_level) {
    volatile uint8_t *se = uart->se;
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
    writel(clock_level, se + GENI_CLK_SELECT);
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
    writel(uart->rx_depth - 2, se + GENI_RX_RFR);
    writel(GENI_START, se + GENI_S_CMD);
    return wait_reg(se, GENI_STATUS, GENI_S_ACTIVE, GENI_S_ACTIVE, 5);
}

int geni_uart_send(struct geni_uart *uart, const uint8_t *data, size_t len) {
    volatile uint8_t *se = uart->se;
    if (len > uart->tx_depth * 4U)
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

int geni_uart_drain(struct geni_uart *uart, geni_uart_rx_fn receive, void *context) {
    volatile uint8_t *se = uart->se;
    uint32_t irq = readl(se + GENI_S_IRQ);
    uint32_t status = readl(se + GENI_RX_FIFO_STATUS);
    unsigned words = status & GENI_RX_WORDS;
    if (words > uart->rx_depth)
        return -EIO;
    if (irq)
        writel(irq, se + GENI_S_IRQ_CLEAR);
    if (irq & GENI_RX_OVERRUN)
        receive(context, NULL, 0, true);
    int result = 0;
    for (unsigned i = 0; i < words; i++) {
        uint32_t word = readl_relaxed(se + GENI_RX_FIFO);
        unsigned bytes = 4;
        if (i + 1 == words && (status & GENI_RX_LAST)) {
            unsigned valid = (status >> 28) & 7;
            if (valid && valid < 4)
                bytes = valid;
        }
        uint8_t data[4];
        for (unsigned b = 0; b < bytes; b++)
            data[b] = word >> (8 * b);
        int rc = receive(context, data, bytes, false);
        if (rc)
            result = rc;
    }
    return result;
}
