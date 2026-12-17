#ifndef _AARCH64_BOOT_CONFIG_H
#define _AARCH64_BOOT_CONFIG_H
/* Optional assembler-safe board overrides. Existing virt and VBox boot
 * layouts retain their defaults. Slots describe 1-GiB L1 blocks. */
#if __has_include("board_boot.h")
#include "board_boot.h"
#endif
#ifndef AARCH64_BOOT_NORMALIZE_EL
#define AARCH64_BOOT_NORMALIZE_EL 1
#endif
#ifndef AARCH64_BOOT_IMAGE_HEADER
#define AARCH64_BOOT_IMAGE_HEADER 0
#endif
#ifndef AARCH64_BOOT_IMAGE_FLAGS
#define AARCH64_BOOT_IMAGE_FLAGS 2 /* LE, 4KiB pages, load near RAM base. */
#endif
#ifndef AARCH64_BOOT_CUSTOM_LAYOUT
#define AARCH64_BOOT_CUSTOM_LAYOUT 0
#endif
#ifdef CONFIG_BOARD_VIRTUALBOX_AARCH64
#define AARCH64_BOOT_UEFI 1
#endif
#ifndef AARCH64_BOOT_USER_WX_POLICY
#ifdef CONFIG_BOARD_QEMU_VIRT_AARCH64
/* Defer EL0 W^X enforcement to the kernel's software policy (mm/wx_policy.rs,
 * a20.wx=off|strip|deny) rather than forcing hardware SCTLR_EL1.WXN=1, so EL0
 * JIT runtimes (V8, LLVMpipe, FEX-Emu) work consistently with x86_64/riscv64
 * and surface-laptop-7. Kernel text/rodata/data/dmap still receive explicit
 * disjoint PXN/UXN page permissions in arch_kernel_wx_finalize(). Override
 * with -DAARCH64_BOOT_USER_WX_POLICY=0 to force hardware WXN=1. */
#define AARCH64_BOOT_USER_WX_POLICY 1
#else
#define AARCH64_BOOT_USER_WX_POLICY 0
#endif
#endif
#endif
