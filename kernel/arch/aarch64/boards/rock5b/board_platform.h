#ifndef _ROCK5B_PLATFORM_H
#define _ROCK5B_PLATFORM_H

/* The initial map covers the first GiB. Exclude BL31 and SCMI low memory. */
#define PHYS_MEMORY_BASE 0x00200000UL
#define PHYS_MEMORY_END 0x40000000UL
#define KERNEL_ENTRY 0x02080000UL

#define UART0_BASE (PAGE_OFFSET + 0xfeb50000UL)
#define UART0_IRQ (32U + 333U)
#define CONFIG_AARCH64_GICV3 1
#define GICD_BASE (PAGE_OFFSET + 0xfe600000UL)
#define GICC_BASE 0UL
uint64_t rock5b_gicr_base(void);
#define GICR_BASE rock5b_gicr_base()

#define AARCH64_PSCI_USE_SMC 1
uint64_t aarch64_timer_freq(void);
#define ARCH_TIMER_FREQ aarch64_timer_freq()

#endif
