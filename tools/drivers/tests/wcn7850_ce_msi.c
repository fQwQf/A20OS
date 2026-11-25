/* WCN7850 CE interrupt programming observed at the HAL register boundary. */
#include <assert.h>
#include <stdio.h>
#include "surface_wcn.h"
#include "surface_wcn_ce.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_qmi.h"

static uint32_t regs[0xa000 / 4];
static struct surface_wcn_pcie port;

int surface_wcn_reg_write32(struct surface_wcn_pcie *p, unsigned offset, uint32_t value)
{
    assert(p == &port);
    if (offset >= SURFACE_WCN_CE_SHADOW_BASE && offset < SURFACE_WCN_CE_SHADOW_BASE + 28)
        return 0;
    assert(offset >= 0x1b80000 && offset < 0x1b8a000 && !(offset & 3));
    regs[(offset - 0x1b80000)/4] = value;
    return 0;
}
int surface_wcn_reg_read32(struct surface_wcn_pcie *p, unsigned offset, uint32_t *value)
{
    assert(p == &port && offset >= 0x1b80000 && offset < 0x1b8a000 && !(offset & 3));
    *value = regs[(offset - 0x1b80000)/4];
    return 0;
}
int surface_pcie_smmu_alloc(struct surface_pcie_smmu *dma, struct device *dev, size_t bytes, uint32_t *iova)
{
    assert(dma == &port.dma && bytes <= 0x200000);
    *iova = 0x200000;
    return 0;
}
int surface_pcie_smmu_write(struct surface_pcie_smmu *dma, uint32_t iova, const void *data, size_t bytes)
{
    assert(dma == &port.dma && iova >= 0x200000 && iova + bytes <= 0x400000 && data);
    return 0;
}
void klog(int level, const char *format, ...) {}

int main(void)
{
    struct surface_wcn_qmi qmi = {0};
    struct surface_wcn_ce ce = {0};
    port.active_msi_cap = 0x50;
    assert(!surface_wcn_ce_prepare(&ce, &port, NULL, &qmi));
    assert(!surface_wcn_ce_start(&ce));
    for (unsigned i = 0; i < SURFACE_WCN_CE_RINGS; i++) {
        const struct surface_wcn_ce_ring *r = &ce.ring[i];
        uint32_t *base = regs + (r->regs - 0x1b80000)/4;
        assert(base[0x10/4] & 64);
        if (r->ce_id == 4) {
            assert(!base[0x4c/4] && !base[0x30/4]);
            continue;
        }
        assert(base[0x48/4] == SURFACE_WCN_PCIE_CFG_BASE);
        assert(base[0x4c/4] == 256 && base[0x50/4] == 3 + r->ce_id);
        if (r->status)
            assert(base[0x24/4] == 0x02000004);
        else if (r->words == 2) {
            assert(base[0x30/4] == 0x04000000);
            assert(base[0x34/4] == (r->ce_id == 1 ? 1018 : 122));
        } else
            assert(base[0x30/4] == 4);
    }
    puts("PASS: CE0..3 MSI targets, vector data, RX thresholds and polled CE4");
}
