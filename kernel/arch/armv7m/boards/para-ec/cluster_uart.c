#include "board.h"
#include "core/arch.h"
#include "drivers/stm32g4_uart.h"
#include "mcu/leaf.h"

#define CLUSTER_RX_RING_BYTES 512U

static uint8_t g_cluster_rx[CLUSTER_RX_RING_BYTES];
static volatile uint32_t g_rx_head;
static volatile uint32_t g_rx_tail;
static volatile uint32_t g_rx_drops;

static int para_ec_cluster_send(void *ctx, uint8_t byte) {
    (void)ctx;
    return stm32g4_uart_send_byte(STM32G4_UART_USART2, byte, 150000U);
}

static int para_ec_cluster_recv(void *ctx) {
    (void)ctx;
    uint32_t flags = arch_irq_save();
    int val = -1;
    if (g_rx_tail != g_rx_head) {
        val = g_cluster_rx[g_rx_tail];
        g_rx_tail = (g_rx_tail + 1U) % CLUSTER_RX_RING_BYTES;
    }
    arch_irq_restore(flags);
    return val;
}

int para_ec_cluster_uart_init(void) {
    g_rx_head = 0U;
    g_rx_tail = 0U;
    g_rx_drops = 0U;
    if (stm32g4_uart_init(STM32G4_UART_USART2, 115200U, 1) != 0)
        return -1;
    if (a20_mcu_leaf_set_io(para_ec_cluster_send, para_ec_cluster_recv, NULL) != 0) {
        stm32g4_uart_set_rx_irq(STM32G4_UART_USART2, 0);
        return -1;
    }
    return 0;
}

void para_ec_cluster_uart_irq(void) {
    uint8_t byte;
    int r;
    while ((r = stm32g4_uart_poll_byte(STM32G4_UART_USART2, &byte)) != 0) {
        if (r < 0) {
            g_rx_drops++;
            continue;
        }
        uint32_t next = (g_rx_head + 1U) % CLUSTER_RX_RING_BYTES;
        if (next == g_rx_tail) {
            g_rx_drops++;
        } else {
            g_cluster_rx[g_rx_head] = byte;
            g_rx_head = next;
        }
    }
}

uint32_t para_ec_cluster_uart_rx_drops(void) {
    return g_rx_drops;
}
