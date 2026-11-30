/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_BLOCK_UDISK_DMA_H
#define _DRIVERS_BLOCK_UDISK_DMA_H

#include "core/types.h"

enum udisk_dma_mode {
    UDISK_DMA_UNSUPPORTED = 0,
    UDISK_DMA_IOMMU,
    UDISK_DMA_IDENTITY,
};

/* Prefer an IOMMU IOVA.  Without an IOMMU, identity DMA is only used when
 * the boot policy allows it; the caller must always pass a private contiguous
 * bounce buffer, never a VFS/kernel virtual address. */
static inline enum udisk_dma_mode udisk_dma_select(bool has_iommu,
                                                   bool identity_allowed)
{
    if (has_iommu)
        return UDISK_DMA_IOMMU;
    return identity_allowed ? UDISK_DMA_IDENTITY : UDISK_DMA_UNSUPPORTED;
}

#endif /* _DRIVERS_BLOCK_UDISK_DMA_H */
