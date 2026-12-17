#ifndef _MM_USER_LAYOUT_H
#define _MM_USER_LAYOUT_H

/*
 * User virtual-address layout.
 *
 * These used to be defined inline in core/consts.h as a single global set.  That
 * was accurate for as long as every architecture placed its user space in the
 * bottom 4 GiB, and it stopped being accurate the moment any of them did not:
 * aarch64 and x86_64 have 48-bit virtual addresses, LoongArch can do LA57, and
 * a port that wanted to use them was silently limited to the low 4 GiB with no
 * place to say so.
 *
 * The layout is per-architecture now.  x86_64 uses a 47-bit user VA layout and
 * AArch64 (with MMU) uses a 39-bit (512 GiB) user VA layout; other ports still
 * fall back to the verified low-4 GiB defaults below.  Moving any port's layout
 * is a behaviour change that must be paired with its USER_VA_LIMIT and vDSO
 * placement in mm/vdso_layout.h.
 *
 * ARCH_PT_USER_START / ARCH_PT_USER_END in each arch's page_table.h are the other
 * half of this contract: they are page-table indices bounding the user half of
 * the address space, while the constants here are the addresses handed out
 * inside it.  A 48-bit port changes both.
 */

#include "core/types.h"

#ifdef CONFIG_X86_64
#define USER_MMAP_BASE        0x600000000000UL
#define USER_INTERP_BASE      0x700001000000UL
#define USER_STACK_LIMIT      0x7FFFFFFFE000UL
#define USER_STACK_FLOOR_ADDR 0x7FFFFF7FF000UL
#define USER_TLS_ADDR         0x7FFFFE000000UL
#define USER_DYN_ADDR         0x555555550000UL
#elif defined(CONFIG_AARCH64) && !defined(CONFIG_NOMMU)
/* Full 39-bit (512 GiB) user VA inside L0[0] below PAGE_OFFSET (0x80_0000_0000),
 * leaving 0..341 GiB free for WoW64 (<4 GiB), PE64 (0x140000000), and FEX JIT. */
#define USER_DYN_ADDR         0x0000005555550000UL
#define USER_MMAP_BASE        0x0000006000000000UL
#define USER_INTERP_BASE      0x0000007001000000UL
#define USER_TLS_ADDR         0x0000007EFE000000UL
#define USER_STACK_FLOOR_ADDR 0x0000007FFF7FF000UL
#define USER_STACK_LIMIT      0x0000007FFFFFE000UL
#endif

/* mmap() picks addresses starting at or above this (below USER_INTERP_BASE on
 * x86_64 and AArch64 so the dynamic loader sits near the top of user space,
 * and above the low-4 GiB interpreter on fallback architectures). */
#ifndef USER_MMAP_BASE
#define USER_MMAP_BASE     0x60000000UL
#endif
#define MMAP_BASE_ADDR      USER_MMAP_BASE

/* First address a PIE interpreter is loaded at. */
#ifndef USER_INTERP_BASE
#define USER_INTERP_BASE    0x40000000UL
#endif
#define INTERP_BASE_ADDR    USER_INTERP_BASE

/* Lowest address a user thread's stack may reach.  Eight MiB of headroom below
 * the top is what an 8 MiB stack occupies; growth stops here rather than running
 * into the vDSO area pinned just below. */
#ifndef USER_STACK_LIMIT
#define USER_STACK_LIMIT    0x3FFFF000UL
#endif
#define USER_STACK_TOP      USER_STACK_LIMIT

/* Floor for stack growth and stack randomisation.  The vDSO and vvar pages sit
 * immediately below this (see mm/vdso_layout.h) and neither the stack VMA nor
 * stack growth may cross into them. */
#ifndef USER_STACK_FLOOR_ADDR
#define USER_STACK_FLOOR_ADDR 0x3F800000UL
#endif
#define USER_STACK_FLOOR    USER_STACK_FLOOR_ADDR

/* Thread-local storage block. */
#ifndef USER_TLS_ADDR
#define USER_TLS_ADDR       0x3E000000UL
#endif
#define USER_TLS_BASE       USER_TLS_ADDR

/* Base for the loader's own mappings when relocating a non-PIE executable. */
#ifndef USER_DYN_ADDR
#define USER_DYN_ADDR       0x10000UL
#endif
#define USER_DYN_BASE       USER_DYN_ADDR

/*
 * Related header: A20_VDSO_VA and A20_VVAR_VA live in mm/vdso_layout.h.
 *
 * kernel/include/mm/vdso_layout.h is kept preprocessor-only because user-space
 * vDSO assembly images include it directly and cannot pull in core/types.h.
 * Ports that raise USER_STACK_FLOOR_ADDR (such as x86_64 and AArch64) define
 * matching high vDSO/vvar addresses in mm/vdso_layout.h immediately below their
 * stack floor.
 */

#endif /* _MM_USER_LAYOUT_H */