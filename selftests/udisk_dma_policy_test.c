/* Host test for the udisk DMA-mode policy.
 *
 * IOMMU is always preferred.  Without an IOMMU, identity DMA is an explicit
 * policy switch; the caller may require IOMMU and fail closed instead.
 */
#include "drivers/block/udisk_dma.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(udisk_dma_select(true, true) == UDISK_DMA_IOMMU);
    assert(udisk_dma_select(true, false) == UDISK_DMA_IOMMU);
    assert(udisk_dma_select(false, true) == UDISK_DMA_IDENTITY);
    assert(udisk_dma_select(false, false) == UDISK_DMA_UNSUPPORTED);
    printf("UDISK_DMA_POLICY_TEST: PASS\n");
    return 0;
}
