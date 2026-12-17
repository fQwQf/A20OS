#ifndef _PARA_EC_STM32G4_UART_H
#define _PARA_EC_STM32G4_UART_H

#include <stdint.h>

typedef enum stm32g4_uart_port {
    STM32G4_UART_USART1 = 0,
    STM32G4_UART_USART2 = 1,
    STM32G4_UART_PORT_COUNT = 2,
} stm32g4_uart_port_t;

typedef struct stm32g4_uart_info {
    uint32_t clock_hz;
    uint32_t requested_baud;
    uint32_t actual_baud;
    uint32_t divider;
    uint32_t error_count;
} stm32g4_uart_info_t;

int stm32g4_uart_init(stm32g4_uart_port_t port, uint32_t baud, int enable_rx_irq);
void stm32g4_uart_set_rx_irq(stm32g4_uart_port_t port, int enabled);
int stm32g4_uart_send_byte(stm32g4_uart_port_t port, uint8_t byte, uint32_t spin_limit);
int stm32g4_uart_poll_byte(stm32g4_uart_port_t port, uint8_t *out_byte);
int stm32g4_uart_wait_tx_complete(stm32g4_uart_port_t port, uint32_t spin_limit);
const stm32g4_uart_info_t *stm32g4_uart_get_info(stm32g4_uart_port_t port);

#endif /* _PARA_EC_STM32G4_UART_H */
