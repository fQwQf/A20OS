#ifdef CONFIG_BOARD_PARA_KVM

#include "console.h"
#include "core/types.h"
#include "drivers/at32f405_io.h"
#include "platform.h"

#define PARA_KVM_CONSOLE_BAUD 115200U

void arch_uart_init(void)
{
    (void)at32f405_uart_init(AT32F405_UART_CONSOLE1, PARA_KVM_CONSOLE_BAUD, 1);
}

void arch_uart_putc(char c)
{
    if (c == '\n')
        arch_uart_putc('\r');
    (void)at32f405_uart_send_byte(AT32F405_UART_CONSOLE1, (uint8_t)c, 200000U);
}

int arch_uart_poll_getc(void)
{
    uint8_t byte = 0;
    return at32f405_uart_poll_byte(AT32F405_UART_CONSOLE1, &byte) > 0 ? (int)byte : -1;
}

void arch_uart_flush(void)
{
    (void)at32f405_uart_wait_tx_complete(AT32F405_UART_CONSOLE1, 200000U);
}

void arch_uart_ack_irq(void) {}

uint32_t arch_uart_clock_hz(void)
{
    return at32f405_uart_get_info(AT32F405_UART_CONSOLE1)->clock_hz;
}
uint32_t arch_uart_baud_rate(void)
{
    return at32f405_uart_get_info(AT32F405_UART_CONSOLE1)->requested_baud;
}
uint32_t arch_uart_actual_baud_rate(void)
{
    return at32f405_uart_get_info(AT32F405_UART_CONSOLE1)->actual_baud;
}
uint32_t arch_uart_divider(void)
{
    return at32f405_uart_get_info(AT32F405_UART_CONSOLE1)->divider;
}
uint32_t arch_uart_error_count(void)
{
    return at32f405_uart_get_info(AT32F405_UART_CONSOLE1)->error_count;
}

#endif /* CONFIG_BOARD_PARA_KVM */
