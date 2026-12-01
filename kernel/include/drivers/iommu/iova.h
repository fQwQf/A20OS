/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_CORE_IOVA_H
#define _DRIVERS_CORE_IOVA_H

#include "core/types.h"

/*
 * Page-granular first-fit IOVA allocator.
 *
 * The allocator owns no memory: the caller supplies a bitmap large enough for
 * @pages, and serializes map/unmap itself (the IOMMU domain spinlock in the
 * current user).  This keeps the allocator usable from atomic map paths and
 * makes it deterministic to test on the host.
 */
struct iova_allocator {
    uint64_t base;          /* first device address; page aligned */
    uint64_t *bitmap;
    uint32_t pages;         /* total addressable pages */
    uint32_t words;         /* ceil(pages / 64) */
    uint32_t page_size;     /* bytes per page, power of two */
};

/* @bitmap must hold ceil(pages/64) uint64_t words and stay live as long as
 * the allocator.  @base and @page_size must be page aligned. */
int iova_allocator_init(struct iova_allocator *a, uint64_t base,
                        uint32_t pages, uint64_t *bitmap,
                        uint32_t page_size);
/* Allocate @pages contiguous pages aligned to @align_pages (power of two,
 * 1..pages).  Returns 0 and the device address, -ENOSPC when no aligned run
 * fits, or -EINVAL on malformed input. */
int iova_alloc(struct iova_allocator *a, uint32_t pages,
               uint32_t align_pages, uint64_t *out_address);
/* Release an exact allocation.  Fails without modifying the bitmap when the
 * range is outside the window or any page is not currently allocated. */
int iova_free(struct iova_allocator *a, uint64_t address, uint32_t pages);
/* True when every page in the range is currently allocated. */
bool iova_range_allocated(const struct iova_allocator *a, uint64_t address,
                          uint32_t pages);

#endif /* _DRIVERS_CORE_IOVA_H */
