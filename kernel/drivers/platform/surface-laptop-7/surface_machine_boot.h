#ifndef A20_SURFACE_MACHINE_BOOT_H
#define A20_SURFACE_MACHINE_BOOT_H

/* Romulus13 boot layout.  The generic aarch64-efi board includes this header
 * when MACHINE_PROFILE=surface-laptop-7; the machine_profile still owns all
 * runtime devices and resource publication. */
#define ARM_PC_RAM_BASE 0x80000000
#define ARM_PC_RAM_END 0xc0000000
#define ARM_PC_KERNEL_BASE 0xa0200000
/* Romulus13 hamoa.dtsi reserved-memory entry shared with the AOP. */
#define SURFACE_AOP_CMD_DB_BASE 0x81c60000
#define SURFACE_AOP_CMD_DB_SIZE 0x20000
/* Romulus DRAM has a second low slot and a separate 14 GiB high bank.
 * Only UEFI-reclaimable pages within the windows become allocator RAM. */
#define SURFACE_LOW_RAM_END 0x100000000ULL
#define SURFACE_HIGH_RAM_BASE 0x880000000ULL
#define SURFACE_HIGH_RAM_END 0xc00000000ULL
#define ARM_PC_GICD 0x17000000
#define ARM_PC_GICR 0x17080000

#define ARM_PC_GICR_SIZE 0x300000UL
#define ARM_PC_GICR_STRIDE 0x40000UL

#define AARCH64_BOOT_CUSTOM_LAYOUT 1
#define AARCH64_BOOT_RAM_SLOT (ARM_PC_RAM_BASE >> 30)
#define AARCH64_BOOT_RAM_BLOCK (0x0040000000000705 | ARM_PC_RAM_BASE)
#define AARCH64_BOOT_DEVICE_SLOT 0
#define AARCH64_BOOT_DEVICE_BLOCK 0x0060000000000401
/* The firmware GOP window is mapped separately at 4 KiB granularity. */
#define AARCH64_BOOT_SCANOUT_SLOT 3

#define AARCH64_BOOT_UEFI 1
#define A64_UEFI_RAM_BASE ARM_PC_RAM_BASE
#define A64_UEFI_RAM_END ARM_PC_RAM_END
#define A64_UEFI_SURFACE 1

#ifdef CONFIG_RAMFS_DISTRO
/* Linux desktop software uses user W|X mappings for JIT code and libffi.
 * Kernel text and data still get explicit, disjoint page permissions. */
#define AARCH64_BOOT_USER_WX_POLICY 1
#endif

#endif
