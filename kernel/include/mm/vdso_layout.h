/*
 * vDSO fixed user-VA layout across MMU architectures (x86_64 47-bit, AArch64
 * 39-bit, and low-4 GiB fallback for riscv64/loongarch64/32-bit ports).
 *
 * Keep this header preprocessor-only: it is shared by kernel C and the
 * user-space vDSO assembly image.  The vDSO area sits below the lowest
 * address reachable by an 8 MiB user stack.  One page is reserved between
 * the vvar page and the stack limit so stack growth can never consume a
 * vDSO mapping.
 */
#ifndef _MM_VDSO_LAYOUT_H
#define _MM_VDSO_LAYOUT_H

#define A20_VDSO_MAX_PAGES 4
#if defined(CONFIG_X86_64) || defined(__x86_64__)
#define A20_VDSO_VA        0x7FFFFF7F8000
#define A20_VVAR_VA        0x7FFFFF7FD000
#elif (defined(CONFIG_AARCH64) || defined(__aarch64__)) && !defined(CONFIG_NOMMU)
#define A20_VDSO_VA        0x7FFF7F8000
#define A20_VVAR_VA        0x7FFF7FD000
#else
#define A20_VDSO_VA        0x3F7F9000
#define A20_VVAR_VA        0x3F7FE000
#endif

#endif
