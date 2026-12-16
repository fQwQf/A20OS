#include "drivers/stm32g4_uart.h"
#include "board.h"
#include "board_config.h"

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

/* STM32G4 RCC offsets (RM0440 Section 7.4) */
#define RCC_AHB2ENR          MMIO32(STM32G4_RCC_BASE + 0x4CUL)
#define RCC_APB1ENR1         MMIO32(STM32G4_RCC_BASE + 0x58UL)
#define RCC_APB2ENR          MMIO32(STM32G4_RCC_BASE + 0x60UL)
#define RCC_AHB2ENR_GPIOAEN  (1U << 0)
#define RCC_APB1ENR1_USART2  (1U << 17)
#define RCC_APB2ENR_USART1   (1U << 14)

/* STM32G4 GPIOA offsets (PA2/PA3 = USART2 AF7, PA9/PA10 = USART1 AF7) */
#define GPIOA_MODER          MMIO32(STM32G4_GPIOA_BASE + 0x00UL)
#define GPIOA_OSPEEDR        MMIO32(STM32G4_GPIOA_BASE + 0x08UL)
#define GPIOA_PUPDR          MMIO32(STM32G4_GPIOA_BASE + 0x0CUL)
#define GPIOA_AFRL           MMIO32(STM32G4_GPIOA_BASE + 0x20UL)
#define GPIOA_AFRH           MMIO32(STM32G4_GPIOA_BASE + 0x24UL)

/* STM32G4 USARTv2 register offsets (RM0440 Section 37.8) */
#define USART_CR1(base)      MMIO32((base) + 0x00UL)
#define USART_CR2(base)      MMIO32((base) + 0x04UL)
#define USART_CR3(base)      MMIO32((base) + 0x08UL)
#define USART_BRR(base)      MMIO32((base) + 0x0CUL)
#define USART_ISR(base)      MMIO32((base) + 0x1CUL)
#define USART_ICR(base)      MMIO32((base) + 0x20UL)
#define USART_RDR(base)      MMIO32((base) + 0x24UL)
#define USART_TDR(base)      MMIO32((base) + 0x28UL)

#define USART_CR1_UE         (1U << 0)
#define USART_CR1_RE         (1U << 2)
#define USART_CR1_TE         (1U << 3)
#define USART_CR1_RXFNEIE    (1U << 5)
#define USART_CR1_FIFOEN     (1U << 29)

#define USART_ISR_PE         (1U << 0)
#define USART_ISR_FE         (1U << 1)
#define USART_ISR_NE         (1U << 2)
#define USART_ISR_ORE        (1U << 3)
#define USART_ISR_RXFNE      (1U << 5)
#define USART_ISR_TC         (1U << 6)
#define USART_ISR_TXFNF      (1U << 7)
#define USART_ERR_MASK       (USART_ISR_PE | USART_ISR_FE | USART_ISR_NE | USART_ISR_ORE)

#define NVIC_ISER_BASE       0xE000E100UL
#define NVIC_ICER_BASE       0xE000E180UL

static stm32g4_uart_info_t g_uart_info[STM32G4_UART_PORT_COUNT];

static uintptr_t uart_base(stm32g4_uart_port_t port) {
    return port == STM32G4_UART_USART1 ? STM32G4_USART1_BASE : STM32G4_USART2_BASE;
}

static uint32_t uart_irqn(stm32g4_uart_port_t port) {
    return port == STM32G4_UART_USART1 ? ARMV7M_CONSOLE_UART_IRQ : PARA_EC_CLUSTER_UART_IRQ;
}

static void gpio_set_af7_pin(uint32_t pin) {
    uint32_t shift2 = pin * 2U;
    GPIOA_MODER = (GPIOA_MODER & ~(3U << shift2)) | (2U << shift2);
    GPIOA_OSPEEDR = (GPIOA_OSPEEDR & ~(3U << shift2)) | (3U << shift2);
    GPIOA_PUPDR = (GPIOA_PUPDR & ~(3U << shift2)) | (1U << shift2);
    if (pin < 8U) {
        uint32_t afs = pin * 4U;
        GPIOA_AFRL = (GPIOA_AFRL & ~(0xFU << afs)) | (7U << afs);
    } else {
        uint32_t afs = (pin - 8U) * 4U;
        GPIOA_AFRH = (GPIOA_AFRH & ~(0xFU << afs)) | (7U << afs);
    }
}

void stm32g4_uart_set_rx_irq(stm32g4_uart_port_t port, int enabled) {
    if ((unsigned)port >= STM32G4_UART_PORT_COUNT)
        return;
    uintptr_t base = uart_base(port);
    uint32_t irq = uart_irqn(port);
    if (enabled) {
        USART_CR1(base) |= USART_CR1_RXFNEIE;
        MMIO32(NVIC_ISER_BASE + (irq / 32U) * 4U) = 1UL << (irq % 32U);
    } else {
        USART_CR1(base) &= ~USART_CR1_RXFNEIE;
        MMIO32(NVIC_ICER_BASE + (irq / 32U) * 4U) = 1UL << (irq % 32U);
    }
}

int stm32g4_uart_init(stm32g4_uart_port_t port, uint32_t baud, int enable_rx_irq) {
    if ((unsigned)port >= STM32G4_UART_PORT_COUNT || baud == 0U)
        return -1;

    RCC_AHB2ENR |= RCC_AHB2ENR_GPIOAEN;
    uint32_t clk_hz;
    if (port == STM32G4_UART_USART1) {
        RCC_APB2ENR |= RCC_APB2ENR_USART1;
        gpio_set_af7_pin(9U);
        gpio_set_af7_pin(10U);
        clk_hz = para_ec_pclk2_hz();
    } else {
        RCC_APB1ENR1 |= RCC_APB1ENR1_USART2;
        gpio_set_af7_pin(2U);
        gpio_set_af7_pin(3U);
        clk_hz = para_ec_pclk1_hz();
    }

    uintptr_t base = uart_base(port);
    USART_CR1(base) = 0U;
    USART_CR2(base) = 0U;
    USART_CR3(base) = 0U;

    uint32_t div = (clk_hz + baud / 2U) / baud;
    if (div < 16U)
        div = 16U;
    USART_BRR(base) = div;
    USART_ICR(base) = USART_ERR_MASK;

    g_uart_info[port].clock_hz = clk_hz;
    g_uart_info[port].requested_baud = baud;
    g_uart_info[port].divider = div;
    g_uart_info[port].actual_baud = clk_hz / div;
    g_uart_info[port].error_count = 0U;

    USART_CR1(base) = USART_CR1_FIFOEN | USART_CR1_TE | USART_CR1_RE | USART_CR1_UE;
    stm32g4_uart_set_rx_irq(port, enable_rx_irq);
    return 0;
}

int stm32g4_uart_send_byte(stm32g4_uart_port_t port, uint8_t byte, uint32_t spin_limit) {
    if ((unsigned)port >= STM32G4_UART_PORT_COUNT)
        return -1;
    uintptr_t base = uart_base(port);
    for (uint32_t i = 0; i < spin_limit; i++) {
        if (USART_ISR(base) & USART_ISR_TXFNF) {
            USART_TDR(base) = (uint32_t)byte;
            return 0;
        }
    }
    g_uart_info[port].error_count++;
    return -1;
}

int stm32g4_uart_poll_byte(stm32g4_uart_port_t port, uint8_t *out_byte) {
    if ((unsigned)port >= STM32G4_UART_PORT_COUNT || !out_byte)
        return -1;
    uintptr_t base = uart_base(port);
    uint32_t isr = USART_ISR(base);
    if (isr & USART_ERR_MASK) {
        USART_ICR(base) = isr & USART_ERR_MASK;
        g_uart_info[port].error_count++;
        if (!(isr & USART_ISR_RXFNE))
            return -1;
    }
    if (isr & USART_ISR_RXFNE) {
        *out_byte = (uint8_t)(USART_RDR(base) & 0xFFU);
        return 1;
    }
    return 0;
}

int stm32g4_uart_wait_tx_complete(stm32g4_uart_port_t port, uint32_t spin_limit) {
    if ((unsigned)port >= STM32G4_UART_PORT_COUNT)
        return -1;
    uintptr_t base = uart_base(port);
    for (uint32_t i = 0; i < spin_limit; i++) {
        if (USART_ISR(base) & USART_ISR_TC)
            return 0;
    }
    return -1;
}

const stm32g4_uart_info_t *stm32g4_uart_get_info(stm32g4_uart_port_t port) {
    if ((unsigned)port >= STM32G4_UART_PORT_COUNT)
        return &g_uart_info[0];
    return &g_uart_info[port];
}
