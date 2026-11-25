#ifndef A20_SURFACE_LAPTOP_7_CONSOLE_H
#define A20_SURFACE_LAPTOP_7_CONSOLE_H

/* GENI UART2 is the Surface Aggregator transport. The boot console is GOP. */
static inline void arch_uart_init(void) {}
static inline void arch_uart_putc(char c) { (void)c; }
static inline int arch_uart_poll_getc(void) { return -1; }
static inline void arch_uart_flush(void) {}
static inline void arch_uart_ack_irq(void) {}

#endif
