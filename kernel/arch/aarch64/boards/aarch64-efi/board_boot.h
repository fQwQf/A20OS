#pragma once
/* Generic AArch64 UEFI platform.  The loader derives RAM from the UEFI memory
 * map; these are only the link/load window and the fallback boot mapping.
 *
 * A machine profile may supply a different physical boot layout (for example
 * X1E80100's 0x80000000 RAM base and 0xa0200000 load address).  Device
 * resources remain runtime machine_profile data; this build-time selection
 * only fixes what the linked image and the UEFI loader must agree on. */
#ifdef CONFIG_MACHINE_SURFACE_LAPTOP_7
#include "surface_machine_boot.h"
#else
#define AARCH64_BOOT_UEFI 1
#define A64_UEFI_RAM_BASE 0x40000000ULL
#define A64_UEFI_RAM_END  0xc0000000ULL
#define ARM_PC_RAM_BASE 0x40000000ULL
#define ARM_PC_RAM_END  0xc0000000ULL
#define ARM_PC_KERNEL_BASE 0x40200000ULL
#endif
