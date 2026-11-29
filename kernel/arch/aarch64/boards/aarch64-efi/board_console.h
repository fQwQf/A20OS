#ifndef A20_AARCH64_EFI_CONSOLE_H
#define A20_AARCH64_EFI_CONSOLE_H

#ifdef CONFIG_MACHINE_SURFACE_LAPTOP_7
/* Surface uses the firmware GOP framebuffer as its console. */
static inline void arch_uart_init(void) {}
static inline void arch_uart_putc(char c) { (void)c; }
static inline int arch_uart_poll_getc(void) { return -1; }
static inline void arch_uart_flush(void) {}
static inline void arch_uart_ack_irq(void) {}
#else
#include "pl011.h"
#endif

#endif
