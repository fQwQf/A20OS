#ifndef A20_XHCI_PLATFORM_H
#define A20_XHCI_PLATFORM_H

#include "core/types.h"

/* The platform owns this memory until the child controller has stopped.
 * activate() publishes its identity translation after controller reset and
 * before xhci-platform submits any DMA. */
#define XHCI_PLATFORM_DMA_BYTES (2U * 1024U * 1024U)
struct xhci_platform_dma {
    void *base;
    int (*activate)(struct xhci_platform_dma *dma);
};

struct xhci_dwc3_platform_data {
    struct xhci_platform_dma *dma;
};

#endif
