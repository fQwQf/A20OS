#include "drivers/ec_control.h"
#include "board.h"
#include "board_config.h"
#include "core/stdio.h"
#include "ipc/ipc.h"
#include "mcu/leaf.h"

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

#define STM32G4_TIM3_BASE    0x40000400UL
#define STM32G4_IWDG_BASE    0x40003000UL
#define STM32G4_GPIOC_BASE   0x48000800UL
#define STM32G4_ADC1_BASE    0x50000000UL

/* RCC clocks */
#define RCC_AHB2ENR          MMIO32(STM32G4_RCC_BASE + 0x4CUL)
#define RCC_APB1ENR1         MMIO32(STM32G4_RCC_BASE + 0x58UL)
#define RCC_APB2ENR          MMIO32(STM32G4_RCC_BASE + 0x60UL)
#define RCC_CCIPR            MMIO32(STM32G4_RCC_BASE + 0x88UL)
#define RCC_AHB2ENR_GPIOAEN  (1U << 0)
#define RCC_AHB2ENR_GPIOBEN  (1U << 1)
#define RCC_AHB2ENR_GPIOCEN  (1U << 2)
#define RCC_AHB2ENR_ADC12EN  (1U << 13)
#define RCC_APB1ENR1_TIM3EN  (1U << 1)
#define RCC_APB2ENR_TIM1EN   (1U << 11)

/* STM32G431 RM0440 §3.3.7 64-Bit ECC Flash registers & Pages 60..61 State NVRAM (0x0801E000..0x0801EFFF) */
#define FLASH_KEYR           MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x08UL)
#define FLASH_SR             MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x10UL)
#define FLASH_CR             MMIO32(STM32G4_FLASH_CONTROL_BASE + 0x14UL)
#define FLASH_SR_EOP         (1U << 0)
#define FLASH_SR_BSY         (1U << 16)
#define FLASH_SR_ERRORS      0x0000C3FAU
#define FLASH_CR_PG          (1U << 0)
#define FLASH_CR_PER         (1U << 1)
#define FLASH_CR_PNB_SHIFT   3U
#define FLASH_CR_STRT        (1U << 16)
#define FLASH_CR_LOCK        (1U << 31)

#define EC_NVRAM_BASE_ADDR   0x0801E000UL
#define EC_NVRAM_SLOT_BYTES  16U
#define EC_NVRAM_TOTAL_SLOTS 256U
#define EC_NVRAM_PAGE0_PNB   60U
#define EC_NVRAM_PAGE1_PNB   61U
#define EC_NVRAM_MAGIC       0x3150564EU /* "NVP1" */

/* GPIO register helpers */
#define GPIO_MODER(base)     MMIO32((base) + 0x00UL)
#define GPIO_PUPDR(base)     MMIO32((base) + 0x0CUL)
#define GPIO_IDR(base)       MMIO32((base) + 0x10UL)
#define GPIO_ODR(base)       MMIO32((base) + 0x14UL)
#define GPIO_BSRR(base)      MMIO32((base) + 0x18UL)
#define GPIO_AFRL(base)      MMIO32((base) + 0x20UL)
#define GPIO_AFRH(base)      MMIO32((base) + 0x24UL)

/* TIM1 25 kHz PWM registers for Para Book dual blowers (PA8 = Pad 17 = TIM1_CH1 AF6) */
#define TIM1_CR1             MMIO32(STM32G4_TIM1_BASE + 0x00UL)
#define TIM1_EGR             MMIO32(STM32G4_TIM1_BASE + 0x14UL)
#define TIM1_CCMR1           MMIO32(STM32G4_TIM1_BASE + 0x18UL)
#define TIM1_CCER            MMIO32(STM32G4_TIM1_BASE + 0x20UL)
#define TIM1_PSC             MMIO32(STM32G4_TIM1_BASE + 0x28UL)
#define TIM1_ARR             MMIO32(STM32G4_TIM1_BASE + 0x2CUL)
#define TIM1_CCR1            MMIO32(STM32G4_TIM1_BASE + 0x34UL)
#define TIM1_BDTR            MMIO32(STM32G4_TIM1_BASE + 0x44UL)

/* TIM3 1.00 kHz PWM registers for Para Pocket 4000K CRI 95 rear worklight (PB4 = Pad 27 = TIM3_CH1 AF2) */
#define TIM3_CR1             MMIO32(STM32G4_TIM3_BASE + 0x00UL)
#define TIM3_EGR             MMIO32(STM32G4_TIM3_BASE + 0x14UL)
#define TIM3_CCMR1           MMIO32(STM32G4_TIM3_BASE + 0x18UL)
#define TIM3_CCER            MMIO32(STM32G4_TIM3_BASE + 0x20UL)
#define TIM3_PSC             MMIO32(STM32G4_TIM3_BASE + 0x28UL)
#define TIM3_ARR             MMIO32(STM32G4_TIM3_BASE + 0x2CUL)
#define TIM3_CCR1            MMIO32(STM32G4_TIM3_BASE + 0x34UL)

/* STM32G431 12-bit SAR ADC1 registers (PA0 = Pad 5 = ADC1_IN1 10k B=3950K NTC TSKIN_ADC) */
#define ADC1_ISR             MMIO32(STM32G4_ADC1_BASE + 0x00UL)
#define ADC1_CR              MMIO32(STM32G4_ADC1_BASE + 0x08UL)
#define ADC1_SMPR1           MMIO32(STM32G4_ADC1_BASE + 0x14UL)
#define ADC1_SQR1            MMIO32(STM32G4_ADC1_BASE + 0x30UL)
#define ADC1_DR              MMIO32(STM32G4_ADC1_BASE + 0x40UL)

/* Independent Hardware Watchdog (32 kHz LSI, 1.5 s hard failsafe) */
#define IWDG_KR              MMIO32(STM32G4_IWDG_BASE + 0x00UL)
#define IWDG_PR              MMIO32(STM32G4_IWDG_BASE + 0x04UL)
#define IWDG_RLR             MMIO32(STM32G4_IWDG_BASE + 0x08UL)

#define PINA_TSKIN_ADC       0U
#define PINA_SW_PWRON_N      1U
#define PINA_EN_VDD_SOC      4U
#define PINA_HOST_SYSRST_N   5U
#define PINA_PG_SOC_ALL      6U
#define PINA_KBD_FN          7U
#define PINA_BL_OR_FAN_PWM   8U
#define PINA_KBD_L           13U
#define PINA_KBD_K           14U
#define PINA_OTG_5V_EN       15U

#define PINB_HALL_LID        0U
#define PINB_AC_OK           1U
#define PINB_EN_SYS_RAILS    2U
#define PINB_KVM_RO_AIRGAP   3U
#define PINB_WORKLIGHT_PWM   4U
#define PINB_PMIC_PWRON      5U
#define PINB_KBD_R           6U
#define PINB_KBD_U           7U
#define PINB_LOW_BAT_15PCT   9U
#define PINB_KBD_SPACE       11U

#define PINC_SKU_STRAP0      13U
#define PINC_SKU_STRAP1      14U

#define PWM_PERIOD_TICKS     6800U  /* 170 MHz / 6800 = 25.00 kHz ultrasonic fan PWM */
#define FAN_HYST_ON_MC       48000  /* 48.0 C: blowers start smoothly at 25% */
#define FAN_HYST_OFF_MC      44000  /* 44.0 C: 4.0 C Schmitt-trigger hysteresis prevents hunting */
#define PL1_DEADBAND_MW      100U   /* Suppresses 1-LSB ADC quantization chatter */
#define PL1_SLEW_DOWN_MW     1500U  /* Fast throttle-down step per 100 ms thermal tick */
#define PL1_SLEW_UP_MW       500U   /* Smooth power recovery step per 100 ms thermal tick */

#define RAM_CODE __attribute__((section(".ramfunc"), noinline))

extern uint8_t _flash_image_end[];

typedef struct ntc_lut_pt {
    uint16_t adc12;
    int32_t  temp_mc;
} ntc_lut_pt_t;

/* 10 kOhm @ 25 C (Beta = 3950K) NTC pull-down with 10 kOhm 0.1% pull-up to 3.3V VDDA */
static const ntc_lut_pt_t k_ntc_3950_lut[9] = {
    { 3136U,     0 }, /*  0.0 C */
    { 2536U, 15000 }, /* 15.0 C */
    { 2048U, 25000 }, /* 25.0 C */
    { 1621U, 35000 }, /* 35.0 C */
    { 1445U, 40000 }, /* 40.0 C */
    { 1280U, 45000 }, /* 45.0 C */
    {  990U, 55000 }, /* 55.0 C */
    {  652U, 70000 }, /* 70.0 C */
    {  342U, 95000 }, /* 95.0 C */
};

static para_ec_telemetry_t g_ec;
static uint64_t g_seq_step_ms;
static uint8_t g_seq_stage;
static uint8_t g_pwron_debounce;
static uint8_t g_prev_space_chord;
static uint8_t g_prev_l_chord;
static uint8_t g_airgap_hold_ticks;
static uint8_t g_airgap_latched_this_press;
static uint8_t g_fan_spinning;
static uint8_t g_host_temp_fresh;
static uint8_t g_pl1_inited;
static uint16_t g_morse_ms;
static uint16_t g_nvram_slot_idx = 0xFFFFU;
static uint8_t g_last_saved_latch = 0xFFU;
static uint8_t g_last_saved_modes = 0xFFU;

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t ec_crc32_ieee(const uint8_t *buf, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (uint32_t i = 0U; i < len; i++) {
        crc ^= (uint32_t)buf[i];
        for (uint8_t b = 0U; b < 8U; b++)
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static uint16_t ec_canonical_board_id(uint8_t sku) {
    switch (sku) {
    case PARA_EC_SKU_BOOK_P15_FAN:   return 0xF150U;
    case PARA_EC_SKU_POCKET_RK3576:  return 0x0702U;
    case PARA_EC_SKU_LITE_RK3576_VC: return 0xA141U;
    default:                         return 0xA140U;
    }
}

static RAM_CODE int ec_flash_wait(void) {
    for (uint32_t i = 0U; i < 200000U; i++) {
        uint32_t sr = FLASH_SR;
        if (!(sr & FLASH_SR_BSY))
            return (sr & FLASH_SR_ERRORS) ? -1 : 0;
    }
    return -1;
}

static int ec_flash_unlock_checked(void) {
    if ((uintptr_t)_flash_image_end > EC_NVRAM_BASE_ADDR || ec_flash_wait() < 0)
        return -1;
    FLASH_SR = FLASH_SR_ERRORS | FLASH_SR_EOP;
    if (FLASH_CR & FLASH_CR_LOCK) {
        FLASH_KEYR = 0x45670123U;
        FLASH_KEYR = 0xCDEF89ABU;
    }
    return (FLASH_CR & FLASH_CR_LOCK) ? -1 : 0;
}

static RAM_CODE int ec_nvram_erase_page(uint8_t rel_page) {
    if (rel_page > 1U || ec_flash_unlock_checked() < 0)
        return -1;
    uint32_t pnb = (rel_page == 0U) ? EC_NVRAM_PAGE0_PNB : EC_NVRAM_PAGE1_PNB;
    FLASH_SR = FLASH_SR_ERRORS | FLASH_SR_EOP;
    FLASH_CR = FLASH_CR_PER | ((pnb & 0x7FU) << FLASH_CR_PNB_SHIFT);
    FLASH_CR |= FLASH_CR_STRT;
    int r = ec_flash_wait();
    FLASH_CR = 0U;
    FLASH_CR = FLASH_CR_LOCK;
    return r;
}

static RAM_CODE int ec_nvram_program_slot(uint16_t slot_idx, const uint8_t rec[16]) {
    if (slot_idx >= EC_NVRAM_TOTAL_SLOTS)
        return -1;
    volatile uint32_t *dst =
        (volatile uint32_t *)(uintptr_t)(EC_NVRAM_BASE_ADDR + (uint32_t)slot_idx * EC_NVRAM_SLOT_BYTES);
    if (dst[0] != 0xFFFFFFFFU || dst[1] != 0xFFFFFFFFU ||
        dst[2] != 0xFFFFFFFFU || dst[3] != 0xFFFFFFFFU)
        return -1;
    if (ec_flash_unlock_checked() < 0)
        return -1;
    int ok = 0;
    for (uint32_t dw = 0U; dw < 2U; dw++) {
        uint32_t w0 = rd_le32(&rec[dw * 8U]);
        uint32_t w1 = rd_le32(&rec[dw * 8U + 4U]);
        FLASH_SR = FLASH_SR_ERRORS | FLASH_SR_EOP;
        FLASH_CR = FLASH_CR_PG;
        dst[dw * 2U] = w0;
        __asm__ __volatile__("dsb" ::: "memory");
        dst[dw * 2U + 1U] = w1;
        __asm__ __volatile__("dsb" ::: "memory");
        if (ec_flash_wait() < 0)
            ok = -1;
        if (FLASH_SR & FLASH_SR_EOP)
            FLASH_SR = FLASH_SR_EOP;
        FLASH_CR = 0U;
        if (ok < 0 || dst[dw * 2U] != w0 || dst[dw * 2U + 1U] != w1) {
            ok = -1;
            break;
        }
    }
    FLASH_CR = FLASH_CR_LOCK;
    return ok;
}

static uint8_t ec_pack_modes(void) {
    uint8_t wl = (g_ec.worklight_mode <= PARA_EC_WL_HIGH_120LM) ? g_ec.worklight_mode : 0U;
    uint8_t m = (uint8_t)(wl & 0x07U) | 0x80U;
    if (g_ec.clamshell_capture_inhibit) m |= (1U << 3);
    if (g_ec.kvm_ro_airgap_en)          m |= (1U << 4);
    return m;
}

static void ec_nvram_load(void) {
    if ((uintptr_t)_flash_image_end > EC_NVRAM_BASE_ADDR)
        return;
    const uint16_t brd = ec_canonical_board_id(g_ec.sku);
    int found = 0;
    uint16_t best_seq = 0U;
    uint16_t best_idx = 0U;
    uint8_t best_latch = 0U;
    uint8_t best_modes = 0U;

    for (uint16_t idx = 0U; idx < EC_NVRAM_TOTAL_SLOTS; idx++) {
        const volatile uint8_t *p =
            (const volatile uint8_t *)(uintptr_t)(EC_NVRAM_BASE_ADDR + (uint32_t)idx * EC_NVRAM_SLOT_BYTES);
        uint8_t slot[16];
        for (uint32_t i = 0U; i < 16U; i++)
            slot[i] = p[i];
        if (rd_le32(&slot[0]) != EC_NVRAM_MAGIC)
            continue;
        if (ec_crc32_ieee(slot, 12U) != rd_le32(&slot[12]))
            continue;
        if ((uint16_t)(rd_le32(&slot[8]) & 0xFFFFU) != brd)
            continue;
        uint16_t seq = (uint16_t)slot[4] | ((uint16_t)slot[5] << 8);
        if (!found || (int16_t)(seq - best_seq) > 0) {
            found = 1;
            best_seq = seq;
            best_idx = idx;
            best_latch = slot[6];
            best_modes = slot[7];
        }
    }
    if (found) {
        g_ec.nvram_seq = best_seq;
        g_nvram_slot_idx = best_idx;
        if (best_latch <= PARA_EC_BOOT_UMS_EXPOSE)
            g_ec.boot_latch = best_latch;
        if (best_modes & 0x80U) {
            uint8_t wl = best_modes & 0x07U;
            if (wl <= PARA_EC_WL_HIGH_120LM)
                g_ec.worklight_mode = wl;
            g_ec.clamshell_capture_inhibit = (best_modes & (1U << 3)) ? 1U : 0U;
            g_ec.kvm_ro_airgap_en          = (best_modes & (1U << 4)) ? 1U : 0U;
        }
        g_last_saved_latch = g_ec.boot_latch;
        g_last_saved_modes = ec_pack_modes();
    }
}

static int ec_nvram_commit(void) {
    uint8_t cur_latch = g_ec.boot_latch;
    uint8_t cur_modes = ec_pack_modes();
    if (cur_latch == g_last_saved_latch && cur_modes == g_last_saved_modes && g_ec.nvram_seq != 0U)
        return 0;

    uint16_t next_idx = (g_nvram_slot_idx == 0xFFFFU)
                        ? 0U
                        : (uint16_t)((g_nvram_slot_idx + 1U) % EC_NVRAM_TOTAL_SLOTS);
    const volatile uint32_t *probe =
        (const volatile uint32_t *)(uintptr_t)(EC_NVRAM_BASE_ADDR + (uint32_t)next_idx * EC_NVRAM_SLOT_BYTES);
    if (probe[0] != 0xFFFFFFFFU || probe[1] != 0xFFFFFFFFU ||
        probe[2] != 0xFFFFFFFFU || probe[3] != 0xFFFFFFFFU) {
        uint8_t target_page = (next_idx < 128U) ? 0U : 1U;
        if (ec_nvram_erase_page(target_page) < 0)
            return -1;
        next_idx = (uint16_t)(target_page * 128U);
    }

    uint16_t next_seq = (uint16_t)(g_ec.nvram_seq + 1U);
    uint8_t rec[16];
    wr_le32(&rec[0], EC_NVRAM_MAGIC);
    rec[4] = (uint8_t)(next_seq & 0xFFU);
    rec[5] = (uint8_t)((next_seq >> 8) & 0xFFU);
    rec[6] = cur_latch;
    rec[7] = cur_modes;
    wr_le32(&rec[8], (uint32_t)ec_canonical_board_id(g_ec.sku));
    wr_le32(&rec[12], ec_crc32_ieee(rec, 12U));

    if (ec_nvram_program_slot(next_idx, rec) < 0) {
        uint8_t fb_page = (next_idx < 128U) ? 1U : 0U;
        if (ec_nvram_erase_page(fb_page) < 0)
            return -1;
        next_idx = (uint16_t)(fb_page * 128U);
        if (ec_nvram_program_slot(next_idx, rec) < 0)
            return -1;
    }

    g_ec.nvram_seq = next_seq;
    g_nvram_slot_idx = next_idx;
    g_last_saved_latch = cur_latch;
    g_last_saved_modes = cur_modes;
    return 0;
}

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

static void gpio_write_pin(uintptr_t port, uint32_t pin, int high) {
    GPIO_BSRR(port) = high ? (1U << pin) : (1U << (pin + 16U));
}

static void edp_backlight_set(int on) {
    if (g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN)
        return; /* PA8 is TIM1_CH1 blower PWM on Para Book P15 */
    gpio_write_pin(STM32G4_GPIOA_BASE, PINA_BL_OR_FAN_PWM, on);
}

static int32_t ntc_adc12_to_mc(uint16_t adc12) {
    if (adc12 >= k_ntc_3950_lut[0].adc12)
        return k_ntc_3950_lut[0].temp_mc;
    if (adc12 <= k_ntc_3950_lut[8].adc12)
        return 100000;
    for (uint32_t i = 0U; i < 8U; i++) {
        uint16_t hi = k_ntc_3950_lut[i].adc12;
        uint16_t lo = k_ntc_3950_lut[i + 1U].adc12;
        if (adc12 <= hi && adc12 >= lo) {
            int32_t span_adc = (int32_t)(hi - lo);
            int32_t span_mc = k_ntc_3950_lut[i + 1U].temp_mc - k_ntc_3950_lut[i].temp_mc;
            int32_t delta = (int32_t)(hi - adc12);
            return k_ntc_3950_lut[i].temp_mc + (delta * span_mc) / span_adc;
        }
    }
    return 35000;
}

static void adc1_ntc_hw_init(void) {
    RCC_AHB2ENR |= RCC_AHB2ENR_ADC12EN;
    RCC_CCIPR |= (2U << 28);
    GPIO_MODER(STM32G4_GPIOA_BASE) |= (3U << (PINA_TSKIN_ADC * 2U));
    GPIO_PUPDR(STM32G4_GPIOA_BASE) &= ~(3U << (PINA_TSKIN_ADC * 2U));

    ADC1_CR &= ~(1U << 29);
    ADC1_CR |= (1U << 28);
    for (volatile uint32_t d = 0U; d < 1200U; d++)
        ;
    ADC1_CR |= (1U << 31);
    for (uint32_t spin = 8000U; (ADC1_CR & (1U << 31)) && spin > 0U; spin--)
        ;
    ADC1_SMPR1 = (5U << 3);
    ADC1_SQR1 = (1U << 6);
    ADC1_ISR = 1U;
    ADC1_CR |= 1U;
}

static int32_t adc1_sample_skin_mc(uint16_t *raw_out) {
    ADC1_CR |= (1U << 2);
    for (uint32_t spin = 4000U; !(ADC1_ISR & (1U << 2)) && spin > 0U; spin--)
        ;
    uint16_t raw = (uint16_t)(ADC1_DR & 0x0FFFU);
    if (raw_out)
        *raw_out = raw;
    if (raw < 64U || raw > 3960U)
        return -1;
    return ntc_adc12_to_mc(raw);
}

static void iwdg_hw_init_and_kick(int init_first) {
    if (init_first) {
        IWDG_KR  = 0x5555U;
        IWDG_PR  = 0x03U;
        IWDG_RLR = 1500U;
        IWDG_KR  = 0xCCCCU;
    }
    IWDG_KR = 0xAAAAU;
    g_ec.iwdg_kicks++;
}

static void pwm_fan_set_pct(uint8_t pct) {
    if (pct > 100U)
        pct = 100U;
    g_ec.fan_duty_pct = pct;
    if (g_ec.sku != PARA_EC_SKU_BOOK_P15_FAN)
        return;
    TIM1_CCR1 = ((uint32_t)pct * PWM_PERIOD_TICKS) / 100U;
}

static void pwm_fan_hw_init(void) {
    RCC_APB2ENR |= RCC_APB2ENR_TIM1EN;
    GPIO_MODER(STM32G4_GPIOA_BASE) =
        (GPIO_MODER(STM32G4_GPIOA_BASE) & ~(3U << 16)) | (2U << 16);
    GPIO_AFRH(STM32G4_GPIOA_BASE) =
        (GPIO_AFRH(STM32G4_GPIOA_BASE) & ~(0xFU << 0)) | (6U << 0);

    TIM1_CR1 = 0U;
    TIM1_PSC = 0U;
    TIM1_ARR = PWM_PERIOD_TICKS - 1U;
    TIM1_CCR1 = 0U;
    TIM1_CCMR1 = (6U << 4) | (1U << 3);
    TIM1_CCER = (1U << 0);
    TIM1_BDTR = (1U << 15);
    TIM1_EGR = 1U;
    TIM1_CR1 = (1U << 7) | (1U << 0);
}

static void pwm_worklight_hw_init(void) {
    RCC_APB1ENR1 |= RCC_APB1ENR1_TIM3EN;
    GPIO_MODER(STM32G4_GPIOB_BASE) =
        (GPIO_MODER(STM32G4_GPIOB_BASE) & ~(3U << 8)) | (2U << 8);
    GPIO_AFRL(STM32G4_GPIOB_BASE) =
        (GPIO_AFRL(STM32G4_GPIOB_BASE) & ~(0xFU << 16)) | (2U << 16);

    TIM3_CR1 = 0U;
    TIM3_PSC = 169U;
    TIM3_ARR = 999U;
    TIM3_CCR1 = 0U;
    TIM3_CCMR1 = (6U << 4) | (1U << 3);
    TIM3_CCER = (1U << 0);
    TIM3_EGR = 1U;
    TIM3_CR1 = (1U << 7) | (1U << 0);
}

static uint16_t worklight_duty_permille(uint8_t mode, uint16_t phase_ms) {
    switch (mode) {
    case PARA_EC_WL_LOW_20LM:   return 180U;
    case PARA_EC_WL_MED_60LM:   return 520U;
    case PARA_EC_WL_HIGH_120LM: return 1000U;
    case PARA_EC_WL_SOS_MORSE: {
        uint16_t t = (uint16_t)(phase_ms % 5100U);
        int on = (t < 150U) || (t >= 300U && t < 450U) || (t >= 600U && t < 750U) ||
                 (t >= 1200U && t < 1650U) || (t >= 1800U && t < 2250U) || (t >= 2400U && t < 2850U) ||
                 (t >= 3300U && t < 3450U) || (t >= 3600U && t < 3750U) || (t >= 3900U && t < 4050U);
        return on ? 1000U : 0U;
    }
    default: return 0U;
    }
}

void para_ec_control_early_gpio_init(void) {
    RCC_AHB2ENR |= RCC_AHB2ENR_GPIOAEN | RCC_AHB2ENR_GPIOBEN | RCC_AHB2ENR_GPIOCEN;

    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_EN_SYS_RAILS, 0);
    gpio_cfg_output(STM32G4_GPIOA_BASE, PINA_EN_VDD_SOC, 0);
    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_PMIC_PWRON, 0);
    gpio_cfg_output(STM32G4_GPIOA_BASE, PINA_HOST_SYSRST_N, 0);
    gpio_cfg_output(STM32G4_GPIOA_BASE, PINA_OTG_5V_EN, 0);
    gpio_cfg_output(STM32G4_GPIOB_BASE, PINB_KVM_RO_AIRGAP, 1);
    gpio_cfg_output(STM32G4_GPIOA_BASE, PINA_BL_OR_FAN_PWM, 0);

    gpio_cfg_input_pu(STM32G4_GPIOC_BASE, PINC_SKU_STRAP0);
    gpio_cfg_input_pu(STM32G4_GPIOC_BASE, PINC_SKU_STRAP1);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_HALL_LID);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_AC_OK);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_LOW_BAT_15PCT);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_KBD_R);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_KBD_U);
    gpio_cfg_input_pu(STM32G4_GPIOB_BASE, PINB_KBD_SPACE);

    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_SW_PWRON_N);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_PG_SOC_ALL);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_KBD_FN);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_KBD_L);
    gpio_cfg_input_pu(STM32G4_GPIOA_BASE, PINA_KBD_K);
}

static const char *sku_label(uint8_t sku) {
    switch (sku) {
    case PARA_EC_SKU_BOOK_P15_FAN:   return "P15-CD8180-35W";
    case PARA_EC_SKU_POCKET_RK3576:  return "POCKET-RK3576-8W5";
    case PARA_EC_SKU_LITE_RK3576_VC: return "LITE-RK3576-12W";
    case PARA_EC_SKU_LITE_RK3668_VC: return "LITE-RK3668-12W-25WB";
    default:                         return "A14-RK3588-18W";
    }
}

void para_ec_control_init(void) {
    uint32_t idrb = GPIO_IDR(STM32G4_GPIOB_BASE);
    uint32_t idrc = GPIO_IDR(STM32G4_GPIOC_BASE);
    uint32_t idra = GPIO_IDR(STM32G4_GPIOA_BASE);

    uint32_t strap = ((idrc >> PINC_SKU_STRAP0) & 1U) |
                     (((idrc >> PINC_SKU_STRAP1) & 1U) << 1);
    g_ec.sku = (uint8_t)strap;
    g_ec.power_state = PARA_EC_PWR_S5_TO_S0_SEQ;
    g_ec.lid_open = (idrb & (1U << PINB_HALL_LID)) ? 1U : 0U;
    g_ec.ac_present = (idrb & (1U << PINB_AC_OK)) ? 1U : 0U;
    g_ec.soc_temp_mc = 36000;
    g_ec.skin_temp_mc = 31500;
    g_ec.kvm_ro_airgap_en = (g_ec.sku == PARA_EC_SKU_POCKET_RK3576) ? 1U : 0U;

    /* Restore persisted boot_latch & pocket mode flags from Pages 60..61 ECC Flash NVRAM */
    ec_nvram_load();
    gpio_write_pin(STM32G4_GPIOB_BASE, PINB_KVM_RO_AIRGAP, g_ec.kvm_ro_airgap_en);

    if (g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN)
        g_ec.pl1_budget_mw = 35000U;
    else if (g_ec.sku == PARA_EC_SKU_POCKET_RK3576)
        g_ec.pl1_budget_mw = 8500U;
    else if (g_ec.sku == PARA_EC_SKU_LITE_RK3576_VC || g_ec.sku == PARA_EC_SKU_LITE_RK3668_VC)
        g_ec.pl1_budget_mw = 12000U;
    else
        g_ec.pl1_budget_mw = 18000U;

    if ((idra & (1U << PINA_KBD_FN)) == 0U) {
        if ((idrb & (1U << PINB_KBD_R)) == 0U)
            g_ec.boot_latch = PARA_EC_BOOT_RESCUE_A20OS;
        else if ((idrb & (1U << PINB_KBD_U)) == 0U)
            g_ec.boot_latch = PARA_EC_BOOT_UMS_EXPOSE;
    }

    adc1_ntc_hw_init();
    if (g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN)
        pwm_fan_hw_init();
    pwm_worklight_hw_init();
    TIM3_CCR1 = worklight_duty_permille(g_ec.worklight_mode, 0U);
    iwdg_hw_init_and_kick(1);

    g_seq_stage = 0U;
    g_seq_step_ms = 0U;
    g_fan_spinning = 0U;
    g_host_temp_fresh = 0U;
    g_pl1_inited = 1U;
    printf("[PARA-EC] SKU=%s PL1=%u mW lid=%u ac=%u ro_airgap=%u boot_latch=%u nv_seq=%u\n",
           sku_label(g_ec.sku), (unsigned)g_ec.pl1_budget_mw, g_ec.lid_open,
           g_ec.ac_present, g_ec.kvm_ro_airgap_en, g_ec.boot_latch, (unsigned)g_ec.nvram_seq);
}

static void step_power_sequencer(uint64_t now_ms, uint32_t idra) {
    if (g_ec.power_state != PARA_EC_PWR_S5_TO_S0_SEQ)
        return;

    switch (g_seq_stage) {
    case 0U:
        GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << PINB_EN_SYS_RAILS;
        g_seq_step_ms = now_ms;
        g_seq_stage = 1U;
        break;
    case 1U:
        if (now_ms - g_seq_step_ms >= 15U) {
            GPIO_BSRR(STM32G4_GPIOA_BASE) = 1U << PINA_EN_VDD_SOC;
            g_seq_step_ms = now_ms;
            g_seq_stage = 2U;
        }
        break;
    case 2U:
        if (idra & (1U << PINA_PG_SOC_ALL)) {
            GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << PINB_PMIC_PWRON;
            g_seq_step_ms = now_ms;
            g_seq_stage = 3U;
        } else if (now_ms - g_seq_step_ms >= 150U) {
            g_ec.power_state = PARA_EC_PWR_RAIL_FAULT;
            GPIO_BSRR(STM32G4_GPIOA_BASE) = 1U << (PINA_EN_VDD_SOC + 16U);
            GPIO_BSRR(STM32G4_GPIOB_BASE) = 1U << (PINB_EN_SYS_RAILS + 16U);
        }
        break;
    case 3U:
        if (now_ms - g_seq_step_ms >= 20U) {
            GPIO_BSRR(STM32G4_GPIOA_BASE) = 1U << PINA_HOST_SYSRST_N;
            edp_backlight_set(g_ec.lid_open);
            g_ec.power_state = PARA_EC_PWR_S0_ACTIVE;
            g_seq_stage = 4U;
        }
        break;
    default:
        break;
    }
}

static uint32_t apply_pl1_slew_deadband(uint32_t target_mw, uint32_t floor_mw, uint32_t ceil_mw) {
    if (!g_pl1_inited || g_ec.pl1_budget_mw == 0U) {
        g_pl1_inited = 1U;
        return target_mw;
    }
    uint32_t cur = g_ec.pl1_budget_mw;
    if (target_mw == cur)
        return cur;
    uint32_t diff = (target_mw > cur) ? (target_mw - cur) : (cur - target_mw);
    if (diff < PL1_DEADBAND_MW && target_mw != floor_mw && target_mw != ceil_mw)
        return cur;
    if (target_mw < cur)
        return (diff > PL1_SLEW_DOWN_MW) ? (cur - PL1_SLEW_DOWN_MW) : target_mw;
    return (diff > PL1_SLEW_UP_MW) ? (cur + PL1_SLEW_UP_MW) : target_mw;
}

static void step_thermal_policy(void) {
    uint16_t ntc_raw = 0U;
    int32_t hw_skin_mc = adc1_sample_skin_mc(&ntc_raw);
    if (hw_skin_mc >= 0 && (!g_host_temp_fresh || hw_skin_mc > g_ec.skin_temp_mc)) {
        g_ec.skin_temp_mc = hw_skin_mc;
        if (!g_host_temp_fresh)
            g_ec.soc_temp_mc = hw_skin_mc + 6500;
    }
    if (g_host_temp_fresh > 0U)
        g_host_temp_fresh--;

    if (g_ec.soc_temp_mc >= 98000 || g_ec.skin_temp_mc >= 75000) {
        GPIO_BSRR(STM32G4_GPIOA_BASE) = (1U << (PINA_HOST_SYSRST_N + 16U)) |
                                        (1U << (PINA_EN_VDD_SOC + 16U));
        g_ec.power_state = PARA_EC_PWR_THERMAL_TRIP;
        g_ec.pl1_budget_mw = 2500U;
        g_fan_spinning = 1U;
        pwm_fan_set_pct(100U);
        return;
    }

    uint32_t target_mw = g_ec.pl1_budget_mw;
    uint32_t floor_mw = 3500U;
    uint32_t ceil_mw = 8500U;

    if (g_ec.sku == PARA_EC_SKU_POCKET_RK3576) {
        floor_mw = 3500U;
        ceil_mw = 8500U;
        if (g_ec.skin_temp_mc <= 37500) {
            target_mw = 8500U;
        } else if (g_ec.skin_temp_mc >= 42500) {
            target_mw = 3500U;
        } else {
            uint32_t over_mc = (uint32_t)(g_ec.skin_temp_mc - 37500);
            target_mw = 8500U - over_mc;
        }
    } else if (g_ec.sku == PARA_EC_SKU_LITE_RK3576_VC || g_ec.sku == PARA_EC_SKU_LITE_RK3668_VC) {
        floor_mw = 6000U;
        ceil_mw = 12000U;
        if (g_ec.pl2_burst_rem_ms > 0U) {
            if (g_ec.skin_temp_mc >= 42500 || g_ec.soc_temp_mc >= 88000) {
                g_ec.pl2_burst_rem_ms = 0U;
                g_ec.pl2_cooldown_ms = 3000U;
            } else {
                g_ec.pl1_budget_mw = 25000U;
                return;
            }
        }
        if (g_ec.skin_temp_mc <= 38500) {
            target_mw = 12000U;
        } else if (g_ec.skin_temp_mc >= 43500) {
            target_mw = 6000U;
        } else {
            uint32_t over_mc = (uint32_t)(g_ec.skin_temp_mc - 38500);
            target_mw = 12000U - ((over_mc * 6U) / 5U);
        }
    } else if (g_ec.sku == PARA_EC_SKU_LITE_A14_VC) {
        floor_mw = 8000U;
        ceil_mw = 18000U;
        if (g_ec.skin_temp_mc <= 39000) {
            target_mw = 18000U;
        } else if (g_ec.skin_temp_mc >= 44000) {
            target_mw = 8000U;
        } else {
            uint32_t over_mc = (uint32_t)(g_ec.skin_temp_mc - 39000);
            target_mw = 18000U - (over_mc * 2U);
        }
    } else {
        floor_mw = 22000U;
        ceil_mw = 35000U;
        if (!g_ec.fan_manual_override) {
            if (!g_fan_spinning) {
                if (g_ec.soc_temp_mc >= FAN_HYST_ON_MC)
                    g_fan_spinning = 1U;
            } else {
                if (g_ec.soc_temp_mc <= FAN_HYST_OFF_MC)
                    g_fan_spinning = 0U;
            }

            if (!g_fan_spinning) {
                pwm_fan_set_pct(0U);
            } else if (g_ec.soc_temp_mc >= 82000) {
                pwm_fan_set_pct(100U);
            } else if (g_ec.soc_temp_mc <= FAN_HYST_ON_MC) {
                pwm_fan_set_pct(25U);
            } else {
                uint32_t span = (uint32_t)(g_ec.soc_temp_mc - FAN_HYST_ON_MC);
                uint32_t duty = 25U + (span * 75U) / 34000U;
                pwm_fan_set_pct((uint8_t)duty);
            }
        }
        target_mw = (g_ec.soc_temp_mc >= 90000) ? 22000U :
                    ((g_ec.soc_temp_mc >= 82000) ? 28000U : 35000U);
    }

    g_ec.pl1_budget_mw = apply_pl1_slew_deadband(target_mw, floor_mw, ceil_mw);
}

static void step_pocket_chords_and_gates(uint32_t idra, uint32_t idrb) {
    int fn_down = ((idra & (1U << PINA_KBD_FN)) == 0U);
    int persist = 0;

    uint8_t sp_chord = (fn_down && ((idrb & (1U << PINB_KBD_SPACE)) == 0U)) ? 1U : 0U;
    if (sp_chord && !g_prev_space_chord) {
        g_ec.worklight_mode = (uint8_t)((g_ec.worklight_mode + 1U) % 5U);
        g_morse_ms = 0U;
    }
    g_prev_space_chord = sp_chord;

    g_morse_ms = (uint16_t)((g_morse_ms + 5U) % 5100U);
    g_ec.worklight_permille = worklight_duty_permille(g_ec.worklight_mode, g_morse_ms);
    TIM3_CCR1 = g_ec.worklight_permille;

    uint8_t l_chord = (fn_down && ((idra & (1U << PINA_KBD_L)) == 0U)) ? 1U : 0U;
    if (l_chord && !g_prev_l_chord) {
        g_ec.clamshell_capture_inhibit ^= 1U;
        persist = 1;
    }
    g_prev_l_chord = l_chord;

    if (fn_down && ((idra & (1U << PINA_KBD_K)) == 0U)) {
        if (!g_ec.kvm_ro_airgap_en && !g_airgap_latched_this_press) {
            g_ec.kvm_ro_airgap_en = 1U;
            gpio_write_pin(STM32G4_GPIOB_BASE, PINB_KVM_RO_AIRGAP, 1);
            g_airgap_latched_this_press = 1U;
            persist = 1;
        } else if (g_ec.kvm_ro_airgap_en && !g_airgap_latched_this_press) {
            if (g_airgap_hold_ticks < 80U)
                g_airgap_hold_ticks++;
            if (g_airgap_hold_ticks >= 80U) {
                g_ec.kvm_ro_airgap_en = 0U;
                gpio_write_pin(STM32G4_GPIOB_BASE, PINB_KVM_RO_AIRGAP, 0);
                g_airgap_latched_this_press = 1U;
                persist = 1;
            }
        }
    } else {
        g_airgap_hold_ticks = 0U;
        g_airgap_latched_this_press = 0U;
    }

    if (persist)
        (void)ec_nvram_commit();

    if (!g_ec.lid_open && g_ec.power_state == PARA_EC_PWR_S0_ACTIVE && !g_ec.backlight_handoff_hold) {
        edp_backlight_set(0);
        if (!g_ec.clamshell_capture_inhibit) {
            g_fan_spinning = 0U;
            pwm_fan_set_pct(0U);
            g_ec.power_state = PARA_EC_PWR_S3_SLEEP;
        }
    } else if (g_ec.lid_open) {
        if (g_ec.power_state == PARA_EC_PWR_S3_SLEEP)
            g_ec.power_state = PARA_EC_PWR_S0_ACTIVE;
        if (g_ec.power_state == PARA_EC_PWR_S0_ACTIVE)
            edp_backlight_set(1);
    }

    int low_bat_15 = ((idrb & (1U << PINB_LOW_BAT_15PCT)) != 0U);
    if (g_ec.otg_5v_en && (!g_ec.ac_present && low_bat_15)) {
        g_ec.otg_5v_en = 0U;
        gpio_write_pin(STM32G4_GPIOA_BASE, PINA_OTG_5V_EN, 0);
    }
}

void para_ec_control_service_5ms(uint64_t now_ms) {
    uint32_t idrb = GPIO_IDR(STM32G4_GPIOB_BASE);
    uint32_t idra = GPIO_IDR(STM32G4_GPIOA_BASE);

    g_ec.lid_open = (idrb & (1U << PINB_HALL_LID)) ? 1U : 0U;
    g_ec.ac_present = (idrb & (1U << PINB_AC_OK)) ? 1U : 0U;
    g_ec.matrix_scans++;

    if ((idra & (1U << PINA_SW_PWRON_N)) == 0U) {
        if (g_pwron_debounce < 8U) {
            g_pwron_debounce++;
            if (g_pwron_debounce == 8U) {
                g_ec.presence_confirmed = 1U;
                g_ec.presence_counter++;
            }
        }
    } else {
        g_pwron_debounce = 0U;
    }

    if (g_ec.power_state != PARA_EC_PWR_S0_ACTIVE && (idra & (1U << PINA_KBD_FN)) == 0U) {
        if ((idrb & (1U << PINB_KBD_R)) == 0U) {
            g_ec.boot_latch = PARA_EC_BOOT_RESCUE_A20OS;
            (void)ec_nvram_commit();
        } else if ((idrb & (1U << PINB_KBD_U)) == 0U) {
            g_ec.boot_latch = PARA_EC_BOOT_UMS_EXPOSE;
            (void)ec_nvram_commit();
        }
    }

    step_power_sequencer(now_ms, idra);
    step_pocket_chords_and_gates(idra, idrb);
    if (g_ec.pl2_burst_rem_ms > 0U) {
        if (g_ec.pl2_burst_rem_ms <= 5U) {
            g_ec.pl2_burst_rem_ms = 0U;
            g_ec.pl2_cooldown_ms = 3000U;
        } else {
            g_ec.pl2_burst_rem_ms = (uint16_t)(g_ec.pl2_burst_rem_ms - 5U);
        }
    } else if (g_ec.pl2_cooldown_ms > 0U && g_ec.skin_temp_mc <= 41500) {
        g_ec.pl2_cooldown_ms = (g_ec.pl2_cooldown_ms <= 5U) ? 0U : (uint16_t)(g_ec.pl2_cooldown_ms - 5U);
    }
    if (g_ec.handoff_watchdog_rem_ms > 0U && !g_ec.os_committed) {
        if (g_ec.handoff_watchdog_rem_ms <= 5U) {
            g_ec.handoff_watchdog_rem_ms = 0U;
            g_ec.backlight_handoff_hold = 0U;
            if (g_ec.boot_strikes >= 3U)
                g_ec.boot_latch = PARA_EC_BOOT_WATCHDOG_TRIP;
            (void)ec_nvram_commit();
        } else {
            g_ec.handoff_watchdog_rem_ms -= 5U;
        }
    }
    if ((g_ec.matrix_scans % 20U) == 0U)
        step_thermal_policy();
    iwdg_hw_init_and_kick(0);
}

static uint16_t pec1_crc16_ccitt(const uint8_t *buf) {
    uint16_t crc = 0xFFFFU;
    for (uint32_t idx = 0U; idx < 12U; idx++) {
        if (idx == 6U || idx == 7U)
            continue;
        crc ^= (uint16_t)((uint16_t)buf[idx] << 8);
        for (uint8_t b = 0U; b < 8U; b++)
            crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
    }
    return crc;
}

static uint32_t para_ec_cluster_sink_rx(void *ctx, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    if (!buf || len < 12U)
        return A20_ERR_INVALID_ARGUMENT;
    if (rd_le32(buf) != PARA_EC_RPC_MAGIC)
        return A20_ERR_PROTOCOL;

    uint16_t wire_crc = (uint16_t)buf[6] | ((uint16_t)buf[7] << 8);
    if (wire_crc != 0U && wire_crc != pec1_crc16_ccitt(buf))
        return A20_ERR_PROTOCOL;

    uint8_t op = buf[4];
    uint8_t arg8 = buf[5];
    uint32_t arg32 = rd_le32(buf + 8);
    g_ec.cluster_rpc_rx++;

    switch (op) {
    case PARA_EC_OP_SET_PL1_MW:
        if (arg32 < 2500U || arg32 > 45000U)
            return A20_ERR_RANGE;
        g_ec.pl1_budget_mw = arg32;
        g_pl1_inited = 1U;
        return 0U;
    case PARA_EC_OP_SET_FAN_PCT:
        if (arg8 == 0xFFU) {
            g_ec.fan_manual_override = 0U;
        } else if (arg8 <= 100U) {
            g_ec.fan_manual_override = 1U;
            g_fan_spinning = (arg8 > 0U) ? 1U : 0U;
            pwm_fan_set_pct(arg8);
        } else {
            return A20_ERR_RANGE;
        }
        return 0U;
    case PARA_EC_OP_ARM_BOOT_LATCH:
        if (arg8 > PARA_EC_BOOT_UMS_EXPOSE)
            return A20_ERR_RANGE;
        g_ec.boot_latch = arg8;
        (void)ec_nvram_commit();
        return 0U;
    case PARA_EC_OP_ACK_PRESENCE:
        g_ec.presence_confirmed = 0U;
        return 0U;
    case PARA_EC_OP_HOST_TEMP_MC:
        g_ec.soc_temp_mc = (int32_t)arg32;
        g_ec.skin_temp_mc = (int32_t)arg32 - 6500;
        g_host_temp_fresh = 30U;
        return 0U;
    case PARA_EC_OP_PING_TELEMETRY:
        return 0U;
    case PARA_EC_OP_SET_POCKET_MODE: {
        uint8_t wl = arg8 & 0x07U;
        if (wl > PARA_EC_WL_SOS_MORSE)
            return A20_ERR_RANGE;
        g_ec.worklight_mode = wl;
        g_ec.clamshell_capture_inhibit = (arg8 & (1U << 3)) ? 1U : 0U;
        g_ec.kvm_ro_airgap_en = (arg8 & (1U << 4)) ? 1U : 0U;
        gpio_write_pin(STM32G4_GPIOB_BASE, PINB_KVM_RO_AIRGAP, g_ec.kvm_ro_airgap_en);
        uint32_t idrb = GPIO_IDR(STM32G4_GPIOB_BASE);
        int low_bat = ((idrb & (1U << PINB_LOW_BAT_15PCT)) != 0U) && !g_ec.ac_present;
        g_ec.otg_5v_en = ((arg8 & (1U << 5)) && !low_bat) ? 1U : 0U;
        gpio_write_pin(STM32G4_GPIOA_BASE, PINA_OTG_5V_EN, g_ec.otg_5v_en);
        if (arg8 & (1U << 7))
            (void)ec_nvram_commit();
        return 0U;
    }
    case PARA_EC_OP_SAVE_NVRAM:
        return (ec_nvram_commit() == 0) ? 0U : A20_ERR_IO;
    case PARA_EC_OP_TRIGGER_PL2_BURST:
        if ((g_ec.sku == PARA_EC_SKU_LITE_RK3668_VC || g_ec.sku == PARA_EC_SKU_LITE_RK3576_VC) &&
            g_ec.os_committed && g_ec.pl2_burst_rem_ms == 0U && g_ec.pl2_cooldown_ms == 0U &&
            g_ec.skin_temp_mc <= 40500 && g_ec.soc_temp_mc < 85000) {
            g_ec.pl2_burst_rem_ms = (arg32 > 0U && arg32 <= 2500U) ? (uint16_t)arg32 : 2500U;
            g_ec.pl1_budget_mw = 25000U;
        }
        return 0U;
    case PARA_EC_OP_BOOT_HELLO:
        g_ec.handoff_arch_id = (uint8_t)(arg8 & 0x03U);
        g_ec.os_committed = 0U;
        if (g_ec.boot_latch == PARA_EC_BOOT_RESCUE_A20OS || g_ec.boot_latch == PARA_EC_BOOT_UMS_EXPOSE) {
            g_ec.boot_latch = PARA_EC_BOOT_NORMAL;
            g_ec.handoff_watchdog_rem_ms = 0U;
        } else if (g_ec.boot_strikes >= 3U) {
            g_ec.boot_latch = PARA_EC_BOOT_WATCHDOG_TRIP;
            g_ec.handoff_watchdog_rem_ms = 0U;
        } else {
            g_ec.boot_strikes++;
            g_ec.handoff_watchdog_rem_ms = 45000U;
        }
        return 0U;
    case PARA_EC_OP_KEXEC_PREPARE: {
        uint32_t tmo = (arg32 < 15000U) ? 15000U : ((arg32 > 90000U) ? 90000U : arg32);
        g_ec.pl2_burst_rem_ms = 0U;
        g_ec.backlight_handoff_hold = 1U;
        edp_backlight_set(1);
        g_ec.pl1_budget_mw = (g_ec.sku == PARA_EC_SKU_BOOK_P15_FAN) ? 25000U : 8000U;
        g_ec.handoff_watchdog_rem_ms = tmo;
        return 0U;
    }
    case PARA_EC_OP_OS_COMMIT_OK:
        g_ec.handoff_watchdog_rem_ms = 0U;
        g_ec.backlight_handoff_hold = 0U;
        g_ec.os_committed = 1U;
        g_ec.boot_strikes = 0U;
        if (g_ec.boot_latch == PARA_EC_BOOT_WATCHDOG_TRIP) {
            g_ec.boot_latch = PARA_EC_BOOT_NORMAL;
            (void)ec_nvram_commit();
        }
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
