/* SPDX-License-Identifier: Apache-2.0 */
#include "core/types.h"
#include "core/errno.h"
#include "core/string.h"
#include "drivers/iommu/iova.h"

static bool iova_page_set(const struct iova_allocator *a, uint32_t page)
{
    return (a->bitmap[page / 64] >> (page % 64)) & 1U;
}

static void iova_page_update(struct iova_allocator *a, uint32_t page, int set)
{
    uint64_t bit = 1ULL << (page % 64);
    if (set)
        a->bitmap[page / 64] |= bit;
    else
        a->bitmap[page / 64] &= ~bit;
}

int iova_allocator_init(struct iova_allocator *a, uint64_t base,
                        uint32_t pages, uint64_t *bitmap,
                        uint32_t page_size)
{
    if (!a || !bitmap || !pages || !page_size ||
        (page_size & (page_size - 1)) || (base & (page_size - 1)) ||
        base > UINT64_MAX - (uint64_t)pages * page_size)
        return -EINVAL;
    a->base = base;
    a->bitmap = bitmap;
    a->pages = pages;
    a->words = (pages + 63U) / 64U;
    a->page_size = page_size;
    memset(bitmap, 0, a->words * sizeof(*bitmap));
    return 0;
}

int iova_alloc(struct iova_allocator *a, uint32_t pages,
               uint32_t align_pages, uint64_t *out_address)
{
    if (!a || !out_address || !pages || pages > a->pages ||
        !align_pages || (align_pages & (align_pages - 1)))
        return -EINVAL;
    for (uint32_t start = 0; start + pages <= a->pages; start++) {
        if (start & (align_pages - 1))
            continue;
        uint32_t run = 0;
        while (run < pages && !iova_page_set(a, start + run))
            run++;
        if (run != pages)
            continue;
        for (uint32_t i = 0; i < pages; i++)
            iova_page_update(a, start + i, 1);
        *out_address = a->base + (uint64_t)start * a->page_size;
        return 0;
    }
    return -ENOSPC;
}

static bool iova_range_valid(const struct iova_allocator *a, uint64_t address,
                             uint32_t pages)
{
    if (!a || !pages || pages > a->pages ||
        address < a->base ||
        (address - a->base) % a->page_size)
        return false;
    uint64_t start = (address - a->base) / a->page_size;
    return start <= a->pages - pages;
}

bool iova_range_allocated(const struct iova_allocator *a, uint64_t address,
                          uint32_t pages)
{
    if (!iova_range_valid(a, address, pages))
        return false;
    uint32_t start = (uint32_t)((address - a->base) / a->page_size);
    for (uint32_t i = 0; i < pages; i++)
        if (!iova_page_set(a, start + i))
            return false;
    return true;
}

int iova_free(struct iova_allocator *a, uint64_t address, uint32_t pages)
{
    if (!iova_range_allocated(a, address, pages))
        return -EINVAL;
    uint32_t start = (uint32_t)((address - a->base) / a->page_size);
    for (uint32_t i = 0; i < pages; i++)
        iova_page_update(a, start + i, 0);
    return 0;
}
