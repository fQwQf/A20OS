#ifdef CONFIG_BOARD_PARA_EC

#include "board.h"
#include "board_config.h"
#include "core/arch.h"
#include "core/timer.h"
#include "drivers/core/driver_core.h"
#include "drivers/ec_control.h"
#include "firmware.h"

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

#define NVIC_ISER_BASE       0xE000E100UL
#define NVIC_ICER_BASE       0xE000E180UL

/* STM32G4 RCC / PWR / FLASH registers for 170 MHz Boost Mode PLL (RM0440 §6.1.5, §7.4) */
#define RCC_CR               MMIO32(STM32G4_RCC_BASE + 0x00UL)
#define RCC_CFGR             MMIO32(STM32G4_RCC_BASE + 0x08UL)
#define RCC_PLLCFGR          MMIO32(STM32G4_RCC_BASE + 0x0CUL)
#define RCC_AHB2ENR          MMIO32(STM32G4_RCC_BASE + 0x4CUL)
#define RCC_APB1ENR1         MMIO32(STM32G4_RCC_BASE + 0x58UL)

#define PWR_CR1              MMIO32(STM32G4_PWR_BASE + 0x00UL)
#define PWR_CR5              MMIO32(STM32G4_PWR_BASE + 0x80UL)
#define FLASH_ACR            MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x00UL)

#define GPIOB_MODER          MMIO32(STM32G4_GPIOB_BASE + 0x00UL)
#define GPIOB_ODR            MMIO32(STM32G4_GPIOB_BASE + 0x14UL)
#define GPIOB_BSRR           MMIO32(STM32G4_GPIOB_BASE + 0x18UL)

#define STATUS_LED_PIN       8U /* PB8 EC heartbeat LED */

static uint32_t g_sysclk_hz = 16000000U; /* HSI16 reset default */

/*
 * Program STM32G431GBU6 to 170 MHz from internal 16 MHz HSI16:
 *   VCO_in  = HSI16 / PLLM(4) = 4 MHz
 *   VCO_out = 4 MHz * PLLN(85) = 340 MHz
 *   SYSCLK  = VCO_out / PLLR(2) = 170 MHz (Range 1 Boost mode, 4 Flash wait states)
 */
static void stm32g4_clock_init_170mhz(void) {
    uint32_t timeout;

    RCC_APB1ENR1 |= (1U << 28); /* PWREN */
    /* Range 1 normal VOS = 0b01, then enable Range 1 Boost (R1MODE = 0) */
    PWR_CR1 = (PWR_CR1 & ~(3U << 9)) | (1U << 9);
    PWR_CR5 &= ~(1U << 8);

    RCC_CR |= (1U << 8); /* HSION */
    for (timeout = 200000U; timeout && !(RCC_CR & (1U << 10)); timeout--)
        ;
    if (!(RCC_CR & (1U << 10)))
        return;

    /* Disable PLL before reconfiguring */
    RCC_CR &= ~(1U << 24);
    for (timeout = 200000U; timeout && (RCC_CR & (1U << 25)); timeout--)
        ;

    /* 4 Wait states + Prefetch + ICache + DCache */
    FLASH_ACR = (FLASH_ACR & ~0xFU) | 4U | (1U << 8) | (1U << 9) | (1U << 10);

    /* AHB /2 intermediate step recommended by RM0440 §6.1.5 before switching >150 MHz */
    RCC_CFGR = (RCC_CFGR & ~(0xFU << 4)) | (8U << 4);

    /* PLLSRC = HSI16 (2), PLLM = 4 -> (3 << 4), PLLN = 85 -> (85 << 8), PLLREN = 1, PLLR = /2 (0) */
    RCC_PLLCFGR = 2U | (3U << 4) | (85U << 8) | (1U << 24);

    RCC_CR |= (1U << 24);
    for (timeout = 500000U; timeout && !(RCC_CR & (1U << 25)); timeout--)
        ;
    if (!(RCC_CR & (1U << 25))) {
        RCC_CFGR &= ~(0xFU << 4);
        return;
    }

    /* Switch SYSCLK to PLL (SW = 0b11, SWS = 0b11 << 2) */
    RCC_CFGR = (RCC_CFGR & ~3U) | 3U;
    for (timeout = 500000U; timeout && ((RCC_CFGR & (3U << 2)) != (3U << 2)); timeout--)
        ;
    if ((RCC_CFGR & (3U << 2)) != (3U << 2))
        return;

    /* Hold HCLK = 85 MHz for >1 us, then step HPRE to /1 (170 MHz full speed) */
    for (volatile uint32_t d = 0; d < 256U; d++)
        ;
    RCC_CFGR &= ~(0xFU << 4);
    g_sysclk_hz = 170000000U;
}

uint32_t para_ec_hclk_hz(void) { return g_sysclk_hz; }
uint32_t para_ec_pclk1_hz(void) { return g_sysclk_hz; }
uint32_t para_ec_pclk2_hz(void) { return g_sysclk_hz; }

void para_ec_status_led_init(void) {
    RCC_AHB2ENR |= (1U << 1); /* GPIOBEN */
    uint32_t s = STATUS_LED_PIN * 2U;
    GPIOB_MODER = (GPIOB_MODER & ~(3U << s)) | (1U << s);
    para_ec_status_led_set(1);
}

void para_ec_status_led_set(int on) {
    GPIOB_BSRR = on ? (1U << STATUS_LED_PIN) : (1U << (STATUS_LED_PIN + 16U));
}

void para_ec_status_led_toggle(void) {
    if (GPIOB_ODR & (1U << STATUS_LED_PIN))
        GPIOB_BSRR = 1U << (STATUS_LED_PIN + 16U);
    else
        GPIOB_BSRR = 1U << STATUS_LED_PIN;
}

static void para_ec_irqchip_init(void) {}
static void para_ec_irqchip_enable(uint32_t irq) {
    MMIO32(NVIC_ISER_BASE + (irq / 32U) * 4U) = 1UL << (irq % 32U);
}
static void para_ec_irqchip_disable(uint32_t irq) {
    MMIO32(NVIC_ICER_BASE + (irq / 32U) * 4U) = 1UL << (irq % 32U);
}
static uint32_t para_ec_irqchip_ack(void) {
    uint32_t ipsr;
    __asm__ __volatile__("mrs %0, ipsr" : "=r"(ipsr));
    return ipsr >= 16U ? ipsr - 16U : ipsr;
}
static void para_ec_irqchip_eoi(uint32_t irq) { (void)irq; }

static const irqchip_ops_t para_ec_irqchip_ops = {
    .init = para_ec_irqchip_init,
    .enable_irq = para_ec_irqchip_enable,
    .disable_irq = para_ec_irqchip_disable,
    .ack = para_ec_irqchip_ack,
    .eoi = para_ec_irqchip_eoi,
};

static uint64_t para_ec_timer_read_ticks(void) { return timer_get_ticks(); }
static uint64_t para_ec_timer_ticks_per_sec(void) { return ARCH_TIMER_FREQ; }

static const timer_ops_t para_ec_timer_ops = {
    .read_ticks = para_ec_timer_read_ticks,
    .ticks_per_sec = para_ec_timer_ticks_per_sec,
};

static void para_ec_early_init(void) {
    para_ec_control_early_gpio_init();
    stm32g4_clock_init_170mhz();
    para_ec_status_led_init();
}

static void para_ec_poweroff(void) { firmware_shutdown(); }
static void para_ec_reboot(void) { firmware_reboot(); }
static void para_ec_enumerate_devices(void) {}

static const board_config_t para_ec_board = {
    .name = "para-ec",
    .ram_base = PHYS_MEMORY_BASE,
    .ram_end = PHYS_MEMORY_END,
    .irqchip = &para_ec_irqchip_ops,
    .timer = &para_ec_timer_ops,
    .early_init = para_ec_early_init,
    .poweroff = para_ec_poweroff,
    .reboot = para_ec_reboot,
    .enumerate_devices = para_ec_enumerate_devices,
};

const board_config_t *const current_board = &para_ec_board;

#endif /* CONFIG_BOARD_PARA_EC */
