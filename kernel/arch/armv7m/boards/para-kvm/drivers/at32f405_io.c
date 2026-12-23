#ifdef CONFIG_BOARD_PARA_KVM

#include "board.h"
#include "board_config.h"
#include "drivers/at32f405_io.h"

#define MMIO32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define NVIC_ISER(irq) MMIO32(0xE000E100UL + ((irq) / 32U) * 4U)

/* AT32F405 CRM & GPIO registers */
#define CRM_AHBEN1           MMIO32(AT32F405_CRM_BASE + 0x30UL)
#define CRM_AHBEN2           MMIO32(AT32F405_CRM_BASE + 0x34UL)
#define CRM_APB1EN           MMIO32(AT32F405_CRM_BASE + 0x40UL)
#define CRM_APB2EN           MMIO32(AT32F405_CRM_BASE + 0x44UL)

#define GPIOA_CFGR           MMIO32(AT32F405_GPIOA_BASE + 0x00UL)
#define GPIOA_MUXL           MMIO32(AT32F405_GPIOA_BASE + 0x20UL)
#define GPIOA_MUXH           MMIO32(AT32F405_GPIOA_BASE + 0x24UL)

/* AT32F405 USART registers (RM_AT32F402_405 Section 18.5) */
#define USART_STS(b)         MMIO32((b) + 0x00UL)
#define USART_DT(b)          MMIO32((b) + 0x04UL)
#define USART_BAUDR(b)       MMIO32((b) + 0x08UL)
#define USART_CTRL1(b)       MMIO32((b) + 0x0CUL)

#define USART_STS_FERR       (1U << 1)
#define USART_STS_NERR       (1U << 2)
#define USART_STS_ROERR      (1U << 3)
#define USART_STS_RDBF       (1U << 5)
#define USART_STS_TDC        (1U << 6)
#define USART_STS_TDBE       (1U << 7)

#define USART_CTRL1_REN      (1U << 2)
#define USART_CTRL1_TEN      (1U << 3)
#define USART_CTRL1_RDBFIEN  (1U << 5)
#define USART_CTRL1_UEN      (1U << 13)

/* DesignWare DWC2-style OTGHS / OTGFS1 registers on AT32F405 */
#define OTG_GAHBCFG(b)       MMIO32((b) + 0x008UL)
#define OTG_GUSBCFG(b)       MMIO32((b) + 0x00CUL)
#define OTG_GRSTCTL(b)       MMIO32((b) + 0x010UL)
#define OTG_GINTSTS(b)       MMIO32((b) + 0x014UL)
#define OTG_GINTMSK(b)       MMIO32((b) + 0x018UL)
#define OTG_GRXSTSP(b)       MMIO32((b) + 0x020UL)
#define OTG_GRXFSIZ(b)       MMIO32((b) + 0x024UL)
#define OTG_GNPTXFSIZ(b)     MMIO32((b) + 0x028UL)
#define OTG_GCCFG(b)         MMIO32((b) + 0x038UL)
#define OTG_DIEPTXF1(b)      MMIO32((b) + 0x104UL)
#define OTG_DIEPTXF2(b)      MMIO32((b) + 0x108UL)
#define OTG_DCFG(b)          MMIO32((b) + 0x800UL)
#define OTG_DCTL(b)          MMIO32((b) + 0x804UL)
#define OTG_DIEPCTL1(b)      MMIO32((b) + 0x920UL)
#define OTG_DIEPTSIZ1(b)     MMIO32((b) + 0x930UL)
#define OTG_DIEPCTL2(b)      MMIO32((b) + 0x940UL)
#define OTG_DIEPTSIZ2(b)     MMIO32((b) + 0x950UL)
#define OTG_FIFO(b, ep)      MMIO32((b) + 0x1000UL + ((uint32_t)(ep) * 0x1000UL))

/* ADC1 registers (PA0 = ADC1_IN0: TGT_VBUS isolated 100k / 47k sense divider) */
#define ADC1_STS             MMIO32(AT32F405_ADC1_BASE + 0x00UL)
#define ADC1_CTRL2           MMIO32(AT32F405_ADC1_BASE + 0x08UL)
#define ADC1_OSQ3            MMIO32(AT32F405_ADC1_BASE + 0x34UL)
#define ADC1_ODT             MMIO32(AT32F405_ADC1_BASE + 0x4CUL)

static at32f405_uart_info_t g_uart_info[2];
static uint32_t g_hs_rx_word;
static uint8_t  g_hs_rx_rem;
static uint8_t  g_last_kbd_leds;

static uintptr_t uart_base(at32f405_uart_port_t port)
{
    return (port == AT32F405_UART_CONSOLE1) ? AT32F405_USART1_BASE : AT32F405_USART2_BASE;
}

int at32f405_uart_init(at32f405_uart_port_t port, uint32_t baud, int enable_rx_irq)
{
    if (baud == 0U || (unsigned)port > 1U)
        return -1;

    CRM_AHBEN1 |= (1U << 0); /* GPIOA */
    uint32_t clk_hz;
    uint32_t irq;
    if (port == AT32F405_UART_CONSOLE1) {
        CRM_APB2EN |= (1U << 4); /* USART1EN */
        /* PA9 (TX) / PA10 (RX) -> MUX 7 */
        GPIOA_CFGR = (GPIOA_CFGR & ~((3U << 18) | (3U << 20))) | (2U << 18) | (2U << 20);
        GPIOA_MUXH = (GPIOA_MUXH & ~((0xFU << 4) | (0xFU << 8))) | (7U << 4) | (7U << 8);
        clk_hz = para_kvm_pclk2_hz();
        irq = ARMV7M_CONSOLE_UART_IRQ;
    } else {
        CRM_APB1EN |= (1U << 17); /* USART2EN */
        /* PA2 (TX -> SBU1) / PA3 (RX <- SBU2) -> MUX 7 */
        GPIOA_CFGR = (GPIOA_CFGR & ~((3U << 4) | (3U << 6))) | (2U << 4) | (2U << 6);
        GPIOA_MUXL = (GPIOA_MUXL & ~((0xFU << 8) | (0xFU << 12))) | (7U << 8) | (7U << 12);
        clk_hz = para_kvm_pclk1_hz();
        irq = PARA_KVM_SBU_UART_IRQ;
    }

    uintptr_t base = uart_base(port);
    USART_CTRL1(base) = 0U;
    uint32_t div = (clk_hz + (baud / 2U)) / baud;
    if (div < 16U)
        div = 16U;
    USART_BAUDR(base) = div;

    g_uart_info[port].clock_hz = clk_hz;
    g_uart_info[port].requested_baud = baud;
    g_uart_info[port].divider = div;
    g_uart_info[port].actual_baud = clk_hz / div;

    uint32_t ctrl1 = USART_CTRL1_UEN | USART_CTRL1_TEN | USART_CTRL1_REN;
    if (enable_rx_irq) {
        ctrl1 |= USART_CTRL1_RDBFIEN;
        NVIC_ISER(irq) = 1UL << (irq % 32U);
    }
    USART_CTRL1(base) = ctrl1;
    return 0;
}

int at32f405_uart_send_byte(at32f405_uart_port_t port, uint8_t byte, uint32_t spin_limit)
{
    uintptr_t base = uart_base(port);
    while (!(USART_STS(base) & USART_STS_TDBE)) {
        if (spin_limit-- == 0U)
            return -1;
    }
    USART_DT(base) = byte;
    return 0;
}

int at32f405_uart_poll_byte(at32f405_uart_port_t port, uint8_t *out)
{
    uintptr_t base = uart_base(port);
    uint32_t sts = USART_STS(base);
    if (sts & (USART_STS_FERR | USART_STS_NERR | USART_STS_ROERR)) {
        (void)USART_DT(base);
        g_uart_info[port].error_count++;
        return -1;
    }
    if (!(sts & USART_STS_RDBF))
        return 0;
    *out = (uint8_t)(USART_DT(base) & 0xFFU);
    return 1;
}

int at32f405_uart_wait_tx_complete(at32f405_uart_port_t port, uint32_t spin_limit)
{
    uintptr_t base = uart_base(port);
    while (!(USART_STS(base) & USART_STS_TDC)) {
        if (spin_limit-- == 0U)
            return -1;
    }
    return 0;
}

const at32f405_uart_info_t *at32f405_uart_get_info(at32f405_uart_port_t port)
{
    return &g_uart_info[(unsigned)port <= 1U ? (unsigned)port : 0U];
}

int at32f405_otghs_init(void)
{
    CRM_AHBEN1 |= (1U << 29); /* OTGHSEN */
    /* Force Device mode + activate internal 480 Mbps High-Speed UTMI+ PHY (LP_MODE=0, PWRDOWN=1) */
    OTG_GUSBCFG(AT32F405_OTGHS_BASE) = (1U << 30) | (9U << 10);
    OTG_GCCFG(AT32F405_OTGHS_BASE)   = (1U << 16) | (1U << 21); /* PWRDOWN=1, NOVBUSSENS=1 */
    OTG_GRXFSIZ(AT32F405_OTGHS_BASE) = 256U;
    OTG_GNPTXFSIZ(AT32F405_OTGHS_BASE) = (128U << 16) | 256U;
    OTG_DIEPTXF1(AT32F405_OTGHS_BASE)  = (256U << 16) | 384U;
    OTG_DCFG(AT32F405_OTGHS_BASE)    = 0U; /* High-Speed 480 Mbps device speed = 00b */
    OTG_DCTL(AT32F405_OTGHS_BASE)   &= ~(1U << 1); /* Clear soft-disconnect */
    OTG_GINTMSK(AT32F405_OTGHS_BASE) = (1U << 4) | (1U << 12) | (1U << 13); /* RXFLVL | USBRST | ENUMDNE */
    OTG_GAHBCFG(AT32F405_OTGHS_BASE) |= 1U; /* GINTMSK global enable */
    NVIC_ISER(PARA_KVM_OTGHS_IRQ) = 1UL << (PARA_KVM_OTGHS_IRQ % 32U);
    g_hs_rx_rem = 0U;
    return 0;
}

int at32f405_otghs_send_byte(uint8_t byte, uint32_t spin_limit)
{
    while ((OTG_GRSTCTL(AT32F405_OTGHS_BASE) & (1U << 31)) == 0U && spin_limit > 0U) {
        spin_limit--;
        break;
    }
    OTG_DIEPTSIZ1(AT32F405_OTGHS_BASE) = (1U << 19) | 1U;
    OTG_DIEPCTL1(AT32F405_OTGHS_BASE)  = (1U << 31) | (1U << 26) | (2U << 18) | (1U << 15) | 512U;
    OTG_FIFO(AT32F405_OTGHS_BASE, 1U)  = (uint32_t)byte;
    return 0;
}

int at32f405_otghs_poll_byte(uint8_t *out)
{
    if (g_hs_rx_rem > 0U) {
        *out = (uint8_t)(g_hs_rx_word & 0xFFU);
        g_hs_rx_word >>= 8;
        g_hs_rx_rem--;
        return 1;
    }
    if (!(OTG_GINTSTS(AT32F405_OTGHS_BASE) & (1U << 4))) /* RXFLVL */
        return 0;
    uint32_t st = OTG_GRXSTSP(AT32F405_OTGHS_BASE);
    uint32_t bcnt = (st >> 4) & 0x7FFU;
    uint32_t pktsts = (st >> 17) & 0xFU;
    if (pktsts != 2U || bcnt == 0U)
        return 0;
    g_hs_rx_word = OTG_FIFO(AT32F405_OTGHS_BASE, 0U);
    *out = (uint8_t)(g_hs_rx_word & 0xFFU);
    g_hs_rx_word >>= 8;
    g_hs_rx_rem = (bcnt > 4U) ? 3U : (uint8_t)(bcnt - 1U);
    return 1;
}

int at32f405_otgfs1_init_composite_kvm(void)
{
    CRM_AHBEN2 |= (1U << 7); /* OTGFS1EN */
    /* Force Device mode on integrated 12 Mbps Full-Speed PHY (PA11/PA12 -> J_HID_OUT)
     * NOTE: NOVBUSSENS=1 so target VBUS is NEVER tied to MCU rail; PA0 senses TGT_VBUS safely! */
    OTG_GUSBCFG(AT32F405_OTGFS1_BASE) = (1U << 30) | (1U << 6) | (9U << 10);
    OTG_GCCFG(AT32F405_OTGFS1_BASE)   = (1U << 16) | (1U << 21);
    OTG_GRXFSIZ(AT32F405_OTGFS1_BASE) = 128U;
    OTG_GNPTXFSIZ(AT32F405_OTGFS1_BASE) = (64U << 16) | 128U;
    OTG_DIEPTXF1(AT32F405_OTGFS1_BASE)  = (64U << 16) | 192U;  /* EP1 IN: BIOS Boot Keyboard + Mouse */
    OTG_DIEPTXF2(AT32F405_OTGFS1_BASE)  = (128U << 16) | 256U; /* EP2 IN: Read-Only Virtual CD-ROM MSC */
    OTG_DCFG(AT32F405_OTGFS1_BASE)    = 3U; /* Full-Speed 12 Mbps internal PHY */
    OTG_DCTL(AT32F405_OTGFS1_BASE)   &= ~(1U << 1);
    OTG_GINTMSK(AT32F405_OTGFS1_BASE) = (1U << 4) | (1U << 12) | (1U << 13);
    OTG_GAHBCFG(AT32F405_OTGFS1_BASE) |= 1U;
    NVIC_ISER(PARA_KVM_OTGFS1_IRQ) = 1UL << (PARA_KVM_OTGFS1_IRQ % 32U);
    return 0;
}

int at32f405_otgfs1_submit_kbd_boot_report(uint8_t modifiers, const uint8_t keys[6])
{
    uint32_t w0 = (uint32_t)modifiers |
                  ((uint32_t)keys[0] << 16) |
                  ((uint32_t)keys[1] << 24);
    uint32_t w1 = (uint32_t)keys[2] |
                  ((uint32_t)keys[3] << 8) |
                  ((uint32_t)keys[4] << 16) |
                  ((uint32_t)keys[5] << 24);
    OTG_DIEPTSIZ1(AT32F405_OTGFS1_BASE) = (1U << 19) | 8U;
    OTG_DIEPCTL1(AT32F405_OTGFS1_BASE)  = (1U << 31) | (1U << 26) | (3U << 18) | (1U << 15) | 8U;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 1U)  = w0;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 1U)  = w1;
    return 0;
}

int at32f405_otgfs1_submit_mouse_report(uint8_t buttons, int16_t x, int16_t y,
                                        int8_t wheel, int absolute_mode)
{
    uint8_t mode_tag = absolute_mode ? 2U : 1U;
    uint32_t w0 = (uint32_t)mode_tag |
                  ((uint32_t)buttons << 8) |
                  ((uint32_t)(uint16_t)x << 16);
    uint32_t w1 = (uint32_t)(uint16_t)y |
                  ((uint32_t)(uint8_t)wheel << 16);
    OTG_DIEPTSIZ1(AT32F405_OTGFS1_BASE) = (1U << 19) | 7U;
    OTG_DIEPCTL1(AT32F405_OTGFS1_BASE)  = (1U << 31) | (1U << 26) | (3U << 18) | (1U << 15) | 8U;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 1U)  = w0;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 1U)  = w1;
    return 0;
}

uint8_t at32f405_otgfs1_poll_kbd_leds(void)
{
    return g_last_kbd_leds;
}

int at32f405_otgfs1_poll_msc_cdb(uint8_t cdb_out[16], uint32_t *tag_out)
{
    if (!(OTG_GINTSTS(AT32F405_OTGFS1_BASE) & (1U << 4)))
        return 0;
    uint32_t st = OTG_GRXSTSP(AT32F405_OTGFS1_BASE);
    uint32_t ep = st & 0xFU;
    uint32_t bcnt = (st >> 4) & 0x7FFU;
    if (ep == 0U && bcnt == 1U) {
        g_last_kbd_leds = (uint8_t)(OTG_FIFO(AT32F405_OTGFS1_BASE, 0U) & 0x07U);
        return 0;
    }
    if (ep != 2U || bcnt < 31U) /* USB MSC CBW = 31 bytes ('USBC') */
        return 0;
    uint32_t w[8];
    for (unsigned i = 0; i < 8U; i++)
        w[i] = OTG_FIFO(AT32F405_OTGFS1_BASE, 0U);
    if (w[0] != 0x43425355UL) /* "USBC" CBW signature */
        return 0;
    *tag_out = w[1];
    const uint8_t *raw = (const uint8_t *)w;
    for (unsigned i = 0; i < 16U; i++)
        cdb_out[i] = raw[15U + i];
    return 1;
}

int at32f405_otgfs1_complete_msc_csw(uint32_t tag, uint8_t csw_status,
                                     uint8_t sense_key, uint16_t asc)
{
    (void)sense_key;
    (void)asc;
    /* 13-byte USB Mass Storage CSW ('USBS', tag, residue=0, status) */
    OTG_DIEPTSIZ2(AT32F405_OTGFS1_BASE) = (1U << 19) | 13U;
    OTG_DIEPCTL2(AT32F405_OTGFS1_BASE)  = (1U << 31) | (1U << 26) | (2U << 18) | (1U << 15) | 64U;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 2U)  = 0x53425355UL; /* "USBS" */
    OTG_FIFO(AT32F405_OTGFS1_BASE, 2U)  = tag;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 2U)  = 0U;
    OTG_FIFO(AT32F405_OTGFS1_BASE, 2U)  = (uint32_t)csw_status;
    return 0;
}

void at32f405_adc_init(void)
{
    CRM_AHBEN1 |= (1U << 0);  /* GPIOA */
    CRM_APB2EN |= (1U << 8);  /* ADC1EN */
    GPIOA_CFGR |= 3U;         /* PA0 analog mode (TGT_VSENSE = TGT_VBUS * 47 / 147) */
    ADC1_OSQ3   = 0U;         /* Channel 0 = PA0 */
    ADC1_CTRL2  = 1U;         /* ADCEN = 1 */
}

uint32_t at32f405_read_target_vbus_mv(void)
{
    /* Trigger software conversion (SWSTRT = bit 30 in CTRL2), bounded wait */
    ADC1_CTRL2 |= (1U << 30) | 1U;
    for (uint32_t spin = 0; spin < 4096U; spin++) {
        if (ADC1_STS & (1U << 1)) /* OCCE */
            break;
    }
    uint32_t raw12 = ADC1_ODT & 0x0FFFU;
    /* V_sense = raw12 * 3300 / 4095; TGT_VBUS = V_sense * (100k + 47k) / 47k = V_sense * 147 / 47 */
    uint32_t vsense_mv = (raw12 * 3300U) / 4095U;
    return (vsense_mv * 147U) / 47U;
}

#endif /* CONFIG_BOARD_PARA_KVM */
