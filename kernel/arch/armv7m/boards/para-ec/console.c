#ifdef CONFIG_BOARD_PARA_EC

#include "console.h"
#include "core/types.h"
#include "drivers/stm32g4_uart.h"
#include "platform.h"

#define PARA_EC_CONSOLE_BAUD 115200U

void arch_uart_init(void) {
    (void)stm32g4_uart_init(STM32G4_UART_USART1, PARA_EC_CONSOLE_BAUD, 1);
}

void arch_uart_putc(char c) {
    if (c == '\n')
        arch_uart_putc('\r');
    (void)stm32g4_uart_send_byte(STM32G4_UART_USART1, (uint8_t)c, 200000U);
}

int arch_uart_poll_getc(void) {
    uint8_t byte = 0;
    return stm32g4_uart_poll_byte(STM32G4_UART_USART1, &byte) > 0 ? (int)byte : -1;
}

void arch_uart_flush(void) {
    (void)stm32g4_uart_wait_tx_complete(STM32G4_UART_USART1, 200000U);
}

void arch_uart_ack_irq(void) {}

uint32_t arch_uart_clock_hz(void) {
    return stm32g4_uart_get_info(STM32G4_UART_USART1)->clock_hz;
}
uint32_t arch_uart_baud_rate(void) {
    return stm32g4_uart_get_info(STM32G4_UART_USART1)->requested_baud;
}
uint32_t arch_uart_actual_baud_rate(void) {
    return stm32g4_uart_get_info(STM32G4_UART_USART1)->actual_baud;
}
uint32_t arch_uart_divider(void) {
    return stm32g4_uart_get_info(STM32G4_UART_USART1)->divider;
}
uint32_t arch_uart_error_count(void) {
    return stm32g4_uart_get_info(STM32G4_UART_USART1)->error_count;
}

#endif /* CONFIG_BOARD_PARA_EC */
