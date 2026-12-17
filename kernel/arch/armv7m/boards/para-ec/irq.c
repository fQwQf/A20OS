#ifdef CONFIG_BOARD_PARA_EC

#include "arch/platform_hooks.h"
#include "board.h"
#include "board_config.h"
#include "console.h"
#include "drivers/char/uart.h"

uint32_t armv7m_platform_core_clock_hz(void) {
    return para_ec_hclk_hz();
}

void armv7m_platform_systick(uint64_t ticks) {
    if ((ticks % 500U) == 0U)
        para_ec_status_led_toggle();
}

void armv7m_platform_irq_dispatch(uint32_t irq) {
    int c;
    switch (irq) {
    case ARMV7M_CONSOLE_UART_IRQ:
        while ((c = arch_uart_poll_getc()) >= 0)
            uart_receive_char((char)c);
        arch_uart_ack_irq();
        break;
    case PARA_EC_CLUSTER_UART_IRQ:
        para_ec_cluster_uart_irq();
        break;
    default:
        break;
    }
}

void armv7m_platform_fault_notify(void) {
    para_ec_status_led_set(1);
}

#endif /* CONFIG_BOARD_PARA_EC */
