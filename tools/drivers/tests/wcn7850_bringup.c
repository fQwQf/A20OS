/* Exercise WMI checkpoints and DP preparation without physical hardware. */
#include <assert.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn_dp.h"
#include "surface_wcn_reo.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_qmi.h"
#include "surface_wcn_wmi.h"

static unsigned sends, allocs, releases;
static bool reject_bank;
static uint32_t ring_bytes;
#define RINGS 0x10000000U
#define LINKS 0x20000000U

void klog(int level, const char *format, ...) {}
int surface_wcn_htc_send(struct surface_wcn_htc *htc, unsigned svc, const void *body, size_t bytes)
{
    const uint32_t *cmd = body;
    assert(svc == SURFACE_WCN_HTC_WMI && bytes == 12);
    assert(cmd[0] == 0x1d001 && cmd[1] == 0x950004 && cmd[2] == 0xa2078501U+sends);
    sends++;
    return 0;
}
int surface_pcie_smmu_alloc(struct surface_pcie_smmu *dma, struct device *dev, size_t n, uint32_t *addr)
{
    allocs++;
    if (allocs & 1) {
        assert(n < (8U<<20));
        ring_bytes = n;
        *addr = RINGS;
    } else {
        assert(n == (4U<<20));
        if (reject_bank)
            return -ENOMEM;
        *addr = LINKS;
    }
    dma->extra_count++;
    return 0;
}
int surface_pcie_smmu_release_unpublished(struct surface_pcie_smmu *dma, unsigned first)
{
    assert(first == 3 && dma->extra_count == 4);
    dma->extra_count = first;
    releases++;
    return 0;
}
int surface_pcie_smmu_write(struct surface_pcie_smmu *dma, uint32_t addr, const void *data, size_t n)
{
    assert(addr >= RINGS && addr+n <= RINGS+ring_bytes);
    if (addr == RINGS) {
        uint32_t address;
        memcpy(&address, data, 4);
        assert(address == LINKS);
    }
    return 0;
}
int main(void)
{
    struct surface_wcn_pcie port = {0};
    struct surface_wcn_qmi qmi = {0};
    struct surface_wcn_dp dp = {0};
    port.dma.extra_count = 3;
    reject_bank = true;
    assert(surface_wcn_dp_prepare(&dp,&port,0,&qmi) == -ENOMEM && releases == 1);
    assert(!dp.iova && !qmi.shadow_count);
    reject_bank = false;
    assert(!surface_wcn_dp_prepare(&dp,&port,0,&qmi) && dp.link_descriptors == LINKS);

    assert(!(dp.reo_queues & 127U));
    assert(dp.reo_queues >= dp.lmac[SURFACE_WCN_LMAC_RINGS-1].device_pointer + 64);
    assert(dp.reo_queues + SURFACE_WCN_REO_POOL_BYTES == RINGS + ring_bytes);
    assert(dp.reo_queues - RINGS > (4U<<20) && ring_bytes <= (6U<<20));

    struct surface_wcn_htc htc = {.wmi_endpoint=2};
    struct surface_wcn_wmi wmi = {.htc=&htc};
    assert(!surface_wcn_wmi_checkpoint(&wmi,1,1));
    assert(surface_wcn_wmi_checkpoint(&wmi,1,201) && !sends);
    assert(surface_wcn_wmi_checkpoint(&wmi,2,202) && !sends);
    wmi = (struct surface_wcn_wmi){.htc=&htc};
    htc.endpoint[2].credits = 2;
    assert(!surface_wcn_wmi_checkpoint(&wmi,1,1) && sends == 1);
    uint32_t reply[] = {0x1d001,0x360004,0xa2078501};
    assert(!surface_wcn_wmi_receive(&wmi,reply,sizeof(reply)));
    assert(surface_wcn_wmi_checkpoint(&wmi,1,2));
    assert(!surface_wcn_wmi_checkpoint(&wmi,2,3) && sends == 2);
    assert(!surface_wcn_wmi_receive(&wmi,reply,sizeof(reply)));
    assert(!surface_wcn_wmi_checkpoint(&wmi,2,4));
    reply[2]++;
    assert(!surface_wcn_wmi_receive(&wmi,reply,sizeof(reply)));
    assert(surface_wcn_wmi_checkpoint(&wmi,2,5) && sends == 2);
    for (unsigned stage=3; stage<=9; stage++) {
        assert(!surface_wcn_wmi_checkpoint(&wmi,stage,stage*10) && sends==stage);
        assert(!surface_wcn_wmi_receive(&wmi,reply,sizeof(reply)));
        assert(!surface_wcn_wmi_checkpoint(&wmi,stage,stage*10+1));
        reply[2]++;
        assert(!surface_wcn_wmi_receive(&wmi,reply,sizeof(reply)));
        assert(surface_wcn_wmi_checkpoint(&wmi,stage,stage*10+2));
    }
}
