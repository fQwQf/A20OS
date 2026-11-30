/* Host test for the segment-namespaced PCI MMIO allocation list.
 *
 * pci_bus.c is included so the production static allocator and interval list
 * are exercised directly.  The host aperture is shared by both test segments,
 * which makes an incorrectly global interval namespace visible: the second
 * segment must be able to allocate the same address range.
 */
#include <assert.h>

#include "../kernel/drivers/bus/pci_bus.c"
#include "core/klog.h"

static unsigned char arena[4096];
static size_t arena_used;

void *kmalloc(size_t size)
{
    size_t aligned = (size + 7U) & ~(size_t)7U;
    if (arena_used + aligned > sizeof(arena))
        return NULL;
    void *ptr = &arena[arena_used];
    arena_used += aligned;
    return ptr;
}

void kfree(void *ptr) { (void)ptr; }

int arch_pci_mmio_window(uint64_t *base, uint64_t *size)
{
    *base = 0x10000000ULL;
    *size = 0x10000ULL;
    return 0;
}

int arch_pci_bar_reachable(uint64_t base, uint64_t size)
{
    (void)base;
    (void)size;
    return 1;
}

uint32_t arch_pci_config_read32(int bus, int dev, int func, uint32_t reg)
{
    (void)bus; (void)dev; (void)func; (void)reg;
    return 0xffffffffU;
}

void arch_pci_config_write32(int bus, int dev, int func, uint32_t reg,
                             uint32_t val)
{
    (void)bus; (void)dev; (void)func; (void)reg; (void)val;
}

int driver_resource_check_range(device_t *owner, const resource_t *resource,
                                uint64_t *busy_end)
{
    (void)owner;
    (void)resource;
    if (busy_end)
        *busy_end = 0;
    return 0;
}

void mutex_lock(mutex_t *lock) { (void)lock; }
void mutex_unlock(mutex_t *lock) { (void)lock; }

int klog_level;
int klog_write_ex(int level, const char *fmt, ...)
{
    (void)level;
    (void)fmt;
    return 0;
}

/* One type-1 bridge at 00:01.0 in segment 0 and 1 with different memory
 * windows.  Register values carry the address bits in [31:20] at [15:4], as
 * real PCI bridge windows do. */
static uint32_t fake_bridge_read(uint16_t segment, int bus, int dev, int func,
                                 uint32_t reg)
{
    if (bus != 0 || dev != 1 || func != 0 ||
        (segment != 0 && segment != 1))
        return 0xffffffffU;
    uint32_t window = segment ? 0x3000U : 0x2000U;
    switch (reg) {
    case 0:
        return 0x12345678U;
    case 0x0c:
        return 1U << 16; /* header type 1 */
    case 0x18:
        return (0x10U << 8) | (0x1fU << 16); /* secondary..subordinate */
    case 0x20:
    case 0x22:
        return window;
    default:
        return 0;
    }
}

int main(void)
{
    uint64_t seg1_first = 0, seg2_first = 0, seg1_second = 0, seg2_second = 0;
    uint64_t reused = 0;

    /* A nonzero segment has no architecture host window: the platform must
     * publish its aperture before BAR allocation may use it. */
    assert(!pci_mmio_aperture_register(1, 0x10000000ULL, 0x10000ULL));
    assert(!pci_mmio_aperture_register(2, 0x10000000ULL, 0x10000ULL));

    assert(!pci_allocate_mmio(1, 0, 0x1000, 0, &seg1_first));
    assert(!pci_allocate_mmio(2, 0, 0x1000, 0, &seg2_first));
    assert(!pci_allocate_mmio(1, 0, 0x1000, 0, &seg1_second));
    assert(!pci_allocate_mmio(2, 0, 0x1000, 0, &seg2_second));

    assert(seg1_first == 0x10000000ULL);
    assert(seg2_first == 0x10000000ULL);
    assert(seg1_second == 0x10001000ULL);
    assert(seg2_second == 0x10001000ULL);

    pci_mmio_release(1, seg1_first, 0x1000);
    assert(!pci_allocate_mmio(1, 0, 0x1000, 0, &reused));
    assert(reused == seg1_first);

    uint64_t window_base = 0, window_length = 0;
    assert(!pci_bridge_mmio_window(1, 0x11, 0x10000000ULL, 0x40000000ULL,
                                   fake_bridge_read, &window_base,
                                   &window_length));
    assert(window_base == 0x30000000ULL && window_length == 0x100000ULL);
    assert(!pci_bridge_mmio_window(0, 0x11, 0x10000000ULL, 0x40000000ULL,
                                   fake_bridge_read, &window_base,
                                   &window_length));
    assert(window_base == 0x20000000ULL && window_length == 0x100000ULL);
    assert(pci_bridge_mmio_window(2, 0x11, 0x10000000ULL, 0x40000000ULL,
                                  fake_bridge_read, &window_base,
                                  &window_length) == -ENODEV);

    printf("PCI_MMIO_SEGMENT_TEST: PASS\n");
    return 0;
}
