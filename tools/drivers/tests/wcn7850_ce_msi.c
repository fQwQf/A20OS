/* WCN7850 CE interrupt programming observed at the HAL register boundary. */
#include <assert.h>
#include <stdio.h>
#include "wcn7850_bus.h"
#include "wcn7850_ce.h"
#include "wcn7850_qmi.h"

static uint32_t regs[0xa000 / 4];
/* Independent host bridge: neither MSI address nor message base matches Romulus. */
struct wcn7850_dma { uint32_t base; };
struct wcn7850_bus { struct wcn7850_dma dma; uint32_t msi_address, msi_data; };
static struct wcn7850_bus port = {.dma = {0x2400000}, .msi_address = 0xfee01000, .msi_data = 32};

struct wcn7850_dma *wcn7850_bus_dma(struct wcn7850_bus *bus) { return &bus->dma; }

bool wcn7850_bus_msi(struct wcn7850_bus *bus, unsigned vector, struct wcn7850_msi *message)
{
    *message = (struct wcn7850_msi){bus->msi_address, bus->msi_data + vector};
    return true;
}

int wcn7850_reg_write32(struct wcn7850_bus *p, unsigned offset, uint32_t value)
{
    assert(p == &port);
    if (offset >= WCN7850_CE_SHADOW_BASE && offset < WCN7850_CE_SHADOW_BASE + 28)
        return 0;
    assert(offset >= 0x1b80000 && offset < 0x1b8a000 && !(offset & 3));
    regs[(offset - 0x1b80000)/4] = value;
    return 0;
}
int wcn7850_reg_read32(struct wcn7850_bus *p, unsigned offset, uint32_t *value)
{
    assert(p == &port && offset >= 0x1b80000 && offset < 0x1b8a000 && !(offset & 3));
    *value = regs[(offset - 0x1b80000)/4];
    return 0;
}
int wcn7850_dma_alloc(struct wcn7850_dma *dma, struct device *dev, size_t bytes, uint32_t *iova)
{
    assert(dma == &port.dma && bytes <= 0x200000);
    *iova = dma->base;
    return 0;
}
int wcn7850_dma_write(struct wcn7850_dma *dma, uint32_t iova, const void *data, size_t bytes)
{
    assert(dma == &port.dma && iova >= dma->base && iova + bytes <= dma->base + 0x200000 && data);
    return 0;
}
void klog(int level, const char *format, ...) {}

int main(void)
{
    struct wcn7850_qmi qmi = {0};
    struct wcn7850_ce ce = {0};
    assert(!wcn7850_ce_prepare(&ce, &port, NULL, &qmi));
    assert(!wcn7850_ce_start(&ce));
    for (unsigned i = 0; i < WCN7850_CE_RINGS; i++) {
        const struct wcn7850_ce_ring *r = &ce.ring[i];
        uint32_t *base = regs + (r->regs - 0x1b80000)/4;
        assert(base[0x10/4] & 64);
        if (r->ce_id == 4) {
            assert(!base[0x4c/4] && !base[0x30/4]);
            continue;
        }
        assert(base[0x48/4] == port.msi_address);
        assert(base[0x4c/4] == 256 && base[0x50/4] == port.msi_data + 3 + r->ce_id);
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
