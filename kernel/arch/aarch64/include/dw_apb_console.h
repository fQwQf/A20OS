#ifndef _DW_APB_CONSOLE_H
#define _DW_APB_CONSOLE_H
/* DW APB UART, 32-bit accesses, register shift 2. Firmware owns pinmux,
 * clock/reset and the baud divisor; never apply PL011 writes here. */
static inline volatile uint32_t *dw_apb_uart_reg(unsigned index) {
    return (volatile uint32_t *)(uintptr_t)(UART0_BASE + 4U * index);
}
static inline void arch_uart_flush(void) {
    while (!(*dw_apb_uart_reg(5) & 0x40U))
        ;
}
static inline void arch_uart_init(void) {
    arch_uart_flush();
    *dw_apb_uart_reg(3) = 3; /* 8N1, DLAB clear; preserve firmware divisor. */
    *dw_apb_uart_reg(1) = 0;
    *dw_apb_uart_reg(2) = 1; /* FIFO enabled, one-byte RX threshold. */
    *dw_apb_uart_reg(1) = 1; /* Received data/character-timeout interrupt. */
}
static inline void arch_uart_putc(char c) {
    while (!(*dw_apb_uart_reg(5) & 0x20U))
        ;
    *dw_apb_uart_reg(0) = (uint8_t)c;
}
static inline int arch_uart_poll_getc(void) {
    if (!(*dw_apb_uart_reg(5) & 1U))
        return -1;
    return *dw_apb_uart_reg(0) & 0xffU;
}
static inline void arch_uart_ack_irq(void) {
    /* Draining RX deasserts RDA/timeout; read USR for DW busy-detect. */
    (void)*dw_apb_uart_reg(2);
    (void)*dw_apb_uart_reg(31);
}
#endif
