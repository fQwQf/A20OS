/* SPDX-License-Identifier: Apache-2.0
 *
 * Generic ARM SMMUv2 / MMU-500 scoped stage-1 stream provider.
 * Preserves inherited firmware global policy and unrelated streams while
 * allowing platform drivers to attach isolated 32-bit DMA arenas or override
 * MMIO accessors (e.g. EL2 fault-guarded registers on Qualcomm SoCs).
 */
#if defined(CONFIG_AARCH64) && !defined(CONFIG_NOMMU)
#include "core/errno.h"
#include "core/klog.h"
#include "core/timer.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/core/driver_register.h"
#include "drivers/iommu.h"
#include "drivers/iommu/arm_smmu_v2.h"
#include "drivers/usb/xhci_platform.h"
#include "mm/slab.h"

#define SMMU_CR0             0x000
#define SMMU_ID0             0x020
#define SMMU_ID1             0x024
#define SMMU_ID2             0x028
#define SMMU_ID0_STAGE1      (1U << 30)
#define SMMU_ID0_STAGE2      (1U << 29)
#define SMMU_ID0_SMS         (1U << 27)
#define SMMU_ID1_64K_REGS    (1U << 31)
#define SMMU_ID2_4K_TABLES   (1U << 12)
#define SMMU_CR0_CLIENTPD    (1U << 0)
#define SMMU_CR0_EXID        (1U << 3)
#define SMMU_CR0_USFCFG      (1U << 10)
#define SMMU_SMR(i)          (0x800U + (i) * 4U)
#define SMMU_SMR_VALID       (1U << 31)
#define SMMU_S2CR(i)         (0xc00U + (i) * 4U)
#define SMMU_S2CR_EXID_VALID (1U << 10)
#define SMMU_S2CR_BANK_MASK  0xffU
#define SMMU_S2CR_TYPE_MASK  (3U << 16)
#define SMMU_S2CR_TRANSLATE  0U
#define SMMU_S2CR_BYPASS     (1U << 16)
#define SMMU_S2CR_FAULT      (2U << 16)

#define SMMU_CBAR(i)         ((i) * 4U)
#define SMMU_CBA2R(i)        (0x800U + (i) * 4U)
#define SMMU_CBAR_TYPE_MASK  (3U << 16)
#define SMMU_CBAR_NESTED     (3U << 16)
#define SMMU_CBAR_S1_BYPASS  ((1U << 16) | (0xfU << 12) | (3U << 8))
#define SMMU_CBA2R_VA64      1U
#define SMMU_CB_SCTLR        0x000
#define SMMU_CB_TCR2         0x010
#define SMMU_CB_TTBR0        0x020
#define SMMU_CB_TTBR1        0x028
#define SMMU_CB_TCR          0x030
#define SMMU_CB_MAIR0        0x038
#define SMMU_CB_FSR          0x058
#define SMMU_FSR_FAULTS      0xc00001feU
#define SMMU_CB_FAR          0x060
#define SMMU_CB_FSYNR0       0x068
#define SMMU_CB_TLBIASID     0x610
#define SMMU_CB_TLBSYNC      0x7f0
#define SMMU_CB_TLBSTATUS    0x7f4
#define SMMU_SCTLR_M         1U
#define SMMU_SCTLR_S1        ((1U << 12) | (1U << 5) | (1U << 2) | (1U << 1) | SMMU_SCTLR_M)
#define SMMU_TCR_32BIT       ((1U << 23) | (3U << 12) | (1U << 10) | (1U << 8) | 32U)
#define SMMU_TCR2_AS16       (1U << 4)
#define SMMU_TCR2_TBI        (3U << 5)
#define SMMU_TCR2_UPSTREAM   (7U << 15)
#define SMMU_TCR2_PASIZE     7U
/* Neither TBI setting affects the untagged 32-bit DMA addresses accepted
 * by these TTBR0-only contexts. NSCFG0/1 apply to secure banks only. */
#define SMMU_TCR2_DMA_MASK   (SMMU_TCR2_UPSTREAM | (0xfU << 8) | \
                              SMMU_TCR2_AS16 | SMMU_TCR2_PASIZE)
#define SMMU_ASID_BASE       0x8000U

#define SMMU_LPAE_TABLE      3ULL
/* Stage-1 2 MiB block: RW, inner-shareable, accessed, non-global and NX. */
#define SMMU_LPAE_DMA_BLOCK  (1ULL | (1ULL << 6) | (3ULL << 8) | \
                              (1ULL << 10) | (1ULL << 11) | (3ULL << 53))

enum smmu_v2_ctx_reg {
    SMMU_CTX_CBA2R,
    SMMU_CTX_CBAR,
    SMMU_CTX_TCR2,
    SMMU_CTX_TCR,
    SMMU_CTX_TTBR0,
    SMMU_CTX_MAIR0,
    SMMU_CTX_SCTLR,
    SMMU_CTX_REGS,
};

struct arm_smmu_v2_route {
    struct xhci_platform_dma dma;
    const char *log_prefix;
    void *tables;
    uint64_t dma_pa, tables_pa;
    volatile uint8_t *group0, *group1, *context;
    struct arm_smmu_v2_controller *controller;
    uint32_t saved_smr, saved_s2cr;
    unsigned slot, bank, asid, dirty_context;
    uint16_t sid;
    bool extended, bank_claimed, slot_claimed, stream_modified;
    bool translation_attempted, needs_tlb_sync, firmware_identity, setup_failed;
    bool firmware_bank_held;
};

static bool valid_stream(bool extended, uint32_t smr, uint32_t s2cr)
{
    return extended ? (s2cr & SMMU_S2CR_EXID_VALID) != 0
                    : (smr & SMMU_SMR_VALID) != 0;
}

static int try_read32(const struct arm_smmu_v2_controller *ctrl,
                      const volatile void *reg, uint32_t *value)
{
    if (ctrl && ctrl->mmio && ctrl->mmio->read32)
        return ctrl->mmio->read32(reg, value);
    *value = readl(reg);
    return 0;
}

static int try_read64(const struct arm_smmu_v2_controller *ctrl,
                      const volatile void *reg, uint64_t *value)
{
    if (ctrl && ctrl->mmio && ctrl->mmio->read64)
        return ctrl->mmio->read64(reg, value);
    *value = readq(reg);
    return 0;
}

static int try_write32(const struct arm_smmu_v2_controller *ctrl,
                       volatile void *reg, uint32_t value)
{
    if (ctrl && ctrl->mmio && ctrl->mmio->write32)
        return ctrl->mmio->write32(reg, value);
    writel(value, reg);
    return 0;
}

static int try_write64(const struct arm_smmu_v2_controller *ctrl,
                       volatile void *reg, uint64_t value)
{
    if (ctrl && ctrl->mmio && ctrl->mmio->write64)
        return ctrl->mmio->write64(reg, value);
    writeq(value, reg);
    return 0;
}

static int read32(const struct arm_smmu_v2_route *route, const volatile void *reg,
                  uint32_t *value)
{
    int rc = try_read32(route->controller, reg, value);
    if (rc)
        kwarn("%s SMMU read32 +0x%lx failed (%d)\n", route->log_prefix,
              (unsigned long)((const volatile uint8_t *)reg - route->group0), rc);
    return rc;
}

static int write32(const struct arm_smmu_v2_route *route, volatile void *reg,
                   uint32_t value)
{
    int rc = try_write32(route->controller, reg, value);
    if (rc)
        kwarn("%s SMMU write32 +0x%lx=0x%x failed (%d)\n", route->log_prefix,
              (unsigned long)((volatile uint8_t *)reg - route->group0), value, rc);
    return rc;
}

static int sync_asid(const struct arm_smmu_v2_route *route)
{
    int rc = write32(route, route->context + SMMU_CB_TLBIASID, route->asid);
    if (rc)
        return rc;
    /* Ignore-nonzero operand: some firmware mis-emulates stores from WZR. */
    rc = write32(route, route->context + SMMU_CB_TLBSYNC, 0xffffffffU);
    if (rc)
        return rc;
    uint64_t start = timer_get_ticks();
    do {
        uint32_t status;
        rc = read32(route, route->context + SMMU_CB_TLBSTATUS, &status);
        if (rc || !(status & 1U))
            return rc;
        arch_cpu_relax();
    } while (timer_get_ticks() - start < MS_TO_TICKS(100));
    return -ETIMEDOUT;
}

static const struct {
    unsigned offset;
    const char *name;
} context_registers[] = {
    [SMMU_CTX_CBA2R] = {0x800, "CBA2R"},
    [SMMU_CTX_CBAR]  = {0, "CBAR"},
    [SMMU_CTX_TCR2]  = {SMMU_CB_TCR2, "TCR2"},
    [SMMU_CTX_TCR]   = {SMMU_CB_TCR, "TCR"},
    [SMMU_CTX_TTBR0] = {SMMU_CB_TTBR0, "TTBR0"},
    [SMMU_CTX_MAIR0] = {SMMU_CB_MAIR0, "MAIR0"},
    [SMMU_CTX_SCTLR] = {SMMU_CB_SCTLR, "SCTLR"},
};

static volatile uint8_t *context_address(const struct arm_smmu_v2_route *route,
                                         enum smmu_v2_ctx_reg reg)
{
    unsigned offset = context_registers[reg].offset;
    if (reg == SMMU_CTX_CBA2R || reg == SMMU_CTX_CBAR)
        return route->group1 + offset + route->bank * 4;
    return route->context + offset;
}

static int context_read(const struct arm_smmu_v2_route *route,
                        enum smmu_v2_ctx_reg reg, uint64_t *value)
{
    const volatile uint8_t *addr = context_address(route, reg);
    if (reg == SMMU_CTX_TTBR0) {
        int rc = try_read64(route->controller, addr, value);
        if (rc)
            klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU CB%u %s read failed (%d)\n", route->log_prefix,
                       route->bank, context_registers[reg].name, rc);
        return rc;
    }
    uint32_t word;
    int rc = read32(route, addr, &word);
    if (!rc)
        *value = word;
    return rc;
}

static int context_write(const struct arm_smmu_v2_route *route,
                         enum smmu_v2_ctx_reg reg, uint64_t value, uint64_t mask)
{
    volatile uint8_t *addr = context_address(route, reg);
    int rc = reg == SMMU_CTX_TTBR0
        ? try_write64(route->controller, addr, value)
        : write32(route, addr, (uint32_t)value);
    uint64_t observed = 0;
    if (!rc)
        rc = context_read(route, reg, &observed);
    if (rc || ((observed ^ value) & mask)) {
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU CB%u %s: wrote=0x%lx read=0x%lx mask=0x%lx (%d)\n",
                   route->log_prefix, route->bank, context_registers[reg].name,
                   (unsigned long)value, (unsigned long)observed,
                   (unsigned long)mask, rc ? rc : -EIO);
        return rc ? rc : -EIO;
    }
    if (reg == SMMU_CTX_TCR2 && ((observed ^ value) & SMMU_TCR2_TBI))
        klog_event(KLOG_INFO, NULL, "%s SMMU CB%u TCR2: wrote=0x%lx read=0x%lx, TBI accepted for 32-bit DMA\n",
                   route->log_prefix, route->bank, (unsigned long)value,
                   (unsigned long)observed);
    return 0;
}

static uint64_t context_mask(enum smmu_v2_ctx_reg reg)
{
    switch (reg) {
    case SMMU_CTX_CBA2R: return SMMU_CBA2R_VA64;
    case SMMU_CTX_CBAR:  return SMMU_CBAR_TYPE_MASK;
    case SMMU_CTX_TCR2:  return SMMU_TCR2_DMA_MASK;
    default:             return ~0ULL;
    }
}

static int program_context(struct arm_smmu_v2_route *route, unsigned ipa_size)
{
    uint64_t sctlr;
    int rc = context_read(route, SMMU_CTX_SCTLR, &sctlr);
    if (rc)
        return rc;
    if (sctlr == 0xffffffffU || (sctlr & SMMU_SCTLR_M))
        return -EAGAIN;
    const uint64_t setup[SMMU_CTX_REGS] = {
        [SMMU_CTX_CBA2R] = SMMU_CBA2R_VA64,
        [SMMU_CTX_CBAR]  = SMMU_CBAR_S1_BYPASS,
        [SMMU_CTX_TCR2]  = SMMU_TCR2_UPSTREAM | SMMU_TCR2_AS16 | ipa_size,
        [SMMU_CTX_TCR]   = SMMU_TCR_32BIT,
        [SMMU_CTX_TTBR0] = route->tables_pa | ((uint64_t)route->asid << 48),
        [SMMU_CTX_MAIR0] = 0xffU, /* AttrIndx 0 is Normal WBWA. */
    };
    for (unsigned reg = 0; reg < SMMU_CTX_SCTLR; reg++) {
        uint64_t current;
        rc = context_read(route, reg, &current);
        if (rc)
            return rc;
        uint64_t value = setup[reg];
        if (reg == SMMU_CTX_TCR2)
            value |= current & SMMU_TCR2_TBI;
        if (value == current)
            continue;
        route->dirty_context |= 1U << reg;
        rc = context_write(route, reg, value, context_mask(reg));
        if (rc)
            return rc;
    }
    rc = sync_asid(route);
    if (rc)
        return rc;
    route->dirty_context |= 1U << SMMU_CTX_SCTLR;
    route->translation_attempted = true;
    return context_write(route, SMMU_CTX_SCTLR, SMMU_SCTLR_S1, SMMU_SCTLR_M);
}

static int disable_context(struct arm_smmu_v2_route *route)
{
    uint64_t sctlr;
    int rc = context_read(route, SMMU_CTX_SCTLR, &sctlr);
    if (rc || sctlr == 0xffffffffU)
        return rc ? rc : -EIO;
    if (sctlr & SMMU_SCTLR_M)
        rc = context_write(route, SMMU_CTX_SCTLR, 0, SMMU_SCTLR_M);
    if (!rc && route->needs_tlb_sync)
        rc = sync_asid(route);
    return rc;
}

static int write_stream_word(const struct arm_smmu_v2_route *route,
                             volatile uint8_t *reg, uint32_t value)
{
    int rc = write32(route, reg, value);
    uint32_t observed;
    if (!rc)
        rc = read32(route, reg, &observed);
    if (!rc && observed != value) {
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU slot %u +0x%lx: wrote=0x%x read=0x%x\n",
                   route->log_prefix, route->slot,
                   (unsigned long)(reg - route->group0), value, observed);
        rc = -EIO;
    }
    return rc;
}

static bool context_is_identity(const struct arm_smmu_v2_route *route)
{
    uint64_t sctlr, cbar;
    return !context_read(route, SMMU_CTX_SCTLR, &sctlr) &&
           !context_read(route, SMMU_CTX_CBAR, &cbar) &&
           sctlr != 0xffffffffU && !(sctlr & SMMU_SCTLR_M) &&
           (cbar & SMMU_CBAR_TYPE_MASK) ==
               (SMMU_CBAR_S1_BYPASS & SMMU_CBAR_TYPE_MASK);
}

static int program_stream(struct arm_smmu_v2_route *route)
{
    volatile uint8_t *smr = route->group0 + SMMU_SMR(route->slot);
    volatile uint8_t *s2cr = route->group0 + SMMU_S2CR(route->slot);
    uint32_t control, match, binding;
    int rc = read32(route, route->group0 + SMMU_CR0, &control);
    if (!rc)
        rc = read32(route, smr, &match);
    if (!rc)
        rc = read32(route, s2cr, &binding);
    if (rc)
        return rc;
    uint32_t mode = route->extended ? SMMU_CR0_EXID : 0;
    if ((control & (SMMU_CR0_EXID | SMMU_CR0_CLIENTPD)) != mode ||
        match != route->saved_smr || binding != route->saved_s2cr)
        return -EAGAIN;
    if (route->firmware_identity)
        return context_is_identity(route) ? 0 : -EAGAIN;

    route->stream_modified = true;
    route->needs_tlb_sync = true;
    if (valid_stream(route->extended, match, binding)) {
        binding = (binding & ~(SMMU_S2CR_TYPE_MASK | SMMU_S2CR_BANK_MASK)) |
                  route->bank;
        return write_stream_word(route, s2cr, binding);
    }

    match = route->sid | (route->extended ? 0 : SMMU_SMR_VALID);
    binding = route->bank | (route->extended ? SMMU_S2CR_EXID_VALID : 0);
    if (route->extended) {
        rc = write_stream_word(route, smr, match);
        if (!rc)
            rc = write_stream_word(route, s2cr, binding);
    } else {
        rc = write_stream_word(route, s2cr, binding);
        if (!rc)
            rc = write_stream_word(route, smr, match);
    }
    return rc;
}

static int smmu_v2_activate(struct arm_smmu_v2_route *route)
{
    if (!route->dma.activate)
        return -EINVAL;
    int rc = program_stream(route);
    if (rc) {
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU stream 0x%x switch failed (%d): slot=%u bank=%u\n",
                   route->log_prefix, route->sid, rc, route->slot, route->bank);
    } else {
        klog_event(KLOG_INFO, NULL, "%s SMMU stream 0x%x %s: slot=%u bank=%u arena=0x%lx\n",
                   route->log_prefix, route->sid,
                   route->firmware_identity ? "retained identity" : "mapped",
                   route->slot, route->bank, (unsigned long)route->dma_pa);
    }
    return rc;
}

static void smmu_v2_report_fault(const struct arm_smmu_v2_route *route)
{
    if (!route->stream_modified)
        return;
    volatile uint8_t *cb = route->context;
    uint32_t fsr, fsynr;
    uint64_t far;
    if (!read32(route, cb + SMMU_CB_FSR, &fsr) &&
        (fsr & SMMU_FSR_FAULTS) && fsr != 0xffffffffU &&
        !try_read64(route->controller, cb + SMMU_CB_FAR, &far) &&
        !read32(route, cb + SMMU_CB_FSYNR0, &fsynr))
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU stream 0x%x CB%u fault: FSR=0x%x FAR=0x%lx FSYNR0=0x%x\n",
                   route->log_prefix, route->sid, route->bank, fsr,
                   (unsigned long)far, fsynr);
}

static int activate_stream(struct xhci_platform_dma *dma)
{
    /* dma is the first member of struct arm_smmu_v2_route. */
    return smmu_v2_activate((void *)dma);
}

static int restore_stream(struct arm_smmu_v2_route *route)
{
    volatile uint8_t *smr = route->group0 + SMMU_SMR(route->slot);
    volatile uint8_t *s2cr = route->group0 + SMMU_S2CR(route->slot);
    bool had_match = valid_stream(route->extended, route->saved_smr,
                                  route->saved_s2cr);
    int rc = 0;
    if (!route->extended && !had_match)
        rc = write_stream_word(route, smr, route->saved_smr);
    if (!rc)
        rc = write_stream_word(route, s2cr, route->saved_s2cr);
    if (!rc && route->extended && !had_match)
        rc = write_stream_word(route, smr, route->saved_smr);
    return rc;
}

static int smmu_v2_release(struct arm_smmu_v2_route *route)
{
    if (!route->slot_claimed)
        return 0;
    int rc = 0;
    if (route->setup_failed) {
        if ((route->dirty_context & (1U << SMMU_CTX_TTBR0)) ||
            route->translation_attempted)
            rc = -EIO;
        else
            route->bank_claimed = false;
    } else {
        if (route->stream_modified) {
            rc = restore_stream(route);
            if (!rc)
                route->stream_modified = false;
        }
        if (!rc && route->translation_attempted)
            rc = disable_context(route);
    }
    if (rc) {
        klog_event(KLOG_WARN, NULL,
                   "[WARN] %s SMMU stream 0x%x cleanup failed (%d); retaining slot, bank and DMA\n",
                   route->log_prefix, route->sid, rc);
        return rc;
    }
    dma_free_coherent_aligned(route->tables, 2 * PAGE_SIZE, route->tables_pa);
    dma_free_coherent_aligned(route->dma.base, XHCI_PLATFORM_DMA_BYTES,
                              route->dma_pa);
    struct arm_smmu_v2_controller *ctrl = route->controller;
    if (ctrl) {
        mutex_lock(&ctrl->lock);
        if (route->bank_claimed)
            ctrl->banks[route->bank] = false;
        if (route->firmware_bank_held)
            ctrl->firmware_refs[route->saved_s2cr & SMMU_S2CR_BANK_MASK]--;
        ctrl->slots[route->slot] = false;
        mutex_unlock(&ctrl->lock);
    }
    *route = (struct arm_smmu_v2_route){.log_prefix = route->log_prefix};
    return 0;
}

static int select_context(struct arm_smmu_v2_route *route, size_t bytes,
                          uint32_t id0, uint32_t id1, const bool *routed)
{
    unsigned banks = id1 & 0xffU;
    unsigned first = (id1 >> 16) & 0xffU;
    size_t pagesize = (id1 & SMMU_ID1_64K_REGS) ? 65536U : 4096U;
    size_t offset = pagesize << (1U + ((id1 >> 28) & 7U));
    if (!banks || banks > ARM_SMMU_V2_MAX_BANKS || first >= banks)
        return -ENODEV;
    if (offset > bytes || banks > (bytes - offset) / pagesize) {
        klog_event(KLOG_WARN, NULL,
                   "[WARN] %s SMMU MMIO 0x%lx too short: banks start=0x%lx count=%u stride=0x%lx\n",
                   route->log_prefix, (unsigned long)bytes, (unsigned long)offset,
                   banks, (unsigned long)pagesize);
        return -ERANGE;
    }
    volatile uint8_t *bank_base = route->group0 + offset;
    route->group1 = route->group0 + pagesize;
    unsigned firmware_bank = route->saved_s2cr & SMMU_S2CR_BANK_MASK;
    if (valid_stream(route->extended, route->saved_smr, route->saved_s2cr) &&
        (route->saved_s2cr & SMMU_S2CR_TYPE_MASK) == SMMU_S2CR_TRANSLATE &&
        firmware_bank < banks) {
        route->controller->firmware_refs[firmware_bank]++;
        route->firmware_bank_held = true;
        if (firmware_bank >= first && !route->controller->banks[firmware_bank]) {
            route->bank = firmware_bank;
            route->context = bank_base + firmware_bank * pagesize;
            if (context_is_identity(route)) {
                route->firmware_identity = true;
                return 0;
            }
        }
    }
    bool asid_in_use[ARM_SMMU_V2_MAX_BANKS] = {0};
    bool unavailable[ARM_SMMU_V2_MAX_BANKS] = {0};
    unsigned unreadable = 0, enabled = 0, streams = 0, disabled_configured = 0;
    for (unsigned i = 0; i < banks; i++) {
        volatile uint8_t *cb = bank_base + i * pagesize;
        uint32_t info, mode;
        streams += routed[i];
        unavailable[i] |= routed[i] || route->controller->banks[i] ||
                          route->controller->firmware_refs[i];
        if (try_read32(route->controller, route->group1 + SMMU_CBAR(i), &info) ||
            try_read32(route->controller, cb + SMMU_CB_SCTLR, &mode) ||
            info == 0xffffffffU || mode == 0xffffffffU) {
            unreadable++;
            unavailable[i] = true;
            continue;
        }
        bool translating = (mode & SMMU_SCTLR_M) != 0;
        if ((id0 & SMMU_ID0_STAGE2) && (routed[i] || translating) &&
            (info & SMMU_CBAR_TYPE_MASK) == SMMU_CBAR_NESTED &&
            (info & 0xffU) < banks)
            unavailable[info & 0xffU] = true;
        enabled += translating;
        disabled_configured += !translating && mode != 0;
        unavailable[i] |= translating;
        if (translating && (info & SMMU_CBAR_TYPE_MASK)) {
            uint32_t cba2r, tcr2;
            if (read32(route, route->group1 + SMMU_CBA2R(i), &cba2r) ||
                read32(route, cb + SMMU_CB_TCR2, &tcr2))
                return -EIO;
            if (!(cba2r & SMMU_CBA2R_VA64) || !(tcr2 & SMMU_TCR2_AS16))
                continue;
            uint64_t ttbr0, ttbr1;
            if (try_read64(route->controller, cb + SMMU_CB_TTBR0, &ttbr0) ||
                try_read64(route->controller, cb + SMMU_CB_TTBR1, &ttbr1))
                return -EIO;
            unsigned asid0 = ttbr0 >> 48, asid1 = ttbr1 >> 48;
            if (asid0 - SMMU_ASID_BASE < ARM_SMMU_V2_MAX_BANKS)
                asid_in_use[asid0 - SMMU_ASID_BASE] = true;
            if (asid1 - SMMU_ASID_BASE < ARM_SMMU_V2_MAX_BANKS)
                asid_in_use[asid1 - SMMU_ASID_BASE] = true;
        }
    }
    for (unsigned i = 0; i < ARM_SMMU_V2_MAX_BANKS; i++)
        if (!asid_in_use[i]) {
            route->asid = SMMU_ASID_BASE + i;
            break;
        }
    unsigned bank = first;
    while (bank < banks && unavailable[bank])
        bank++;
    klog_event(KLOG_INFO, NULL,
               "%s SMMU banks: total=%u stage2=%u routed=%u enabled=%u unreadable=%u disabled-configured=%u\n",
               route->log_prefix, banks, first, streams, enabled, unreadable,
               disabled_configured);
    if (bank == banks || !route->asid) {
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU no free bank or ASID (%#x)\n", route->log_prefix,
                   route->asid);
        return -ENOSPC;
    }
    route->bank = bank;
    route->context = bank_base + bank * pagesize;
    route->controller->banks[bank] = true;
    route->bank_claimed = true;
    return 0;
}

static int allocate_tables(struct arm_smmu_v2_route *route, device_t *dev)
{
    int rc = dma_set_mask(dev, DMA_MASK_32BIT);
    if (rc)
        return rc;
    route->dma.base = dma_alloc_coherent_aligned(dev, XHCI_PLATFORM_DMA_BYTES,
                                                 PAGE_SIZE, &route->dma_pa);
    if (!route->dma.base)
        return -ENOMEM;
    if (route->dma_pa & (XHCI_PLATFORM_DMA_BYTES - 1U))
        return -ERANGE;
    route->dma.base_pa = route->dma_pa;
    if (route->firmware_identity)
        return 0;
    route->tables = dma_alloc_coherent_aligned(dev, 2 * PAGE_SIZE, PAGE_SIZE,
                                               &route->tables_pa);
    if (!route->tables)
        return -ENOMEM;
    uint64_t *l1 = route->tables;
    uint64_t *l2 = l1 + PAGE_SIZE / sizeof(*l1);
    l1[route->dma_pa >> 30] = (route->tables_pa + PAGE_SIZE) | SMMU_LPAE_TABLE;
    l2[(route->dma_pa >> 21) & 511U] = route->dma_pa | SMMU_LPAE_DMA_BLOCK;
    dma_sync_for_device(route->tables, 2 * PAGE_SIZE);
    return 0;
}

static int smmu_v2_prepare_locked(struct arm_smmu_v2_route *route, device_t *dev,
                                  struct arm_smmu_v2_controller *smmu,
                                  uint16_t sid)
{
    if (route->slot_claimed)
        return -EBUSY;
    if (!route->log_prefix)
        route->log_prefix = smmu->log_prefix ? smmu->log_prefix : "[ARM-SMMUv2]";
    if (smmu->size < PAGE_SIZE)
        return -ENXIO;
    volatile uint8_t *registers = smmu->registers;
    size_t bytes = smmu->size;
    route->controller = smmu;
    route->group0 = registers;
    route->sid = sid;
    uint32_t id0, cr0;
    if (read32(route, registers + SMMU_ID0, &id0) ||
        read32(route, registers + SMMU_CR0, &cr0))
        return -EIO;
    unsigned groups = id0 & 0xffU;
    if (cr0 == 0xffffffffU || id0 == 0xffffffffU || !(id0 & SMMU_ID0_SMS) ||
        !groups)
        return -ENODEV;
    if (cr0 & SMMU_CR0_CLIENTPD)
        return 0;

    route->extended = (cr0 & SMMU_CR0_EXID) != 0;
    uint32_t sid_mask = route->extended ? 0xffffU : 0x7fffU;
    unsigned matches = 0;
    unsigned slot = groups, empty = groups;
    uint32_t matched_smr = 0, matched_s2cr = 0;
    bool referenced[ARM_SMMU_V2_MAX_BANKS] = {0};
    for (unsigned i = 0; i < groups; i++) {
        uint32_t smr, s2cr;
        if (read32(route, registers + SMMU_SMR(i), &smr) ||
            read32(route, registers + SMMU_S2CR(i), &s2cr))
            return -EIO;
        if (!valid_stream(route->extended, smr, s2cr)) {
            if (empty == groups && !smmu->slots[i])
                empty = i;
            continue;
        }
        unsigned bank = s2cr & SMMU_S2CR_BANK_MASK;
        if ((s2cr & SMMU_S2CR_TYPE_MASK) == SMMU_S2CR_TRANSLATE &&
            bank < ARM_SMMU_V2_MAX_BANKS)
            referenced[bank] = true;
        uint32_t unmasked = sid_mask & ~(smr >> 16);
        if (((sid ^ smr) & unmasked) == 0) {
            matches++;
            slot = i;
            matched_smr = smr;
            matched_s2cr = s2cr;
        }
    }
    uint32_t type = matched_s2cr & SMMU_S2CR_TYPE_MASK;
    if ((!matches && !(cr0 & SMMU_CR0_USFCFG)) ||
        (matches == 1 && type == SMMU_S2CR_BYPASS))
        return 0;

    klog_event(KLOG_INFO, NULL, "%s SMMU stream 0x%x: matches=%u SMR=0x%x S2CR=0x%x\n",
               route->log_prefix, sid, matches, matched_smr, matched_s2cr);
    if (matches > 1 || (matches && (((matched_smr >> 16) & sid_mask) ||
        (type != SMMU_S2CR_FAULT && type != SMMU_S2CR_TRANSLATE))) ||
        (!matches && empty == groups))
        return -EOPNOTSUPP;
    route->slot = matches ? slot : empty;
    if (smmu->slots[route->slot])
        return -EBUSY;
    smmu->slots[route->slot] = true;
    route->slot_claimed = true;
    uint32_t id1, id2;
    if (read32(route, registers + SMMU_SMR(route->slot), &route->saved_smr) ||
        read32(route, registers + SMMU_S2CR(route->slot), &route->saved_s2cr) ||
        read32(route, registers + SMMU_ID1, &id1) ||
        read32(route, registers + SMMU_ID2, &id2))
        return -EIO;
    if (matches && (matched_smr != route->saved_smr ||
                    matched_s2cr != route->saved_s2cr))
        return -EAGAIN;
    if (!matches && valid_stream(route->extended, route->saved_smr,
                                 route->saved_s2cr))
        return -EAGAIN;
    unsigned ipa_size = id2 & 0xfU;
    klog_event(KLOG_INFO, NULL, "%s SMMU geometry: ID1=0x%x ID2=0x%x MMIO=0x%lx\n",
               route->log_prefix, id1, id2, (unsigned long)bytes);
    if (!(id0 & SMMU_ID0_STAGE1) || !(id2 & SMMU_ID2_4K_TABLES) || ipa_size > 5U)
        return -EOPNOTSUPP;
    int rc = select_context(route, bytes, id0, id1, referenced);
    if (rc)
        return rc;
    rc = allocate_tables(route, dev);
    if (rc) {
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU DMA arena allocation failed (%d)\n",
                   route->log_prefix, rc);
        return rc;
    }
    rc = route->firmware_identity ? 0 : program_context(route, ipa_size);
    if (rc) {
        route->setup_failed = route->dirty_context != 0;
        klog_event(KLOG_WARN, NULL, "[WARN] %s SMMU context %u setup failed (%d)%s\n", route->log_prefix,
                   route->bank, rc,
                   route->setup_failed
                       ? "; bank quarantined before stream activation" : "");
        return rc;
    }
    route->dma.activate = activate_stream;
    return 0;
}

static int smmu_v2_stream_attach(void *context, struct device *consumer,
                                 uint32_t stream_id, int owner, void **out)
{
    (void)owner;
    struct arm_smmu_v2_controller *smmu = context;
    if (!smmu || !out || stream_id > 0xffffU)
        return -EINVAL;
    struct arm_smmu_v2_route *route = kcalloc(1, sizeof(*route));
    if (!route)
        return -ENOMEM;
    route->log_prefix = smmu->log_prefix ? smmu->log_prefix : "[ARM-SMMUv2]";
    mutex_lock(&smmu->lock);
    int rc = smmu_v2_prepare_locked(route, consumer, smmu, (uint16_t)stream_id);
    if (rc) {
        if (route->slot_claimed) {
            if (route->bank_claimed)
                smmu->banks[route->bank] = false;
            if (route->firmware_bank_held)
                smmu->firmware_refs[route->saved_s2cr & SMMU_S2CR_BANK_MASK]--;
            smmu->slots[route->slot] = false;
        }
        mutex_unlock(&smmu->lock);
        dma_free_coherent_aligned(route->tables, 2 * PAGE_SIZE, route->tables_pa);
        dma_free_coherent_aligned(route->dma.base, XHCI_PLATFORM_DMA_BYTES,
                                  route->dma_pa);
        kfree(route);
        return rc;
    }
    mutex_unlock(&smmu->lock);
    *out = route;
    return 0;
}

static int smmu_v2_stream_activate(void *domain)
{
    return smmu_v2_activate(domain);
}

static int smmu_v2_stream_detach(void *domain)
{
    struct arm_smmu_v2_route *route = domain;
    if (!route)
        return -EINVAL;
    int rc = smmu_v2_release(route);
    if (!rc)
        kfree(route);
    return rc;
}

static int smmu_v2_stream_fault(void *domain, struct iommu_fault *fault)
{
    if (!domain || !fault)
        return -EINVAL;
    *fault = (struct iommu_fault){0};
    smmu_v2_report_fault(domain);
    return 0;
}

static int smmu_v2_stream_dma(void *domain, void **base, void **dma_handle,
                              uint64_t *address, size_t *size)
{
    struct arm_smmu_v2_route *route = domain;
    if (!route || !base)
        return -EINVAL;
    if (!route->dma.base)
        return -ENODEV;
    *base = route->dma.base;
    if (dma_handle)
        *dma_handle = &route->dma;
    if (address)
        *address = route->dma_pa;
    if (size)
        *size = XHCI_PLATFORM_DMA_BYTES;
    return 0;
}

static const struct iommu_stream_ops arm_smmu_v2_stream_ops = {
    .attach     = smmu_v2_stream_attach,
    .activate   = smmu_v2_stream_activate,
    .detach     = smmu_v2_stream_detach,
    .fault_poll = smmu_v2_stream_fault,
    .dma_info   = smmu_v2_stream_dma,
};

int arm_smmu_v2_probe_with_mmio(struct device *dev, const char *provider_name,
                                const char *log_prefix,
                                const struct arm_smmu_v2_mmio_ops *mmio)
{
    if (!dev || !provider_name || !provider_name[0])
        return -EINVAL;
    const resource_t *res = device_get_resource(dev, RES_MMIO, 0);
    if (!res)
        return -ENODEV;
    volatile uint8_t *registers = device_map_resource(dev, res);
    if (!registers)
        return -ENXIO;
    struct arm_smmu_v2_controller *smmu = kcalloc(1, sizeof(*smmu));
    if (!smmu)
        return -ENOMEM;
    *smmu = (struct arm_smmu_v2_controller){
        .provider_name = provider_name,
        .log_prefix = log_prefix,
        .mmio = mmio,
        .registers = registers,
        .size = res->end - res->start + 1U,
    };
    mutex_init(&smmu->lock);
    int rc = iommu_stream_provider_register(dev, provider_name,
                                            &arm_smmu_v2_stream_ops, smmu);
    if (rc) {
        kfree(smmu);
        return rc;
    }
    dev->drv_priv = smmu;
    return 0;
}

int arm_smmu_v2_remove(struct device *dev)
{
    if (!dev)
        return -EINVAL;
    struct arm_smmu_v2_controller *smmu = dev->drv_priv;
    if (smmu) {
        int rc = iommu_stream_provider_unregister(smmu->provider_name);
        if (rc)
            return rc;
    }
    kfree(smmu);
    dev->drv_priv = NULL;
    return 0;
}

static int generic_smmu_v2_probe(device_t *dev)
{
    return arm_smmu_v2_probe_with_mmio(dev, "arm-smmu-v2", "[SMMUv2]", NULL);
}

static int generic_smmu_v2_remove(device_t *dev)
{
    return arm_smmu_v2_remove(dev);
}

static const firmware_device_id_t generic_smmu_v2_ids[] = {
    {.id = "arm,mmu-500"},
    {.id = "arm,smmu-v2"},
    {0},
};

static const driver_t arm_smmu_v2_driver = {
    .name = "arm-smmu-v2",
    .bus = &platform_bus,
    .firmware_ids = generic_smmu_v2_ids,
    .probe = generic_smmu_v2_probe,
    .remove = generic_smmu_v2_remove,
};

DRIVER_REGISTER(arm_smmu_v2_driver);
#endif /* CONFIG_AARCH64 && !CONFIG_NOMMU */
