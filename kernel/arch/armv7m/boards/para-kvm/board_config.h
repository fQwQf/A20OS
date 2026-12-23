#ifndef _PARA_KVM_BOARD_CONFIG_H
#define _PARA_KVM_BOARD_CONFIG_H

/*
 * Para Hub KVM (32.00 x 46.00 x 10.50 mm, 4L ENIG Smart Edge BIOS/IP-KVM Capsule)
 * Target MCU: Artery AT32F405KCU7-4 (QFN-32 4x4 mm, LCSC C5358864, 216 MHz ARMv7E-M Cortex-M4F)
 * Memory geometry: 256 KiB Flash (128 x 2 KiB sectors), 96 KiB main SRAM (+ 4 KiB OTG FIFO).
 * Dual on-chip USB 2.0 PHYs (zero external USB hub or ULPI chip):
 *   - OTGHS  (0x40040000, PB14/PB15, integrated 480 Mbps High-Speed PHY) -> J_CONSOLE D+/D-
 *   - OTGFS1 (0x50000000, PA11/PA12, integrated  12 Mbps Full-Speed PHY) -> J_HID_OUT Target USB
 * Target sideband:
 *   - PA0 (ADC1_IN0)      : TGT_VBUS isolated 100k/47k voltage sense (0 mA reverse backfeed)
 *   - PA2/PA3 (USART2)    : J_HID_OUT SBU1/SBU2 target serial console / kernel panic capture
 *   - PB0 (GPIO_ATX_OPTO) : EL357N-G 3.75 kV photocoupler open-collector ATX Power/Reset pulse
 *   - PB1 (GPIO_HD_LOCK)  : MacroSilicon MS2130 HDMI TMDS clock lock status sense
 *   - PB8 (GPIO_CAP_LED)  : Front Console Cap green capture/cluster status LED (D_CAP)
 */
#ifndef STM32_FLASH_KB
#define STM32_FLASH_KB 256
#endif

#ifndef STM32_RAM_KB
#define STM32_RAM_KB 96
#endif

#define ARMV7M_FLASH_BASE           0x08000000UL
#define ARMV7M_RAM_BASE             0x20000000UL

/* AT32F402/405 peripheral register bases (RM_AT32F402_405 Section 2.2) */
#define AT32F405_USART2_BASE        0x40004400UL
#define AT32F405_PWC_BASE           0x40007000UL
#define AT32F405_USART1_BASE        0x40011000UL
#define AT32F405_ADC1_BASE          0x40012000UL
#define AT32F405_GPIOA_BASE         0x40020000UL
#define AT32F405_GPIOB_BASE         0x40020400UL
#define AT32F405_CRM_BASE           0x40021000UL
#define AT32F405_FLASH_CTRL_BASE    0x40022000UL
#define AT32F405_OTGHS_BASE         0x40040000UL
#define AT32F405_OTGFS1_BASE        0x50000000UL

/* Factory 96-bit UID & Flash capacity signature registers */
#define AT32F405_FLASHSIZE_REG      0x1FFFF7E0UL
#define AT32F405_UID_BASE           0x1FFFF7E8UL
#define AT32F405_FLASH_SECTOR_BYTES 2048U

/* Interrupt assignments */
#define ARMV7M_CONSOLE_UART_BASE    AT32F405_USART1_BASE
#define ARMV7M_CONSOLE_UART_IRQ     37U
#define PARA_KVM_SBU_UART_BASE      AT32F405_USART2_BASE
#define PARA_KVM_SBU_UART_IRQ       38U
#define PARA_KVM_OTGFS1_IRQ         67U
#define PARA_KVM_OTGHS_IRQ          77U

#endif /* _PARA_KVM_BOARD_CONFIG_H */
