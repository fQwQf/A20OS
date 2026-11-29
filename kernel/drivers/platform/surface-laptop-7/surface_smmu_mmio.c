#include "core/errno.h"
#include "core/trap.h"
#include "surface_smmu.h"
#include "surface_wcn.h"
#include "surface_pcie_smmu.h"
#include "surface_usb.h"

extern int surface_usb_try_read32(const volatile void *, uint32_t *);
extern int surface_usb_try_write32(volatile void *, uint32_t);

/* Firmware mediates this window at EL2. Keep the fault labels on the single
 * MMIO instructions; neither normal memory accesses nor SError are recoverable
 * through these accessors. The original caller receives -EIO on a rejection. */
_Static_assert(EIO == 5, "assembly error return");
__asm__(
    ".pushsection .text.surface_smmu_mmio, \"ax\"\n"
    ".balign 4\n"
    ".global surface_smmu_try_read32\n"
    ".type surface_smmu_try_read32, %function\n"
    "surface_smmu_try_read32:\n"
    "    ldr w2, [x0]\n"
    "    dmb ishld\n"
    "    str w2, [x1]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_smmu_try_read32, . - surface_smmu_try_read32\n"
#ifdef CONFIG_SURFACE_DRIVERS
    ".global surface_usb_try_read32\n"
    ".type surface_usb_try_read32, %function\n"
    "surface_usb_try_read32:\n"
    "    ldr w2, [x0]\n"
    "    dmb oshld\n"
    "    str w2, [x1]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_usb_try_read32, . - surface_usb_try_read32\n"
    ".global surface_usb_try_write32\n"
    ".type surface_usb_try_write32, %function\n"
    "surface_usb_try_write32:\n"
    "    dmb oshst\n"
    "surface_usb_write32_pc:\n"
    "    str w1, [x0]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_usb_try_write32, . - surface_usb_try_write32\n"
    ".global surface_wcn_try_read32\n"
    ".type surface_wcn_try_read32, %function\n"
    "surface_wcn_try_read32:\n"
    "    ldr w2, [x0]\n"
    "    dmb ishld\n"
    "    str w2, [x1]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_wcn_try_read32, . - surface_wcn_try_read32\n"
    ".global surface_wcn_try_write32\n"
    ".type surface_wcn_try_write32, %function\n"
    "surface_wcn_try_write32:\n"
    "    dmb oshst\n"
    "surface_wcn_write32_pc:\n"
    "    str w1, [x0]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_wcn_try_write32, . - surface_wcn_try_write32\n"
    ".global surface_wcn_try_read64\n"
    ".type surface_wcn_try_read64, %function\n"
    "surface_wcn_try_read64:\n"
    "    ldr x2, [x0]\n"
    "    dmb oshld\n"
    "    str x2, [x1]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_wcn_try_read64, . - surface_wcn_try_read64\n"
    ".global surface_wcn_try_write64\n"
    ".type surface_wcn_try_write64, %function\n"
    "surface_wcn_try_write64:\n"
    "    dmb oshst\n"
    "surface_wcn_write64_pc:\n"
    "    str x1, [x0]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_wcn_try_write64, . - surface_wcn_try_write64\n"
#endif
    ".global surface_smmu_try_read64\n"
    ".type surface_smmu_try_read64, %function\n"
    "surface_smmu_try_read64:\n"
    "    ldr x2, [x0]\n"
    "    dmb ishld\n"
    "    str x2, [x1]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_smmu_try_read64, . - surface_smmu_try_read64\n"
    ".global surface_smmu_try_write32\n"
    ".type surface_smmu_try_write32, %function\n"
    "surface_smmu_try_write32:\n"
    "    dmb ishst\n"
    "surface_smmu_write32_pc:\n"
    "    str w1, [x0]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_smmu_try_write32, . - surface_smmu_try_write32\n"
    ".global surface_smmu_try_write64\n"
    ".type surface_smmu_try_write64, %function\n"
    "surface_smmu_try_write64:\n"
    "    dmb ishst\n"
    "surface_smmu_write64_pc:\n"
    "    str x1, [x0]\n"
    "    mov w0, #0\n"
    "    ret\n"
    ".size surface_smmu_try_write64, . - surface_smmu_try_write64\n"
    "surface_smmu_mmio_error:\n"
    "    mov w0, #-5\n"
    "    ret\n"
    ".popsection\n"
);

extern const char surface_smmu_write32_pc[], surface_smmu_write64_pc[];
extern const char surface_smmu_mmio_error[];
#ifdef CONFIG_SURFACE_DRIVERS
extern const char surface_wcn_write32_pc[], surface_wcn_write64_pc[];
extern const char surface_usb_write32_pc[];

static bool surface_usb_probe_register(uintptr_t va, bool write)
{
    static const struct {
        uintptr_t gcc, dwc3;
        unsigned cfg_clk, phys;
    } hosts[] = {
        {SURFACE_USB_A_GCC, SURFACE_USB_A_BASE, SURFACE_USB_MP_CFG_CLK, 2},
        {SURFACE_USB_C0_GCC, SURFACE_USB_C0_BASE, SURFACE_USB_SS_CFG_CLK, 1},
        {SURFACE_USB_C1_GCC, SURFACE_USB_C1_BASE, SURFACE_USB_SS_CFG_CLK, 1},
    };
    for (unsigned i = 0; i < ARRAY_SIZE(hosts); i++) {
        uintptr_t off = va - (PAGE_OFFSET + hosts[i].dwc3 + SURFACE_USB_GLOBALS);
        if (off == DWC3_PHYCFG(0) ||
            (hosts[i].phys == 2 && off == DWC3_PHYCFG(1)))
            return true;
        if (write)
            continue;
        if (off == DWC3_GCTL || off == DWC3_GSNPSID)
            return true;
        off = va - (PAGE_OFFSET + hosts[i].gcc);
        if (off == SURFACE_USB_GCC_RESET || off == SURFACE_USB_GCC_POWER ||
            off == SURFACE_USB_GCC_MASTER_CLK || off == hosts[i].cfg_clk ||
            off == hosts[i].cfg_clk + 4)
            return true;
    }
    return false;
}
#endif

int arch_fixup_kernel_mmio(trap_context_t *ctx)
{
    uint64_t esr = arch_read_esr();
    /* Data abort from the current EL, synchronous external abort on a data
     * access. Reject instruction abort, translation faults and table walks. */
    if (((esr >> 26) & 0x3fU) != 0x25U || (esr & 0x3fU) != 0x10U)
        return 0;
    uintptr_t pc = TRAP_CTX_EPC(ctx);
    bool write = (esr & (1U << 6)) != 0;
    uintptr_t reg = TRAP_CTX_ARG0(ctx);
    if (!(esr & (1U << 10)) && arch_read_tval() != reg)
        return 0;
#ifdef CONFIG_SURFACE_DRIVERS
    if (pc == (write ? (uintptr_t)surface_usb_write32_pc : (uintptr_t)surface_usb_try_read32)) {
        if (!surface_usb_probe_register(reg, write))
            return 0;
        TRAP_CTX_EPC(ctx) = (uintptr_t)surface_smmu_mmio_error;
        return 1;
    }
    if (pc == (write ? (uintptr_t)surface_wcn_write64_pc : (uintptr_t)surface_wcn_try_read64)) {
        uintptr_t off = reg - (PAGE_OFFSET + SURFACE_PCIE_SMMUV3_BASE);
        if (write ? !surface_pcie_smmu_write_address(off, 8) : !surface_pcie_smmu_read_address(off, 8))
            return 0;
        TRAP_CTX_EPC(ctx) = (uintptr_t)surface_smmu_mmio_error;
        return 1;
    }
    if (pc == (write ? (uintptr_t)surface_wcn_write32_pc : (uintptr_t)surface_wcn_try_read32)) {
        if (write ? !surface_wcn_write_address(reg) : !surface_wcn_read_address(reg))
            return 0;
        TRAP_CTX_EPC(ctx) = (uintptr_t)surface_smmu_mmio_error;
        return 1;
    }
#endif
    unsigned width;
    if (pc == (write ? (uintptr_t)surface_smmu_write32_pc : (uintptr_t)surface_smmu_try_read32))
        width = 4;
    else if (pc == (write ? (uintptr_t)surface_smmu_write64_pc : (uintptr_t)surface_smmu_try_read64))
        width = 8;
    else
        return 0;

    uintptr_t base = PAGE_OFFSET + SURFACE_APPS_SMMU_BASE;
    if (reg - base > SURFACE_APPS_SMMU_SIZE - width || (reg & (width - 1U)))
        return 0;
    TRAP_CTX_EPC(ctx) = (uintptr_t)surface_smmu_mmio_error;
    return 1;
}
