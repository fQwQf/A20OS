/* The reset/firmware can leave cookie configuration bits set before host DP starts. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn_cc.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_qmi.h"

#define BAR ((uintptr_t)0x40000000)
#define CMEM 0x200000U
#define SPT 0x70000000U
#define REO_CFG1 0xa38054U
#define WBM_CONVERT 0xa34094U

static uint32_t window, regs[0x1000000 / 4];
static unsigned allocations, writes;
static bool drop_entry;
void klog(int level, const char *format, ...) { (void)level; (void)format; }
bool surface_wcn_reset_register_allowed(unsigned off) { (void)off; return false; }
bool surface_wcn_dp_register_allowed(unsigned off) { (void)off; return false; }

static unsigned selected(const volatile void *reg)
{
    uintptr_t off = (uintptr_t)reg - BAR;
    assert(off >= 0x80000 && off < 0x100000);
    return ((window & 63U) << 19) | (off & 0x7ffff);
}

int surface_wcn_try_read32(const volatile void *reg, uint32_t *value)
{
    *value = (uintptr_t)reg == BAR + SURFACE_WCN_CE_WINDOW ? window : regs[selected(reg)/4];
    return 0;
}

int surface_wcn_try_write32(volatile void *reg, uint32_t value)
{
    if ((uintptr_t)reg == BAR + SURFACE_WCN_CE_WINDOW) {
        window = value;
        return 0;
    }
    unsigned off = selected(reg);
    if (off >= CMEM && off < CMEM + 4096) {
        assert(off < CMEM + SURFACE_WCN_CC_PAGES * 4);
        writes++;
        if (drop_entry && off == CMEM + 4)
            return 0;
    }
    regs[off/4] = value;
    return 0;
}

int surface_pcie_smmu_alloc(struct surface_pcie_smmu *s, struct device *d, size_t size,
                            uint32_t *addr)
{
    (void)s; (void)d;
    assert(size == SURFACE_WCN_CC_PAGES * 4096);
    allocations++;
    *addr = SPT;
    return 0;
}

int main(void)
{
    struct surface_wcn_pcie port = {.bar=(void *)BAR,
        .dma={.arena=(void *)1, .arena_dma=1, .firmware_owned=true}};
    struct surface_wcn_qmi qmi = {.devmem_valid=true, .devmem={{CMEM, 4096}}};
    for (unsigned enables = 0; enables < 4; enables++) {
        struct surface_wcn_cc cc = {0};
        allocations = writes = 0;
        regs[REO_CFG1/4] = (enables & 1) ? 3U << 19 : 0;
        regs[WBM_CONVERT/4] = (enables & 2) ? 0x100U : 0;
        assert(!surface_wcn_cc_prepare(&cc, &port, NULL, &qmi));
        assert(!surface_wcn_cc_prepare(&cc, &port, NULL, &qmi));
        assert(allocations == 1 && writes == SURFACE_WCN_CC_PAGES);
        for (unsigned i = 0; i < writes; i++)
            assert(regs[CMEM/4+i] == (SPT >> 12) + i);
        assert(!surface_wcn_cc_enable(&cc) && cc.enabled);
        assert(regs[0xa38050/4] == CMEM && regs[0xa34040/4] == CMEM);
        assert((regs[WBM_CONVERT/4] & 0x13a) == 0x13a);
    }
    struct surface_wcn_cc cc = {0};
    qmi.devmem[0].start += 4096;
    assert(surface_wcn_cc_prepare(&cc, &port, NULL, &qmi) == -EBUSY);
    qmi.devmem[0].start = CMEM;
    regs[REO_CFG1/4] = ~0U;
    assert(surface_wcn_cc_prepare(&cc, &port, NULL, &qmi) == -EIO);
    regs[REO_CFG1/4] = 0;
    regs[CMEM/4+1] = 0;
    drop_entry = true;
    assert(surface_wcn_cc_prepare(&cc, &port, NULL, &qmi) == -EIO);
    assert(cc.failed && !cc.prepared && !cc.enabled);
    assert(surface_wcn_cc_enable(&cc) == -ENODEV);
    puts("PASS: inherited REO/WBM enables, owned PPT range, conflicting grant and lost write");
}
