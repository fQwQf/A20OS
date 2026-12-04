/*
 * A20OS kernel entry point for AArch64 (QEMU virt, EL1).
 *
 * QEMU loads the ELF segments at their LMA (physical address) and starts the
 * CPU in EL1 with the MMU off.  The kernel itself is linked at
 * VA = PAGE_OFFSET + PA.
 */

#include "boot_config.h"

    .section .text.entry
    .global _start
    .extern early_uart_init
_start:
#if AARCH64_BOOT_IMAGE_HEADER
    /* Standard AArch64 Image handoff: executable 64-byte header, DTB in x0. */
    b       .Limage_entry
    .long   0
    .quad   AARCH64_BOOT_TEXT_OFFSET
    .quad   _end - _start
    .quad   AARCH64_BOOT_IMAGE_FLAGS
    .quad   0, 0, 0
    .long   0x644d5241
    .long   0
.Limage_entry:
#endif
#if AARCH64_BOOT_NORMALIZE_EL
    mov     x11, xzr
    bl      aarch64_boot_enter_el1
#endif
    msr     tpidrro_el0, xzr /* Boot CPU is always logical CPU zero. */
    msr     tpidr_el1, xzr /* No inherited firmware task pointer. */
    mov     x5, x0
#ifdef AARCH64_BOOT_UEFI
    /* x0 carries an optional ACPI RSDP on the UEFI path. */
    mov     x4, x0
    /* x2 carries the firmware LoadOptions command line when present. */
    mov     x6, x2
    mov     x7, x3 /* Versioned UEFI memory-map handoff. */
#endif
    adrp    x0, _stack_end
    add     x0, x0, :lo12:_stack_end
    mov     sp, x0

    adrp    x0, _bss_start
    add     x0, x0, :lo12:_bss_start
    adrp    x1, _bss_end
    add     x1, x1, :lo12:_bss_end
1:
    cmp     x0, x1
    b.hs    2f
    str     xzr, [x0], #8
    b       1b
2:
    adrp    x3, aarch64_boot_dtb
    add     x3, x3, :lo12:aarch64_boot_dtb
    str     x5, [x3]
#ifdef AARCH64_BOOT_UEFI
    adrp    x3, aarch64_boot_acpi_rsdp
    add     x3, x3, :lo12:aarch64_boot_acpi_rsdp
    str     x4, [x3]

    adrp    x3, aarch64_boot_cmdline
    add     x3, x3, :lo12:aarch64_boot_cmdline
    str     x6, [x3]
    adrp    x3, aarch64_boot_uefi_handoff
    add     x3, x3, :lo12:aarch64_boot_uefi_handoff
    str     x7, [x3]
#endif
    /* Enable FP/SIMD access at EL1/EL0. */
    mrs     x2, cpacr_el1
    orr     x2, x2, #(3 << 20)
    msr     cpacr_el1, x2
    isb

    /*
     * Before translation is enabled, linker-generated ADRP values name the
     * linked virtual address.  Convert those addresses back to the physical
     * load address used by QEMU.
     */
    adrp    x0, boot_pgdir
    add     x0, x0, :lo12:boot_pgdir
    adrp    x1, boot_l1
    add     x1, x1, :lo12:boot_l1
    adrp    x4, boot_l2
    add     x4, x4, :lo12:boot_l2
    orr     x2, x1, #0x3
    str     x2, [x0, #(0 * 8)]
    str     x2, [x0, #(1 * 8)]

#if AARCH64_BOOT_CUSTOM_LAYOUT
#ifdef CONFIG_NOMMU
#error "Custom AArch64 boot layouts currently require MMU builds"
#endif
    ldr     x2, =AARCH64_BOOT_RAM_BLOCK
    str     x2, [x1, #(AARCH64_BOOT_RAM_SLOT * 8)]
    ldr     x2, =AARCH64_BOOT_DEVICE_BLOCK
    str     x2, [x1, #(AARCH64_BOOT_DEVICE_SLOT * 8)]
#elif defined(CONFIG_BOARD_VIRTUALBOX_AARCH64)
    /*
     * VirtualBox ARM places RAM at 0x08000000 and its platform MMIO near
     * 0xfc000000.  The shared L1 table supplies both the physical bootstrap
     * map and the PAGE_OFFSET alias used after the high-half branch.
     */
    ldr     x2, =0x0040000000000705  /* PA 0..1 GiB, normal, UXN */
    str     x2, [x1, #(0 * 8)]
    ldr     x2, =0x00600000c0000401  /* PA 3..4 GiB, device, PXN|UXN */
    str     x2, [x1, #(3 * 8)]
    /*
     * PA 1..2 GiB is mixed on VBox: UEFI ACPI memory lives below
     * 0x48000000, while VMSVGA VRAM starts at 0x48000000 and PCI BARs are
     * placed around 0x50000000.  A 1-GiB Normal-memory block caches MMIO and
     * produces corrupted scanout.  Split it into 2-MiB blocks instead.
     */
    orr     x2, x4, #0x3
    str     x2, [x1, #(1 * 8)]
    mov     x5, xzr
    ldr     x6, =0x0040000040000705  /* normal, UXN */
    ldr     x7, =0x0060000040000401  /* device, PXN|UXN */
.Lvbox_l2_loop:
    cmp     x5, #64                  /* 0x40000000..0x47ffffff: ACPI RAM */
    csel    x2, x6, x7, lo
    str     x2, [x4, x5, lsl #3]
    add     x5, x5, #1
    add     x6, x6, #(1 << 21)
    add     x7, x7, #(1 << 21)
    cmp     x5, #512
    b.lo    .Lvbox_l2_loop
    ldr     x2, =0x0060000080000401  /* PA 2..3 GiB, device, PXN|UXN */
    str     x2, [x1, #(2 * 8)]
#else
    ldr     x2, =0x0060000000000401  /* L1 block: PA 0x0, device, PXN|UXN */
    str     x2, [x1, #(0 * 8)]
#endif
#ifdef CONFIG_NOMMU
    /*
     * An identity map over all of DRAM in 2 MiB blocks, split once: the
     * kernel image plus the drvmod arena are privileged (AP=00), everything
     * the frame allocator hands out is EL0 read/write (AP=01).  Both sides
     * are Normal memory (MAIR AttrIndx 1) -- the same attributes the MMU
     * build's DRAM block uses.
     *
     * AttrIndx 1 is the point of running an identity map with the MMU on
     * under NOMMU: with translation disabled AArch64 treats every access as
     * Device, where libc's exclusive atomics (LDAXR/STLXR) fault.  These
     * descriptors used to encode AttrIndx 0 (Device-nGnRnE) while calling
     * themselves normal-memory, so they never delivered the attributes the
     * map exists to provide.
     *
     * The split exists because AArch64 makes a stage-1 page that is writable
     * by EL0 execute-never for every higher Exception level -- a privileged
     * fetch from an EL0-writable page raises Execute Never.  QEMU enforces
     * this unconditionally for AA64, ignoring SCTLR_EL1.WXN entirely
     * (target/arm/ptw.c get_S1prot(), gated on regime_has_2_ranges(), which
     * is a pure mmu_idx switch that never consults TCR), so no AP can serve
     * both EL0-writable user memory and privileged-executable kernel code.
     *
     * A flat AP=00 map therefore fixes drvmods and breaks userland: it makes
     * EL0 unable to touch *any* memory, and /bin/init dies on its first
     * instruction.  A flat AP=01 map is the mirror image -- the first drvmod
     * entry point takes an instruction abort:
     *
     *   ESR_EL1=0x8600000e  EC=0x21 (IABT from current EL)  ISS=0xe (XN)
     *   L2[510]=0x7fc00741 -> stval=0x7fd9e134  (mapping present, no PXN)
     *
     * So the boundary is pushed just past __drvmod_arena_end.  drvmod images
     * are the only privileged code the frame pool ever holds (there is no
     * BPF/JIT, no vDSO under NOMMU, and arch_kwx_module_protect() is compiled
     * out), and drvmod_arena_alloc() serves them from that reserved prefix
     * while pfa_init() keeps kmalloc -- user and kernel alike -- out of it.
     *
     * The old claim that a NOMMU instance has no EL0 process to run is what
     * this map got wrong: qemu-aarch64-nommu carries a rootfs, and it arrives
     * over virtio-blk, which is itself a drvmod.  The MMU builds keep the
     * real high-half alias and are unaffected.
     */
    orr     x2, x4, #0x3
    str     x2, [x1, #(1 * 8)]

    ldr     x6, =0x0000000040000705  /* AP=00, AttrIndx 1, AF, inner-shareable */
    ldr     x7, =0x0000000040000745  /* AP=01, AttrIndx 1, AF, inner-shareable */
    /*
     * Blocks below the arena stay privileged.  __drvmod_arena_end is a VA,
     * and NOMMU links the kernel at VIRT_BASE == PHYS_BASE, so subtracting
     * PHYS_MEMORY_BASE turns it back into a DRAM offset.
     */
    adrp    x8, __drvmod_arena_end
    add     x8, x8, :lo12:__drvmod_arena_end
    ldr     x9, =0x40000000
    sub     x8, x8, x9
    ldr     x9, =0x1fffff
    add     x8, x8, x9
    lsr     x8, x8, #21              /* privileged block count */
    /*
     * The map has to end where the frame allocator's window ends.  This used
     * to stop at a hardcoded 256 blocks (512 MiB) while PHYS_MEMORY_END is
     * 1 GiB above PHYS_MEMORY_BASE, so pfa_init handed out frames in the top
     * half of DRAM that no L2 block covers -- and the first kmalloc that
     * landed there took a store page fault writing its own header.  Derive
     * the bound from the same window the MMU build covers with its single
     * 1 GiB L1 block, so the two builds cannot drift apart again.
     */
    ldr     x9, =0x40000000
    ldr     x10, =0x80000000
    sub     x10, x10, x9
    lsr     x10, x10, #21
    mov     x5, xzr
.Lnommu_l2_loop:
    cmp     x5, x8
    csel    x2, x6, x7, lo
    str     x2, [x4, x5, lsl #3]
    add     x5, x5, #1
    add     x6, x6, #(1 << 21)
    add     x7, x7, #(1 << 21)
    cmp     x5, x10
    b.lo    .Lnommu_l2_loop
#elif AARCH64_BOOT_CUSTOM_LAYOUT
    /* Board RAM/device blocks are already installed above. */
#elif defined(CONFIG_BOARD_VIRTUALBOX_AARCH64)
    /* RAM and the mixed ACPI/MMIO window are already covered above. */
#else
    ldr     x2, =0x0040000040000705  /* L1 block: PA 0x40000000, normal, UXN */
    str     x2, [x1, #(1 * 8)]
#ifdef CONFIG_BOARD_QEMU_VIRT_AARCH64
    /* Map PA 0x80000000..0x23FFFFFFF (slots 2..8, up to 8 GiB total RAM) as
     * Normal WBWA with PXN|UXN; fw_dt_memory_window() clamps to DTB RAM. */
    ldr     x2, =0x0060000080000705  /* PA 0x80000000, normal, PXN|UXN */
    movz    x4, #0x4000, lsl #16     /* 1 GiB stride */
    mov     x3, #2
.Lqemu_extra_ram:
    str     x2, [x1, x3, lsl #3]
    add     x2, x2, x4
    add     x3, x3, #1
    cmp     x3, #9
    b.lo    .Lqemu_extra_ram
#endif
#endif

    /* MAIR: Attr0 = device nGnRnE, Attr1 = Normal WBWA, Attr2 = Normal NC. */
    ldr     x2, =0x000000000044FF00
    msr     mair_el1, x2

    /* TCR_EL1: 48-bit VA, 4KB granule, inner-shareable WBWA, TTBR1 disabled. */
    ldr     x2, =0x0000000280003510
    msr     tcr_el1, x2

    msr     ttbr0_el1, x0
    dsb     sy
#if AARCH64_BOOT_NORMALIZE_EL
    tlbi    vmalle1 /* Firmware's EL1 translations must not survive handoff. */
    dsb     sy
#endif
    isb

    mrs     x2, sctlr_el1
    /* Do not inherit firmware byte order or execute-never policy.  A20OS's
     * initial direct map deliberately contains writable executable kernel
     * blocks, so WXN must remain clear until arch_kernel_wx_finalize()
     * (arch/aarch64/mm/kwx.c) splits the map and sets it from C. */
    bic     x2, x2, #(1 << 25)  /* EE: little-endian EL1 */
    bic     x2, x2, #(1 << 24)  /* E0E: little-endian EL0 */
    bic     x2, x2, #(1 << 19)  /* WXN */
    /* EL0 system-register access controls.  These SCTLR_EL1 bits DISABLE
     * traps when set, and QEMU resets them clear: SCTLR_DZE (bit 14), UCT
     * (bit 15), UCI (bit 26).  Left clear, an EL0 `mrs CTR_EL0` — every
     * JVM executes one while probing the CPU — a DC CVAU from a JIT, or a
     * DC ZVA from glibc/libjvm memcpy traps as EC 0x18, which
     * aarch64_decode_sync_cause maps to CAUSE_ILLEGAL_INSN -> SIGILL,
     * killing the process (seen as SIGILL: sepc=<libjvm> insn=0xd53b0020
     * on the minecraft-aarch64 image).  The C-side SCTLR writers only ever
     * OR single feature bits in, so this is the single place to set them. */
    orr     x2, x2, #(1 << 14)  /* DZE: allow EL0 DC ZVA */
    orr     x2, x2, #(1 << 15)  /* UCT: allow EL0 CTR_EL0 reads */
    orr     x2, x2, #(1 << 26)  /* UCI: allow EL0 cache maintenance */
#ifdef CONFIG_NOMMU
    bic     x2, x2, #(1 << 3)   /* SA: kernel stack alignment check */
    bic     x2, x2, #(1 << 4)   /* SA0: EL0 stack alignment check */
    bic     x2, x2, #(1 << 5)   /* CP15BEN: avoid legacy EL0 controls */
    bic     x2, x2, #(1 << 22)  /* PAN: NOMMU has no EL0/EL1 separation */
    bic     x2, x2, #(1 << 23)  /* SPAN: keep PAN clear on ERET too */
#endif
    orr     x2, x2, #(1 << 0)   /* M */
    orr     x2, x2, #(1 << 2)   /* C */
    orr     x2, x2, #(1 << 12)  /* I */
    msr     sctlr_el1, x2
    isb
    b       .Ltranslation_live

    /*
     * Keep the post-enable instruction in the literal-pool-free entry page.
     * A branch forces the pipeline to refetch under the new translation
     * regime before any address-generating instruction runs.
     */
.Ltranslation_live:

#ifndef CONFIG_NOMMU
    adrp    x0, .Lhh_entry
    add     x0, x0, :lo12:.Lhh_entry
    movz    x1, #0x0080, lsl #32
    add     x0, x0, x1
    br      x0
#else
    /*
     * NOMMU still uses a single identity map.  AArch64 treats accesses with
     * translation disabled as Device memory, where libc's exclusive atomics
     * (LDAXR/STLXR) fault.  The identity map provides Normal memory
     * attributes without giving processes distinct virtual address spaces.
     */
    b       .Lhh_entry
#endif

.Lhh_entry:
    adrp    x0, _stack_end
    add     x0, x0, :lo12:_stack_end
    mov     sp, x0

    adrp    x0, aarch64_vector_table
    add     x0, x0, :lo12:aarch64_vector_table
    msr     vbar_el1, x0
    isb

    bl      early_uart_init
    bl      kernel_main

.Lhalt:
    wfi
    b       .Lhalt

    .global aarch64_secondary_start
aarch64_secondary_start:
#if AARCH64_BOOT_NORMALIZE_EL
    mov     x11, x0
    bl      aarch64_boot_enter_el1
#endif
    /* PSCI enters with the MMU off and the logical CPU number in x0. */
    msr     daifset, #2
    mov     x19, x0
    msr     tpidrro_el0, x19
    msr     tpidr_el1, xzr
    adrp    x1, _stack_end
    add     x1, x1, :lo12:_stack_end
    mov     x2, #(4096 * 16)
    mul     x2, x19, x2
    sub     sp, x1, x2

    mrs     x2, cpacr_el1
    orr     x2, x2, #(3 << 20)
    msr     cpacr_el1, x2
    isb

    adrp    x0, boot_pgdir
    add     x0, x0, :lo12:boot_pgdir
    ldr     x2, =0x000000000044FF00
    msr     mair_el1, x2
    ldr     x2, =0x0000000280003510
    msr     tcr_el1, x2
    msr     ttbr0_el1, x0
    dsb     sy
#if AARCH64_BOOT_NORMALIZE_EL
    tlbi    vmalle1 /* Firmware's EL1 translations must not survive handoff. */
    dsb     sy
#endif
    isb
    mrs     x2, sctlr_el1
    bic     x2, x2, #(1 << 25)
    bic     x2, x2, #(1 << 24)
#if !defined(CONFIG_NOMMU) && !defined(CONFIG_BOARD_VIRTUALBOX_AARCH64) && \
    !defined(AARCH64_BOOT_USER_WX_POLICY)
    /* Secondaries enable the MMU after arch_kernel_wx_finalize() has split
     * the boot map into W^X-clean sections, so they can adopt WXN from the
     * start (the primary sets it in C once the split is done). */
    orr     x2, x2, #(1 << 19)
#else
    bic     x2, x2, #(1 << 19)
#endif
    /* Same EL0 access-control setup as the primary: these bits disable traps
     * (set=allow), so a secondary must OR them in too or EL0 CTR_EL0 reads,
     * DC CVAU and DC ZVA trap as EC 0x18 -> SIGILL on its CPUs. */
    orr     x2, x2, #(1 << 14)  /* DZE: allow EL0 DC ZVA */
    orr     x2, x2, #(1 << 15)  /* UCT: allow EL0 CTR_EL0 reads */
    orr     x2, x2, #(1 << 26)  /* UCI: allow EL0 cache maintenance */
    orr     x2, x2, #(1 << 0)
    orr     x2, x2, #(1 << 2)
    orr     x2, x2, #(1 << 12)
    msr     sctlr_el1, x2
    isb
    b       .Lsecondary_translation_live

.Lsecondary_translation_live:
#ifndef CONFIG_NOMMU
    adrp    x0, .Lsecondary_hh_entry
    add     x0, x0, :lo12:.Lsecondary_hh_entry
    movz    x1, #0x0080, lsl #32
    add     x0, x0, x1
    br      x0
#else
    b       .Lsecondary_hh_entry
#endif

.Lsecondary_hh_entry:
    adrp    x1, _stack_end
    add     x1, x1, :lo12:_stack_end
    mov     x2, #(4096 * 16)
    mul     x2, x19, x2
    sub     sp, x1, x2
    adrp    x1, aarch64_vector_table
    add     x1, x1, :lo12:aarch64_vector_table
    msr     vbar_el1, x1
    isb
    mov     x0, x19
    bl      aarch64_secondary_entry
    b       .Lhalt

#if AARCH64_BOOT_NORMALIZE_EL
    /* Boot handoff requires translation/caches off (or coherent clean image).
     * No stack or BSS is used. Preserve x0 and the caller's link register. */
aarch64_boot_enter_el1:
    msr     daifset, #15
    mrs     x9, CurrentEL
    cmp     x9, #0xc
    b.ne    .Lnot_el3
    mov     x9, #0x531 /* SCR: NS, RES1[5:4], HCE, AArch64 EL2 */
    msr     scr_el3, x9
    msr     cptr_el3, xzr
    ldr     x9, =0x30c50830 /* EL2 RES1 bits, MMU/cache off */
    msr     sctlr_el2, x9
    adr     x9, .Lfrom_el3
    msr     elr_el3, x9
    mov     x9, #0x3c9 /* EL2h, all exceptions masked */
    msr     spsr_el3, x9
    eret
.Lfrom_el3:
.Lnot_el3:
    mrs     x9, CurrentEL
    cmp     x9, #8
    b.ne    .Lboot_el1
    /* Retain a physical, stackless EL2 monitor before entering host EL1.
     * Firmware that hands off at EL1 cannot install this monitor. */
    adrp    x9, aarch64_hyp_vectors
    add     x9, x9, :lo12:aarch64_hyp_vectors
    msr     vbar_el2, x9
    msr     tpidr_el2, xzr
    adrp    x9, aarch64_hyp_stacks
    add     x9, x9, :lo12:aarch64_hyp_stacks
    add     x10, x11, #1
    add     x9, x9, x10, lsl #6
    mov     sp, x9
    ldr     x9, =0x30c50830
    msr     sctlr_el2, x9
    adrp    x9, aarch64_hyp_boot_cpus
    add     x9, x9, :lo12:aarch64_hyp_boot_cpus
    cmp     x11, #CONFIG_NR_CPUS
    b.hs    .Lhyp_boot_marked
    mov     x10, #1
    str     x10, [x9, x11, lsl #3]
.Lhyp_boot_marked:
    mov     x9, #(1 << 31) /* HCR.RW: EL1 AArch64 */
    msr     hcr_el2, x9
#ifdef AARCH64_BOOT_GICV3
    /* Let EL1 access its GICv3 system registers after the U-Boot handoff. */
    mrs     x9, icc_sre_el2
    orr     x9, x9, #1 /* Select the system-register interface. */
    orr     x9, x9, #8 /* Enable EL1 access. */
    msr     icc_sre_el2, x9
    isb
#endif
    mov     x9, #3 /* EL1 physical counter and timer access */
    msr     cnthctl_el2, x9
    msr     cntvoff_el2, xzr
    mov     x9, #0x33ff /* CPTR RES1, FP/SIMD allowed, no SVE. */
    msr     cptr_el2, x9
    msr     mdcr_el2, xzr
    ldr     x9, =0x30d00800 /* EL1 RES1 bits, MMU/cache off */
    msr     sctlr_el1, x9
    adr     x9, .Lboot_el1
    msr     elr_el2, x9
    mov     x9, #0x3c5 /* EL1h, all exceptions masked */
    msr     spsr_el2, x9
    eret
.Lboot_el1:
    ret
#endif

    .section .bss
    .align 12
    .global boot_pgdir
boot_pgdir:
    .space 4096

    .align 12
boot_l1:
    .space 4096

    .align 12
boot_l2:
    .space 4096

    .align 3
    .global aarch64_boot_dtb
aarch64_boot_dtb:
    .quad 0

#ifdef AARCH64_BOOT_UEFI
    .align 3
    .global aarch64_boot_acpi_rsdp
aarch64_boot_acpi_rsdp:
    .quad 0

    .align 3
    .global aarch64_boot_cmdline
aarch64_boot_cmdline:
    .quad 0
#endif

    .section .bss.stack
    .align 12
_stack_bottom:
    .space 4096 * 16 * CONFIG_NR_CPUS
    .global _stack_end
_stack_end:

    /* This survives the primary's later BSS clear. */
    .section .data
    .align 3
    .global aarch64_hyp_boot_cpus
aarch64_hyp_boot_cpus:
    .zero 8 * CONFIG_NR_CPUS

    .align 6
    .global aarch64_hyp_stacks
aarch64_hyp_stacks:
    .zero 64 * CONFIG_NR_CPUS

#ifdef AARCH64_BOOT_UEFI
    .section .data
    .align 3
    .global aarch64_boot_uefi_handoff
aarch64_boot_uefi_handoff:
    .quad 0
#endif
