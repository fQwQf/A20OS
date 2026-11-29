#ifndef A20_AARCH64_EFI_PLATFORM_H
#define A20_AARCH64_EFI_PLATFORM_H
#include "board_boot.h"

#define PHYS_MEMORY_BASE ARM_PC_RAM_BASE
#define PHYS_MEMORY_END ARM_PC_RAM_END
#define KERNEL_ENTRY ARM_PC_KERNEL_BASE
#ifdef CONFIG_MACHINE_SURFACE_LAPTOP_7
/* X1E80100 fallbacks; ACPI MADT normally supplies the same values. */
#define GICD_BASE (ARM_PC_GICD + PAGE_OFFSET)
#define GICR_BASE (ARM_PC_GICR + PAGE_OFFSET)
#define GICR_SIZE ARM_PC_GICR_SIZE
#define GICR_STRIDE ARM_PC_GICR_STRIDE
#define UART0_IRQ (-1)
#else
/* Fallbacks for firmware that publishes no ACPI GIC records (QEMU virt). */
#define GICD_BASE (0x08000000UL + PAGE_OFFSET)
#define GICR_BASE (0x080a0000UL + PAGE_OFFSET)
#define GICR_SIZE 0x00800000UL
#define GICR_STRIDE 0x00020000UL
#define UART0_BASE (0x09000000UL + PAGE_OFFSET)
#define UART0_IRQ 33U
#endif
#define CONFIG_AARCH64_GICV3 1
#define AARCH64_PSCI_USE_SMC 1
#define AARCH64_TIMER_USE_VIRTUAL 1
#define ARCH_TIMER_BOOT_MONOTONIC 1
#define IRQ_S_TIMER 27U
uint64_t aarch64_timer_freq(void);
#define ARCH_TIMER_FREQ aarch64_timer_freq()
#endif
