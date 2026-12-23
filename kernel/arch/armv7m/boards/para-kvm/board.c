#ifdef CONFIG_BOARD_PARA_KVM

#include "board.h"
#include "board_config.h"
#include "core/arch.h"
#include "core/timer.h"
#include "drivers/core/driver_core.h"
#include "drivers/kvm_leaf.h"
#include "firmware.h"

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

#define NVIC_ISER_BASE       0xE000E100UL
#define NVIC_ICER_BASE       0xE000E180UL

/* AT32F405 CRM / PWC / FLASH registers for 216 MHz PLL + 480 MHz OTGHS HS PHY */
#define CRM_CTRL             MMIO32(AT32F405_CRM_BASE + 0x00UL)
#define CRM_PLLCFG           MMIO32(AT32F405_CRM_BASE + 0x04UL)
#define CRM_CFG              MMIO32(AT32F405_CRM_BASE + 0x08UL)
#define CRM_AHBEN1           MMIO32(AT32F405_CRM_BASE + 0x30UL)
#define CRM_AHBEN2           MMIO32(AT32F405_CRM_BASE + 0x34UL)
#define CRM_APB1EN           MMIO32(AT32F405_CRM_BASE + 0x40UL)
#define CRM_APB2EN           MMIO32(AT32F405_CRM_BASE + 0x44UL)
#define CRM_MISC1            MMIO32(AT32F405_CRM_BASE + 0xA0UL)
#define CRM_MISC2            MMIO32(AT32F405_CRM_BASE + 0xA4UL)

#define PWC_LDOOV            MMIO32(AT32F405_PWC_BASE + 0x10UL)
#define FLASH_PSR            MMIO32(AT32F405_FLASH_CTRL_BASE + 0x00UL)

#define GPIOB_CFGR           MMIO32(AT32F405_GPIOB_BASE + 0x00UL)
#define GPIOB_ODT            MMIO32(AT32F405_GPIOB_BASE + 0x14UL)
#define GPIOB_SCR            MMIO32(AT32F405_GPIOB_BASE + 0x18UL)

#define CAP_LED_PIN          8U /* PB8 D_CAP green status LED */

static uint32_t g_hclk_hz  = 8000000U; /* HICK 8 MHz default */
static uint32_t g_pclk1_hz = 8000000U;
static uint32_t g_pclk2_hz = 8000000U;

/*
 * Program Artery AT32F405KCU7-4 to 216 MHz from external 12.000 MHz Y_12M (HEXT)
 * with automatic fallback to 8 MHz HICK:
 *   FIN     = 12 MHz / PLL_MS(1) = 12 MHz
 *   VCO     = 12 MHz * PLL_NS(72) = 864 MHz
 *   SYSCLK  = 864 MHz / PLL_FR(4) = 216 MHz (APB1 = 108 MHz, APB2 = 216 MHz)
 *   USB48M  = 864 MHz / PLL_FU(18) = 48 MHz + OTGHS internal 480 MHz HS PHY PLL (12 MHz ref)
 */
static void at32f405_clock_init_216mhz(void)
{
    uint32_t timeout;
    int use_hext = 0;

    CRM_APB1EN |= (1U << 28); /* PWCEN */
    PWC_LDOOV = (PWC_LDOOV & ~7U) | 1U; /* LDO 1.3V high-frequency operating mode */

    /* Try 12.000 MHz crystal Y_12M (HEXTON = bit 16, HEXTSTBL = bit 17) */
    CRM_CTRL |= (1U << 16);
    for (timeout = 120000U; timeout && !(CRM_CTRL & (1U << 17)); timeout--)
        ;
    if (CRM_CTRL & (1U << 17)) {
        use_hext = 1;
    } else {
        CRM_CTRL &= ~(1U << 16);
        CRM_CTRL |= (1U << 0); /* HICKEN */
        for (timeout = 120000U; timeout && !(CRM_CTRL & (1U << 1)); timeout--)
            ;
    }

    /* Disable PLL before reprogramming */
    CRM_CTRL &= ~(1U << 24);
    for (timeout = 120000U; timeout && (CRM_CTRL & (1U << 25)); timeout--)
        ;

    /* 6 Flash wait cycles for 216 MHz + Prefetch */
    FLASH_PSR = (FLASH_PSR & ~0x7U) | 6U | (1U << 4);

    /* AHB /1, APB1 /2 (108 MHz), APB2 /1 (216 MHz) */
    CRM_CFG = (CRM_CFG & ~((0xFU << 4) | (0x7U << 10) | (0x7U << 13))) | (4U << 10);

    /* PLL_MS=1, PLL_NS=72 (HEXT 12M) or 108 (HICK 8M), PLL_FR=/4 (2 -> div4), PLLRCS=use_hext */
    uint32_t pll_ns = use_hext ? 72U : 108U;
    CRM_PLLCFG = (1U << 0) | (pll_ns << 6) | (2U << 16) | ((uint32_t)use_hext << 22) | (1U << 31);

    CRM_CTRL |= (1U << 24); /* PLLEN */
    for (timeout = 300000U; timeout && !(CRM_CTRL & (1U << 25)); timeout--)
        ;
    if (!(CRM_CTRL & (1U << 25)))
        return;

    /* Enable auto step-by-step frequency switch (AUTO_STEP_EN = 0x3 << 4 in MISC2) */
    CRM_MISC2 = (CRM_MISC2 & ~(3U << 4)) | (3U << 4);
    CRM_CFG = (CRM_CFG & ~3U) | 2U; /* SCLKSEL = PLL (0b10) */
    for (timeout = 300000U; timeout && ((CRM_CFG & (3U << 2)) != (2U << 2)); timeout--)
        ;
    CRM_MISC2 &= ~(3U << 4);

    if ((CRM_CFG & (3U << 2)) == (2U << 2)) {
        g_hclk_hz  = 216000000U;
        g_pclk1_hz = 108000000U;
        g_pclk2_hz = 216000000U;
    }

    /* Enable GPIOA, GPIOB, OTGHS (480 Mbps HS PHY) and OTGFS1 (12 Mbps FS PHY) clocks */
    CRM_AHBEN1 |= (1U << 0) | (1U << 1) | (1U << 29);
    CRM_AHBEN2 |= (1U << 7);
}

uint32_t para_kvm_hclk_hz(void)  { return g_hclk_hz; }
uint32_t para_kvm_pclk1_hz(void) { return g_pclk1_hz; }
uint32_t para_kvm_pclk2_hz(void) { return g_pclk2_hz; }

void para_kvm_status_led_init(void)
{
    CRM_AHBEN1 |= (1U << 1); /* GPIOB */
    uint32_t s = CAP_LED_PIN * 2U;
    GPIOB_CFGR = (GPIOB_CFGR & ~(3U << s)) | (1U << s);
    para_kvm_status_led_set(1);
}

void para_kvm_status_led_set(int on)
{
    GPIOB_SCR = on ? (1U << CAP_LED_PIN) : (1U << (CAP_LED_PIN + 16U));
}

void para_kvm_status_led_toggle(void)
{
    if (GPIOB_ODT & (1U << CAP_LED_PIN))
        GPIOB_SCR = 1U << (CAP_LED_PIN + 16U);
    else
        GPIOB_SCR = 1U << CAP_LED_PIN;
}

static void para_kvm_irqchip_init(void) {}
static void para_kvm_irqchip_enable(uint32_t irq)
{
    MMIO32(NVIC_ISER_BASE + (irq / 32U) * 4U) = 1UL << (irq % 32U);
}
static void para_kvm_irqchip_disable(uint32_t irq)
{
    MMIO32(NVIC_ICER_BASE + (irq / 32U) * 4U) = 1UL << (irq % 32U);
}
static uint32_t para_kvm_irqchip_ack(void)
{
    uint32_t ipsr;
    __asm__ __volatile__("mrs %0, ipsr" : "=r"(ipsr));
    return ipsr >= 16U ? ipsr - 16U : ipsr;
}
static void para_kvm_irqchip_eoi(uint32_t irq) { (void)irq; }

static const irqchip_ops_t para_kvm_irqchip_ops = {
    .init = para_kvm_irqchip_init,
    .enable_irq = para_kvm_irqchip_enable,
    .disable_irq = para_kvm_irqchip_disable,
    .ack = para_kvm_irqchip_ack,
    .eoi = para_kvm_irqchip_eoi,
};

static uint64_t para_kvm_timer_read_ticks(void) { return timer_get_ticks(); }
static uint64_t para_kvm_timer_ticks_per_sec(void) { return ARCH_TIMER_FREQ; }

static const timer_ops_t para_kvm_timer_ops = {
    .read_ticks = para_kvm_timer_read_ticks,
    .ticks_per_sec = para_kvm_timer_ticks_per_sec,
};

static void para_kvm_early_init(void)
{
    para_kvm_leaf_early_gpio_init();
    at32f405_clock_init_216mhz();
    para_kvm_status_led_init();
}

static void para_kvm_poweroff(void) { firmware_shutdown(); }
static void para_kvm_reboot(void)   { firmware_reboot(); }
static void para_kvm_enumerate_devices(void) {}

static const board_config_t para_kvm_board = {
    .name = "para-kvm",
    .ram_base = PHYS_MEMORY_BASE,
    .ram_end = PHYS_MEMORY_END,
    .irqchip = &para_kvm_irqchip_ops,
    .timer = &para_kvm_timer_ops,
    .early_init = para_kvm_early_init,
    .poweroff = para_kvm_poweroff,
    .reboot = para_kvm_reboot,
    .enumerate_devices = para_kvm_enumerate_devices,
};

const board_config_t *const current_board = &para_kvm_board;

#endif /* CONFIG_BOARD_PARA_KVM */
