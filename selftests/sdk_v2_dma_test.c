/* Host test for Stable Driver SDK v2 DMA domain segment routing and
 * physical-to-PFN translation on nonzero physical RAM bases.
 */
#include "drivers/core/driver_core.h"
#include "driver-sdk/a20_drv_sdk_v2.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/core/dma_mapping.h"
#include "drivers/iommu.h"
#include "mm/frame.h"
#include "core/errno.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

pfa_t pfa;

static uint16_t g_seen_segment;
static uint16_t g_seen_requester;
static pfn_t g_mapped_pfns[8];
static size_t g_mapped_count;
static int g_domain_alloc_called;

void *kmalloc(size_t size) { return malloc(size); }
void kfree(void *ptr) { free(ptr); }

int pci_device_location_segment(const device_t *dev, uint16_t *segment,
                                unsigned *bus, unsigned *slot,
                                unsigned *function)
{
    if (!dev || !dev->plat_data)
        return -ENODEV;
    const uint16_t *loc = (const uint16_t *)dev->plat_data;
    if (segment) *segment = loc[0];
    if (bus) *bus = loc[1];
    if (slot) *slot = loc[2];
    if (function) *function = loc[3];
    return 0;
}

static bool stub_routes(uint32_t pci_id) { (void)pci_id; return true; }
static int stub_attach(uint32_t pci_id, int owner) { (void)pci_id; (void)owner; return 0; }
static int stub_detach(uint32_t pci_id, int owner) { (void)pci_id; (void)owner; return 0; }
static int stub_map(uint32_t pci_id, int owner, const pfn_t *pages,
                    uint32_t count, uint64_t *iova)
{
    (void)pci_id; (void)owner; (void)pages; (void)count;
    *iova = 0x200000ULL;
    return 0;
}
static int stub_unmap(uint32_t pci_id, int owner, uint64_t iova, uint32_t count)
{
    (void)pci_id; (void)owner; (void)iova; (void)count;
    return 0;
}
static int stub_fault(uint32_t pci_id, int owner, struct iommu_fault *fault)
{
    (void)pci_id; (void)owner; (void)fault;
    return 0;
}
static int stub_domain_alloc(struct device *dev, struct driver_dma_domain **out)
{
    (void)dev;
    g_domain_alloc_called++;
    *out = (struct driver_dma_domain *)(uintptr_t)0xdeadbeefULL;
    return 0;
}

static const struct iommu_ops g_stub_iommu = {
    .name = "stub-iommu",
    .routes = stub_routes,
    .attach_device = stub_attach,
    .detach_device = stub_detach,
    .map_pages = stub_map,
    .unmap_pages = stub_unmap,
    .fault_poll = stub_fault,
    .domain_alloc = stub_domain_alloc,
};

const struct iommu_ops *iommu_pci_provider(uint16_t segment,
                                           uint16_t requester)
{
    g_seen_segment = segment;
    g_seen_requester = requester;
    return segment == 5 ? &g_stub_iommu : NULL;
}

int driver_dma_map_pages(struct driver_dma_domain *domain, const pfn_t *pages,
                         size_t count, enum driver_dma_direction direction,
                         struct driver_dma_mapping **out)
{
    (void)domain; (void)direction;
    if (count > 8)
        return -EINVAL;
    for (size_t i = 0; i < count; i++)
        g_mapped_pfns[i] = pages[i];
    g_mapped_count = count;
    *out = (struct driver_dma_mapping *)(uintptr_t)0xcafebabeULL;
    return 0;
}

int main(void)
{
    /* Configure a RISC-V/AArch64-style RAM aperture starting at 0x80000000
     * with PFN 0 mapped at range->base (NOT 0x80000). */
    memset(&pfa, 0, sizeof(pfa));
    pfa.nr_ranges = 1;
    pfa.ranges[0].base = 0x80000000ULL;
    pfa.ranges[0].end = 0x80100000ULL;
    pfa.ranges[0].start_pfn = 100;
    pfa.ranges[0].end_pfn = 100 + 256;

    uint16_t seg5_loc[4] = { 5, 0x10, 0x03, 0x2 };
    device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.plat_data = seg5_loc;

    a20_sdk_dma_domain_t domain = NULL;
    assert(drv_sdk_v2_dma_domain_create((a20_sdk_dev_t)&dev, &domain) == 0);
    assert(g_seen_segment == 5);
    assert(g_seen_requester == ((0x10U << 8) | (0x03U << 3) | 0x2U));
    assert(g_domain_alloc_called == 1);
    assert(domain != NULL);

    /* Non-routed segment 0 must fail closed instead of picking segment 5. */
    uint16_t seg0_loc[4] = { 0, 0x10, 0x03, 0x2 };
    dev.plat_data = seg0_loc;
    a20_sdk_dma_domain_t nope = (a20_sdk_dma_domain_t)1;
    assert(drv_sdk_v2_dma_domain_create((a20_sdk_dev_t)&dev, &nope) == -EOPNOTSUPP);
    assert(nope == NULL);

    /* Map physical addresses inside range [0x80000000, 0x80100000). */
    uint64_t pages[2] = { 0x80000000ULL, 0x80002000ULL };
    a20_sdk_dma_mapping_t mapping = NULL;
    assert(drv_sdk_v2_dma_map_pages(domain, pages, 2,
                                    A20_SDK_DMA_BIDIRECTIONAL, &mapping) == 0);
    assert(g_mapped_count == 2);
    assert(g_mapped_pfns[0] == 100 && g_mapped_pfns[1] == 102);
    assert(mapping != NULL);

    /* Reject unaligned and out-of-range physical addresses cleanly. */
    uint64_t unaligned[1] = { 0x80000004ULL };
    assert(drv_sdk_v2_dma_map_pages(domain, unaligned, 1,
                                    A20_SDK_DMA_TO_DEVICE, &mapping) == -EINVAL);
    uint64_t invalid_pa[1] = { 0x1000ULL };
    assert(drv_sdk_v2_dma_map_pages(domain, invalid_pa, 1,
                                    A20_SDK_DMA_TO_DEVICE, &mapping) == -EINVAL);

    printf("SDK_V2_DMA_TEST: PASS\n");
    return 0;
}
