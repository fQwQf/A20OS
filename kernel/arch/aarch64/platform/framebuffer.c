#include "boot/framebuffer.h"
#include "boot/context.h"
#include "core/arch.h"
#include "core/defs.h"
#include "core/errno.h"
#include "boot_config.h"
extern void *arch_device_map_mmio(uint64_t, size_t, uint32_t);

/* Firmware RAM scanout keeps its existing WB alias. Never return that alias
 * from the MMIO API, and never install a conflicting Device user alias. */
static void *normal_alias(const boot_framebuffer_t *fb, uint64_t attribute) {
#ifdef CONFIG_NOMMU
    (void)fb;
    (void)attribute;
    return NULL;
#else
    if (!fb->aperture_bytes || fb->physical >= 0x100000000ULL ||
        fb->aperture_bytes > 0x100000000ULL - fb->physical)
        return NULL;
    if (attribute == PTE_MAT1 &&
        ((int64_t)fb->physical < (int64_t)PHYS_MEMORY_BASE ||
         fb->physical >= PHYS_MEMORY_END ||
         fb->aperture_bytes > PHYS_MEMORY_END - fb->physical))
        return NULL;
    uint64_t mair;
    __asm__ __volatile__("mrs %0, mair_el1" : "=r"(mair));
    if (((mair >> ((attribute >> A64_ATTRINDX_SHIFT) * 8)) & 255) !=
        (attribute == PTE_MAT1 ? 0xff : 0x44))
        return NULL;
    uint64_t cursor = fb->physical, end = cursor + fb->aperture_bytes;
    while (cursor < end) {
        uintptr_t va = (uintptr_t)(cursor + PAGE_OFFSET);
        uint64_t *table = boot_pgdir, descriptor = 0, span = 0;
        for (unsigned level = 0; level < 4; level++) {
            unsigned shift = 39 - level * 9;
            descriptor = table[(va >> shift) & 511];
            if (!(descriptor & 1))
                return NULL;
            if (level == 3 || !(descriptor & 2)) {
                if (!level || (descriptor & A64_ATTRINDX_MASK) != attribute ||
                    ((descriptor >> 8) & 3) != 3)
                    return NULL;
                span = 1ULL << shift;
                break;
            }
            table =
                (uint64_t *)(uintptr_t)((descriptor & 0x0000fffffffff000ULL) +
                                        PAGE_OFFSET);
        }
        if (!span || (descriptor & 0x0000fffffffff000ULL & ~(span - 1)) !=
                         (cursor & ~(span - 1)))
            return NULL;
        uint64_t next = (cursor & ~(span - 1)) + span;
        cursor = next < end ? next : end;
    }
    return (void *)(uintptr_t)(fb->physical + PAGE_OFFSET);
#endif
}

#ifdef AARCH64_BOOT_SCANOUT_SLOT
/* The slot starts unmapped. Install only the GOP allocation so there is
 * no Device alias for these pages and adjacent memory retains no new alias. */
static uint64_t scanout_l2[512] __attribute__((aligned(4096)));
static uint64_t scanout_edges[2][512] __attribute__((aligned(4096)));

static int map_nc_scanout(const boot_framebuffer_t *fb) {
    int rc = boot_framebuffer_validate(fb);
    if (rc)
        return rc;
    const uint64_t start = (uint64_t)AARCH64_BOOT_SCANOUT_SLOT << 30;
    const uint64_t end = start + (1ULL << 30);
    if (fb->physical < start || fb->physical >= end ||
        fb->aperture_bytes > end - fb->physical)
        return -ENXIO;
    uint64_t *l1 = arch_pte_to_ptr(boot_pgdir[1]);
    uint64_t *slot = &l1[AARCH64_BOOT_SCANOUT_SLOT];
    if (*slot)
        return -EBUSY;
    uint64_t limit = ROUND_UP(fb->physical + fb->aperture_bytes, PAGE_SIZE);
    uint64_t pa = fb->physical;
    unsigned edge = 0;
    uint64_t flags = PTE_R | PTE_W | PTE_MAT2 | PTE_LEAF;
    while (pa < limit) {
        unsigned l2 = arch_pt_vpn(pa, 1);
        uint64_t boundary = ROUND_DOWN(pa, PMD_SIZE) + PMD_SIZE;
        if (!(pa & (PMD_SIZE - 1)) && limit >= boundary) {
            scanout_l2[l2] = arch_pte_block(pa, flags);
            pa = boundary;
            continue;
        }
        uint64_t *pt = scanout_edges[edge++];
        scanout_l2[l2] = arch_pte_from_pa((uintptr_t)pt - PAGE_OFFSET) | PTE_DIR;
        for (; pa < limit && pa < boundary; pa += PAGE_SIZE)
            pt[arch_pt_vpn(pa, 0)] = arch_pte_leaf(pa, flags);
    }
    arch_wmb();
    *slot = arch_pte_from_pa((uintptr_t)scanout_l2 - PAGE_OFFSET) | PTE_DIR;
    arch_tlb_flush();
    return 0;
}
#endif

void *arch_boot_framebuffer_map(const boot_framebuffer_t *fb, unsigned memory) {
    if (boot_framebuffer_validate(fb))
        return NULL;
    if (memory == BOOT_FRAMEBUFFER_RAM)
        return normal_alias(fb, PTE_MAT1);
    if (memory == BOOT_FRAMEBUFFER_NORMAL_NC)
        return normal_alias(fb, PTE_MAT2);
    return memory == BOOT_FRAMEBUFFER_DEVICE
               ? arch_device_map_mmio(fb->physical, (size_t)fb->aperture_bytes,
                                      0)
               : NULL;
}

void *arch_fbcon_map(const boot_framebuffer_t *fb) {
    return arch_boot_framebuffer_map(fb, boot_context_get()->framebuffer_memory);
}

int arch_boot_framebuffer_prepare(const boot_framebuffer_t *fb,
                                  enum boot_framebuffer_memory *memory,
                                  uint64_t dtb, size_t bytes) {
    (void)dtb;
    (void)bytes;
    if (*memory == BOOT_FRAMEBUFFER_FIRMWARE) {
#ifdef AARCH64_BOOT_SCANOUT_SLOT
        if (!map_nc_scanout(fb))
            *memory = BOOT_FRAMEBUFFER_NORMAL_NC;
        else
#endif
            *memory = normal_alias(fb, PTE_MAT1) ? BOOT_FRAMEBUFFER_RAM :
                                                   BOOT_FRAMEBUFFER_DEVICE;
    }
    return arch_boot_framebuffer_map(fb, *memory) ? 0 : -EOPNOTSUPP;
}
int arch_boot_framebuffer_user_flags(const boot_framebuffer_t *fb,
                                     unsigned memory, uintptr_t requested,
                                     uintptr_t *out) {
    if (!arch_boot_framebuffer_map(fb, memory))
        return -EOPNOTSUPP;
    *out = requested & ~(PTE_DEVICE | A64_ATTRINDX_MASK);
    if (memory == BOOT_FRAMEBUFFER_RAM)
        *out |= PTE_MAT1;
    else if (memory == BOOT_FRAMEBUFFER_NORMAL_NC)
        *out |= PTE_MAT2;
    else
        *out |= PTE_DEVICE;
    return 0;
}
int arch_boot_framebuffer_flush(const boot_framebuffer_t *fb, unsigned memory) {
    void *alias = arch_boot_framebuffer_map(fb, memory);
    if (!alias)
        return -EOPNOTSUPP;
    if (memory == BOOT_FRAMEBUFFER_RAM) {
        uintptr_t first = (uintptr_t)alias;
        size_t line = arch_dcache_line_size();
        uintptr_t end = first + (size_t)fb->stride * fb->height;
        first &= ~((uintptr_t)line - 1);
        for (uintptr_t at = first; at < end; at += line)
            __asm__ __volatile__("dc cvac, %0" ::"r"(at) : "memory");
    }
    /* Complete stores and cache maintenance to PoC before scanout consumes it. */
    __asm__ __volatile__("dsb sy" ::: "memory");
    return 0;
}
