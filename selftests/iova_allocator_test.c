/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdint.h>

#include "core/errno.h"
#include "drivers/iommu/iova.h"

#define TEST_PAGES 128
#define TEST_PAGE_SIZE 4096
#define TEST_BASE 0x01000000ULL

static uint64_t bitmap[(TEST_PAGES + 63) / 64];

int main(void)
{
    struct iova_allocator a;
    uint64_t address = 0;

    assert(iova_allocator_init(&a, TEST_BASE, TEST_PAGES, bitmap,
                               TEST_PAGE_SIZE) == 0);
    /* First fit. */
    assert(iova_alloc(&a, 1, 1, &address) == 0);
    assert(address == TEST_BASE);
    assert(iova_alloc(&a, 2, 1, &address) == 0);
    assert(address == TEST_BASE + TEST_PAGE_SIZE);
    assert(iova_range_allocated(&a, TEST_BASE, 3));
    /* Exact release and reuse of the hole. */
    assert(iova_free(&a, TEST_BASE, 1) == 0);
    assert(!iova_range_allocated(&a, TEST_BASE, 1));
    assert(iova_alloc(&a, 1, 1, &address) == 0);
    assert(address == TEST_BASE);
    /* Alignment skips the occupied first pages. */
    assert(iova_free(&a, TEST_BASE, 1) == 0);
    assert(iova_free(&a, TEST_BASE + TEST_PAGE_SIZE, 2) == 0);
    /* Occupy the first page so an aligned allocation must skip to page 4. */
    assert(iova_alloc(&a, 1, 1, &address) == 0);
    assert(address == TEST_BASE);
    assert(iova_alloc(&a, 2, 4, &address) == 0);
    assert(address == TEST_BASE + 4 * TEST_PAGE_SIZE);
    /* Double free and unallocated ranges are rejected without side effects. */
    assert(iova_free(&a, TEST_BASE, 1) == 0);
    assert(iova_free(&a, TEST_BASE, 1) == -EINVAL);
    assert(iova_free(&a, TEST_BASE + 6 * TEST_PAGE_SIZE, 1) == -EINVAL);
    assert(iova_free(&a, TEST_BASE + 4 * TEST_PAGE_SIZE, 2) == 0);
    /* Exhaustion. */
    assert(iova_alloc(&a, TEST_PAGES - 1, 1, &address) == 0);
    assert(iova_alloc(&a, 1, 1, &address) == 0);
    assert(iova_alloc(&a, 1, 1, &address) == -ENOSPC);
    assert(iova_alloc(&a, 0, 1, &address) == -EINVAL);
    assert(iova_alloc(&a, 1, 3, &address) == -EINVAL);
    return 0;
}
