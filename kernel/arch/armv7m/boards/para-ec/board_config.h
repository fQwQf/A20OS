#ifndef _PARA_EC_BOARD_CONFIG_H
#define _PARA_EC_BOARD_CONFIG_H

/*
 * Para Book Lite (A14, RK3588 Fanless VC) & Para Book (P15, CIX P1 CD8180 Dual-Fan) EC
 * Target MCU: STMicroelectronics STM32G431GBU6 (UFQFPN-28 4x4 mm, LCSC C529463, 170 MHz Cortex-M4F)
 * Memory geometry: 128 KiB single-bank ECC Flash (64 x 2 KiB pages), 32 KiB SRAM.
 * Pinout compatibility: Drop-in UFQFPN-28 (4x4 mm) upgrade over STM32G071GBU6N (C529336)
 * on Para_Lib:QFN28_4x4mm_P0p4_EP with zero PCB trace or footprint modification.
 */
#ifndef STM32_FLASH_KB
#define STM32_FLASH_KB 128
#endif

#ifndef STM32_RAM_KB
#define STM32_RAM_KB 32
#endif

/* STM32G4xx memory map & peripheral register bases (RM0440 Section 2.2.2) */
#define ARMV7M_FLASH_BASE          0x08000000UL
#define ARMV7M_RAM_BASE            0x20000000UL

#define STM32G4_TIM2_BASE          0x40000000UL
#define STM32G4_USART2_BASE        0x40004400UL
#define STM32G4_I2C1_BASE          0x40005400UL
#define STM32G4_PWR_BASE           0x40007000UL
#define STM32G4_SYSCFG_BASE        0x40010000UL
#define STM32G4_TIM1_BASE          0x40012C00UL
#define STM32G4_USART1_BASE        0x40013800UL
#define STM32G4_RCC_BASE           0x40021000UL
#define STM32G4_FLASH_CONTROL_BASE 0x40022000UL

#define STM32G4_GPIOA_BASE         0x48000000UL
#define STM32G4_GPIOB_BASE         0x48000400UL
#define STM32G4_GPIOC_BASE         0x48000800UL

/* STM32G4xx factory OTP device electronic signature (RM0440 Section 47.1) */
#define STM32G4_UID_BASE           0x1FFF7590UL
#define STM32G4_FLASHSIZE_REG      0x1FFF75E0UL
#define STM32G4_FLASH_PAGE_BYTES   2048U

/* Console on USART1 (PA9 TX / PA10 RX, AF7), A20OS SLIP Leaf on USART2 (PA2/PA3, AF7) */
#define ARMV7M_CONSOLE_UART_BASE   STM32G4_USART1_BASE
#define ARMV7M_CONSOLE_UART_IRQ    37U
#define PARA_EC_CLUSTER_UART_BASE  STM32G4_USART2_BASE
#define PARA_EC_CLUSTER_UART_IRQ   38U

#endif /* _PARA_EC_BOARD_CONFIG_H */
