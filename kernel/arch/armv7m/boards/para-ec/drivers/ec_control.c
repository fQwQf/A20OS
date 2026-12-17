#include "drivers/ec_control.h"
#include "board.h"
#include "board_config.h"
#include "core/stdio.h"
#include "ipc/ipc.h"
#include "mcu/leaf.h"

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

/* RCC clocks */
#define RCC_AHB2ENR          MMIO32(STM32G4_RCC_BASE + 0x4CUL)
#define RCC_APB2ENR          MMIO32(STM32G4_RCC_BASE + 0x60UL)
#define RCC_AHB2ENR_GPIOAEN  (1U << 0)
#define RCC_AHB2ENR_GPIOBEN  (1U << 1)
#define RCC_APB2ENR_TIM1EN   (1U << 11)

/* GPIO register helpers */
#define GPIO_MODER(base)     MMIO32((base) + 0x00UL)
#define GPIO_PUPDR(base)     MMIO32((base) + 0x0CUL)
#define GPIO_IDR(base)       MMIO32((base) + 0x10UL)
#define GPIO_ODR(base)       MMIO32((base) + 0x14UL)
#define GPIO_BSRR(base)      MMIO32((base) + 0x18UL)
#define GPIO_AFRH(base)      MMIO32((base) + 0x24UL)

/* TIM1 25 kHz PWM registers for P15 dual blowers (PA8 = CH1, PA11 = CH4) */
#define TIM1_CR1             MMIO32(STM32G4_TIM1_BASE + 0x00UL)
#define TIM1_CCMR1           MMIO32(STM32G4_TIM1_BASE + 0x18UL)
#define TIM1_CCMR2           MMIO32(STM32G4_TIM1_BASE + 0x1CUL)
#define TIM1_CCER            MMIO32(STM32G4_TIM1_BASE + 0x20UL)
#define TIM1_PSC             MMIO32(STM32G4_TIM1_BASE + 0x28UL)
#define TIM1_ARR             MMIO32(STM32G4_TIM1_BASE + 0x2CUL)
#define TIM1_CCR1            MMIO32(STM32G4_TIM1_BASE + 0x34UL)
#define TIM1_CCR4            MMIO32(STM32G4_TIM1_BASE + 0x40UL)
#define TIM1_BDTR            MMIO32(STM32G4_TIM1_BASE + 0x44UL)
#define TIM1_EGR             MMIO32(STM32G4_TIM1_BASE + 0x14UL)

/*
 * Pin assignments on UFQFPN-28 4x4 mm STM32G431GBU6 (DS12589 Table 12,
 * shared across Para_A14_Perimeter_Host_4L & Para_P15_Perimeter_Host_6L):
 *   PA0  (Pin 5,  IN, PU)  : SW_PWRON_N (active-low power / 30s presence confirm button)
 *   PA1  (Pin 6,  IN, PU)  : PG_SOC_ALL (active-high composite rail power-good)
 *   PA2  (Pin 7,  AF7)     : USART2_TX (A20OS SLIP cluster Leaf TX -> Host SoC)
 *   PA3  (Pin 8,  AF7)     : USART2_RX (A20OS SLIP cluster Leaf RX <- Host SoC)
 *   PA4..PA6 (Pin 9..11)   : Keyboard chord sense lines (Fn, R, U active-low)
 *   PB0  (Pin 13, IN, PU)  : SKU_STRAP (0 = A14 Book Lite RK3588 VC 18W, 1 = P15 Book CD8180 35W)
 *   PA8  (Pin 16, AF6)     : TIM1_CH1 25 kHz 4-wire left blower PWM (P15)
 *   PA9/PA10 (Pin 17/18)   : USART1 debug console TX/RX
 *   PA11 (Pin 19, AF11)    : TIM1_CH4 25 kHz 4-wire right blower PWM (P15)
 *   PA12 (Pin 20, IN, PU)  : HALL_LID_OPEN_N (AH1806-W-7 Hall sensor: 1=open, 0=closed)
 *   PB3  (Pin 24, OUT, PP) : EN_3V3_5V_SYS
 *   PB4  (Pin 25, OUT, PP) : EN_VDD_SOC
 *   PB5  (Pin 26, OUT, PP) : PMIC_PWRON_PULSE
 *   PB6  (Pin 27, OUT, PP) : HOST_SYSRST_N (active-low reset release)
 *   PB7  (Pin 28, IN, PU)  : AC_OK_BQ25798 (active-high VBUS/UPS good)
 */
#define PINA_SW_PWRON_N      0U
#define PINA_PG_SOC_ALL      1U
#define PINA_KBD_FN          4U
#define PINA_KBD_R           5U
#define PINA_KBD_U           6U
#define PINA_HALL_LID        12U

#define PINB_SKU_STRAP       0U
#define PINB_EN_SYS_RAILS    3U
#define PINB_EN_VDD_SOC      4U
#define PINB_PMIC_PWRON      5U
#define PINB_HOST_SYSRST_N   6U
#define PINB_AC_OK           7U

#define PWM_PERIOD_TICKS     6800U /* 170 MHz / 6800 = 25.00 kHz ultrasonic fan PWM */

static para_ec_telemetry_t g_ec;
static uint64_t g_seq_step_ms;
static uint8_t g_seq_stage;
static uint8_t g_pwron_debounce;

static void gpio_cfg_input_pu(uintptr_t port, uint32_t pin) {
    uint32_t s = pin * 2U;
    GPIO_MODER(port) &= ~(3U << s);
    GPIO_PUPDR(port) = (GPIO_PUPDR(port) & ~(3U << s)) | (1U << s);
}

static void gpio_cfg_output(uintptr_t port, uint32_t pin, int initial_high) {
    uint32_t s = pin * 2U;
    if (initial_high)
        GPIO_BSRR(port) = 1U << pin;
    else
        GPIO_BSRR(port) = 1U << (pin + 16U);
    GPIO_MODER(port) = (GPIO_MODER(port) & ~(3U << s)) | (1U << s);
}

static void pwm_fan_set_pct(uint8_t pct) {
    if (pct > 100U)
        pct = 100U;
    g_ec.fan_duty_pct = pct;
    if (g_ec.sku != PARA_EC_SKU_BOOK_P15_FAN)
        return;
    uint32_t ccr = ((uint32_t)pct * PWM_PERIOD_TICKS) / 100U;
    TIM1_CCR1 = ccr;
    TIM1_CCR4 = ccr;
}

static void pwm_fan_hw_init(void) {
    RCC_APB2ENR |= RCC_APB2ENR_TIM1EN;
    /* PA8 -> AF6 (TIM1_CH1), PA11 -> AF11 (TIM1_CH4) */
    GPIO_MODER(STM32G4_GPIOA_BASE) =
        (GPIO_MODER(STM32G4_GPIOA_BASE) & ~((3U << 16) | (3U << 22))) |
        (2U << 16) | (2U << 22);
    GPIO_AFRH(STM32G4_GPIOA_BASE) =
        (GPIO_AFRH(STM32G4_GPIOA_BASE) & ~((0xFU << 0) | (0xFU << 12))) |
        (6U << 0) | (11U << 12);

    TIM1_CR1 = 0U;
    TIM1_PSC = 0U;
    TIM1_ARR = PWM_PERIOD_TICKS - 1U;
    TIM1_CCR1 = 0U;
    TIM1_CCR4 = 0U;
    /* PWM mode 1 (OCxM = 0b110) + preload enable */
    TIM1_CCMR1 = (6U << 4) | (1U << 3);
    TIM1_CCMR2 = (6U << 12) | (1U << 11);
    TIM1_CCER = (1U << 0) | (1U << 12);
    TIM1_BDTR = (1U << 15); /* MOE = 1 */
    TIM1_EGR = 1U;          /* UG = 1 */
    TIM1_CR1 = (1U << 7) | (1U << 0);
}

void para_ec_control_early_gpio_init(void) {
    RCC_AHB2ENR |= RCC_AHB2ENR_GPIOAEN | RCC_AHB2ENR_GPIOBEN;

    /* Hold host reset asserted low & power rails off at cold power-on */
    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_EN_SYS_RAILS, 0);
    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_EN_VDD_SOC, 0);
    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_PMIC_PWRON, 0);
    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_HOST_SYSRST_N, 0);

    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_SKU_STRAP);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_AC_OK);

    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_SW_PWRON_N);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_PG_SOC_ALL);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_KBD_FN);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_KBD_R);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_KBD_U);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_HALL_LID);
}

void para_ec_control_init(void) {
    uint32_t idrb = GPIO_IDR(STM32G4_GPIOB_BASE);
    uint32_t idra = GPIO_IDR(STM32G4_GPIOA_BASE);

    g_ec.sku = (idrb & (1U << PINB_SKU_STRAP)) ? PARA_EC_SKU_BOOK_P15_FAN
                                               : PARA_EC_SKU_LITE_A14_VC;
    g_ec.power_state = PARA_EC_PWR_S5_TO_S0_SEQ;
    g_ec.lid_open = (idra & (1U << PINA_HALL_LID)) ? 1U : 0U;
    g_ec.ac_present = (idrb & (1U << PINB_AC_OK)) ? 1U : 0U;
    g_ec.soc_temp_mc = 36000;
    g_ec.skin_temp_mc = 31500;
    g_ec.pl1_budget_mw = (g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN) ? 35000U : 18000U;

    /* Latch cold-boot rescue chord: Fn (PA4 low) + R (PA5 low) or U (PA6 low) */
    if ((idra & (1U << PINA_KBD_FN)) == 0U) {
        if ((idra & (1U << PINA_KBD_R)) == 0U)
            g_ec.boot_latch = PARA_EC_BOOT_RESCUE_A20OS;
        else if ((idra & (1U << PINA_KBD_U)) == 0U)
            g_ec.boot_latch = PARA_EC_BOOT_UMS_EXPOSE;
    }

    if (g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN)
        pwm_fan_hw_init();

    g_seq_stage = 0U;
    g_seq_step_ms = 0U;
    printf("[PARA-EC] SKU=%s PL1=%u mW lid=%u ac=%u boot_latch=%u\n",
           g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN ? "P15-CD8180-35W" : "A14-RK3588-18W",
           (unsigned)g_ec.pl1_budget_mw, g_ec.lid_open, g_ec.ac_present,
           g_ec.boot_latch);
}

static void step_power_sequencer(uint64_t now_ms, uint32_t idra) {
    if (g_ec.power_state != PARA_EC_PWR_S5_TO_S0_SEQ)
        return;

    switch (g_seq_stage) {
    case 0U:
        /* Stage 0: Enable 3V3_SYS & 5V_SYS, wait 15 ms stabilization */
        GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << PINB_EN_SYS_RAILS;
        g_seq_step_ms = now_ms;
        g_seq_stage = 1U;
        break;
    case 1U:
        if (now_ms - g_seq_step_ms >= 15U) {
            GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << PINB_EN_VDD_SOC;
            g_seq_step_ms = now_ms;
            g_seq_stage = 2U;
        }
        break;
    case 2U:
        /* Wait for composite SoC rail PG on PA1 (up to 150 ms timeout) */
        if (idra & (1U << PINA_PG_SOC_ALL)) {
            GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << PINB_PMIC_PWRON;
            g_seq_step_ms = now_ms;
            g_seq_stage = 3U;
        } else if (now_ms - g_seq_step_ms >= 150U) {
            g_ec.power_state = PARA_EC_PWR_RAIL_FAULT;
            GPIO_BSRR(STM32G4_GPIOB_BASE) = (1U << (PINB_EN_VDD_SOC + 16U)) |
                                            (1U << (PINB_EN_SYS_RAILS + 16U));
        }
        break;
    case 3U:
        if (now_ms - g_seq_step_ms >= 20U) {
            GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << PINB_HOST_SYSRST_N;
            g_ec.power_state = PARA_EC_PWR_S0_ACTIVE;
            g_seq_stage = 4U;
        }
        break;
    default:
        break;
    }
}

static void step_thermal_policy(void) {
    /* Emergency silicon junction cutoff at 98.0 C */
    if (g_ec.soc_temp_mc >= 98000) {
        GPIO_BSRR(STM32G4_GPIOB_BASE) = (1U << (PINB_HOST_SYSRST_N + 16U)) |
                                        (1U << (PINB_EN_VDD_SOC + 16U));
        g_ec.power_state = PARA_EC_PWR_THERMAL_TRIP;
        pwm_fan_set_pct(100U);
        return;
    }

    if (g_ec.sku == PARA_EC_SKU_LITE_A14_VC) {
        /* A14 Para Book Lite (RK3588 Fanless VC): 43.0 C chassis skin-temp PL1 governor (8..18 W) */
        if (g_ec.skin_temp_mc <= 39000) {
            g_ec.pl1_budget_mw = 18000U;
        } else if (g_ec.skin_temp_mc >= 44000) {
            g_ec.pl1_budget_mw = 8000U;
        } else {
            uint32_t over_mc = (uint32_t)(g_ec.skin_temp_mc - 39000);
            g_ec.pl1_budget_mw = 18000U - (over_mc * 2U); /* 2 W per 1.0 C above 39.0 C */
        }
    } else if (!g_ec.fan_manual_override) {
        /* P15 Para Book (CIX P1 CD8180 35W Dual-Blower): 0% < 48 C, linear 25..100% across 48..82 C */
        if (g_ec.soc_temp_mc < 48000) {
            pwm_fan_set_pct(0U);
        } else if (g_ec.soc_temp_mc >= 82000) {
            pwm_fan_set_pct(100U);
        } else {
            uint32_t span = (uint32_t)(g_ec.soc_temp_mc - 48000);
            uint32_t duty = 25U + (span * 75U) / 34000U;
            pwm_fan_set_pct((uint8_t)duty);
        }
    }
}

void para_ec_control_service_5ms(uint64_t now_ms) {
    uint32_t idrb = GPIO_IDR(STM32G4_GPIOB_BASE);
    uint32_t idra = GPIO_IDR(STM32G4_GPIOA_BASE);

    g_ec.lid_open = (idra & (1U << PINA_HALL_LID)) ? 1U : 0U;
    g_ec.ac_present = (idrb & (1U << PINB_AC_OK)) ? 1U : 0U;
    g_ec.matrix_scans++;

    /* Debounce SW_PWRON_N (PA0) physical-presence confirmation for ParaInstaller */
    if ((idra & (1U << PINA_SW_PWRON_N)) == 0U) {
        if (g_pwron_debounce < 8U) {
            g_pwron_debounce++;
            if (g_pwron_debounce == 8U) { /* 40 ms clean press */
                g_ec.presence_confirmed = 1U;
                g_ec.presence_counter++;
            }
        }
    } else {
        g_pwron_debounce = 0U;
    }

    /* Update live Fn+R / Fn+U rescue chord during S5 -> S0 window */
    if (g_ec.power_state != PARA_EC_PWR_S0_ACTIVE && (idra & (1U << PINA_KBD_FN)) == 0U) {
        if ((idra & (1U << PINA_KBD_R)) == 0U)
            g_ec.boot_latch = PARA_EC_BOOT_RESCUE_A20OS;
        else if ((idra & (1U << PINA_KBD_U)) == 0U)
            g_ec.boot_latch = PARA_EC_BOOT_UMS_EXPOSE;
    }

    step_power_sequencer(now_ms, idra);
    if ((g_ec.matrix_scans % 20U) == 0U) /* 100 ms thermal loop */
        step_thermal_policy();
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t para_ec_cluster_sink_rx(void *ctx, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    /* Wire frame: [u32 magic="PEC1"][u8 opcode][u8 arg8][u16 rsv][u32 arg32] = 12 bytes */
    if (!buf || len < 12U)
        return A20_ERR_INVALID_ARGUMENT;
    if (rd_le32(buf) != PARA_EC_RPC_MAGIC)
        return A20_ERR_PROTOCOL;

    uint8_t op = buf[4];
    uint8_t arg8 = buf[5];
    uint32_t arg32 = rd_le32(buf + 8);
    g_ec.cluster_rpc_rx++;

    switch (op) {
    case PARA_EC_OP_SET_PL1_MW:
        if (arg32 < 5000U || arg32 > 45000U)
            return A20_ERR_RANGE;
        g_ec.pl1_budget_mw = arg32;
        return 0U;
    case PARA_EC_OP_SET_FAN_PCT:
        if (arg8 == 0xFFU) {
            g_ec.fan_manual_override = 0U;
        } else if (arg8 <= 100U) {
            g_ec.fan_manual_override = 1U;
            pwm_fan_set_pct(arg8);
        } else {
            return A20_ERR_RANGE;
        }
        return 0U;
    case PARA_EC_OP_ARM_BOOT_LATCH:
        if (arg8 > PARA_EC_BOOT_UMS_EXPOSE)
            return A20_ERR_RANGE;
        g_ec.boot_latch = arg8;
        return 0U;
    case PARA_EC_OP_ACK_PRESENCE:
        g_ec.presence_confirmed = 0U;
        return 0U;
    case PARA_EC_OP_HOST_TEMP_MC:
        g_ec.soc_temp_mc = (int32_t)arg32;
        g_ec.skin_temp_mc = (int32_t)arg32 - 6500;
        return 0U;
    default:
        return A20_ERR_NOT_SUPPORTED;
    }
}

int para_ec_register_cluster_sink(void) {
    static const char service_name[] = "para.ec.ctrl";
    return a20_mcu_leaf_set_sink(service_name, sizeof(service_name) - 1U,
                                 para_ec_cluster_sink_rx, NULL);
}

const para_ec_telemetry_t *para_ec_control_telemetry(void) {
    return &g_ec;
}
