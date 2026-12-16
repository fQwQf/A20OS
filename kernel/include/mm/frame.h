#ifndef _FRAME_H
#define _FRAME_H

#include "core/types.h"
#include "core/consts.h"
#include "core/arch.h"
#include "core/lock.h"

/*
 * A20OS Buddy Physical Frame Allocator
 *
 * Manages physical memory frames using a buddy system.
 * O(1) allocation and free with automatic coalescing.
 * Supports contiguous allocation of 2^order frames.
 * Per-frame reference counting for COW support.
 */

#ifdef CONFIG_WIFI_WCN7850
/* Firmware-owned PCIe DMA requires contiguous backing for WLAN memory. */
#define MAX_ORDER    16   /* 4 KiB to 256 MiB */
#else
#define MAX_ORDER    11   /* 4 KiB to 8 MiB */
#endif
#define PFN_NONE     ((uint32_t)-1)
/* Firmware may fragment RAM around runtime services, ACPI and reserved pools.
 * Keep every usable interval; adapters must fail rather than truncate this cap. */
#define PFA_MAX_RANGES 64

typedef uint32_t pfn_t;

typedef struct {
    paddr_t base;
    paddr_t end;
    pfn_t   start_pfn;
    pfn_t   end_pfn;
} pfa_range_t;

struct pt_meta;

/* Per-frame metadata.
 * prev/next live here instead of inside the free page itself, so a stray
 * write into a freed frame cannot corrupt the buddy free lists.
 *
 * A frame that backs a page-table page instead carries a pointer to that
 * page's descriptor (pt_meta_t, see mm/pt.h).  The two are mutually
 * exclusive by construction: prev/next are only live while the frame is on
 * a buddy free list, and pt is only live while the frame is FRAME_F_PT.
 * Sharing one union keeps the array at 16 bytes per frame, so the
 * single-level model costs no extra memory for the frame table itself. */
typedef struct {
    union {
        struct {
            pfn_t prev;       /* free-list prev (valid when FRAME_F_FREE) */
            pfn_t next;       /* free-list next (valid when FRAME_F_FREE) */
        };
        struct pt_meta *pt;   /* page-table descriptor (FRAME_F_PT) */
    };
    uint16_t refcount;   /* 0 = free, >0 = in-use */
    uint8_t  order;      /* buddy order */
    uint8_t  flags;      /* FRAME_F_* */
} __attribute__((aligned(8))) frame_meta_t;

/* GCC may merge prev/next initialization into one 64-bit store.  Keep every
 * array element 8-byte aligned for CPUs that trap unaligned accesses.
 *
 * The size is also pinned: the page-table descriptor pointer shares the
 * free-list union, so the single-level model must not grow the per-frame
 * array.  A regression here is a silent per-frame memory regression on
 * every boot, which is exactly the kind of change a compile-time assert is
 * for. */
_Static_assert(sizeof(frame_meta_t) == 16,
               "frame metadata must stay 16 bytes: the PT descriptor reuses "
               "the free-list union and must not grow the per-frame array");

#define FRAME_F_FREE    0x00
#define FRAME_F_ALLOC   0x01
#define FRAME_F_KDATA   0x02
#define FRAME_F_PT      0x04
/* The frame is lent to a virtual machine's stage-2 (second-stage) address
 * space.  The VM holds a normal frame reference for as long as the mapping
 * exists, so refcounting alone already keeps the frame alive; this flag is
 * the *identity* side of that fact:
 *   - reclaim paths that scan for victim frames can see the flag without
 *     walking who holds the reference, and must skip it;
 *   - the hypervisor audit asserts flag == "mapped by some stage-2 entry",
 *     so a frame whose VM died without returning its pages cannot hide;
 *   - debugging: a freed-and-reused guest frame is visible as a flag/owner
 *     mismatch instead of silent corruption in the guest.
 * Set by the stage-2 map path, cleared when the last stage-2 entry naming
 * the frame is removed.  Never set on frames that also carry FRAME_F_PT: a
 * page-table page belongs to one address space, host or guest, never both. */
#define FRAME_F_GUEST   0x08
/* Held in a per-CPU order-0 reserve (g_pfa_cpu_batches[]). Cached frames carry
 * refcount == 0, order == 0, and PFA_FREEMAP_TEST == 0, keeping them distinct
 * from live allocations (FRAME_F_ALLOC) and buddy free-list nodes (FRAME_F_FREE). */
#define FRAME_F_PCP     0x10
/* Backing frame owned by a page_cache_page_t entry. Set before the page-cache
 * entry becomes visible and cleared before frame_put() on reclaim, letting
 * fork/unmap/destroy skip page_cache_get() lookups for private anonymous or
 * COW-copied file frames in O(1) without touching page_cache locks. */
#define FRAME_F_PAGECACHE 0x20

/* Free-list head per order */
typedef struct {
    pfn_t  head;
    size_t count;
} free_list_t;

/* Global allocator state */
typedef struct {
    frame_meta_t *meta;
    pfn_t   total_frames;
    pfn_t   free_frames;
    size_t  nr_ranges;
    pfa_range_t ranges[PFA_MAX_RANGES];
    free_list_t free_lists[MAX_ORDER + 1];
    spinlock_t lock;             /* protects all mutable fields above */
} pfa_t;

extern pfa_t pfa;

typedef struct pfa_huge_stats {
    size_t total_huge_pages;
    size_t free_huge_pages;
} pfa_huge_stats_t;

/* Core API */
void   pfa_init(paddr_t kernel_end);
pfn_t  pfa_alloc(int order);
/* Contiguous block whose final physical byte is <= max_address. Searches the
 * buddy lists directly; bypasses CPU caches and does not trigger reclaim. */
pfn_t  pfa_alloc_max(int order, uint64_t max_address);
pfn_t  pfa_alloc_flags(int order, int can_reclaim);
void   pfa_free(pfn_t pfn, int order);
pfn_t  pfa_alloc_page(void);
void   pfa_free_page(pfn_t pfn);
/* Transfer an exclusively owned order-N allocation into 2^N independent
 * order-0 owning references. No allocation or change to free-page counts.
 * Returns 0, or -1 without mutation on invalid/shared ownership. Caller must
 * then release each page with frame_put(), never free the original block. */
int    pfa_can_split_allocated(pfn_t head, int order);
int    pfa_split_allocated(pfn_t head, int order);
void   frame_get(pfn_t pfn);
/* Like frame_get(), invalid PFNs are skipped. Callers needing complete-batch
 * semantics must hold valid mapping/reference ownership and prevalidate every
 * PFN (the PFA range map is stable at runtime); frame_get_locked() still
 * panics on a valid PFN whose refcount is zero. */
void   frame_get_many(const pfn_t *pfns, size_t count);
void   frame_put(pfn_t pfn);
void   frame_put_many(const pfn_t *pfns, size_t count);
size_t pfa_free_count(void);
void   pfa_get_huge_stats(pfa_huge_stats_t *stats);

// The kernel runs under an identity map.
// Helpers converting between virtual address (VA), physical address (PA) and
// page frame number (PFN).

static inline const pfa_range_t *pfa_range_for_pfn(pfn_t pfn) {
    for (size_t i = 0; i < pfa.nr_ranges; i++) {
        const pfa_range_t *range = &pfa.ranges[i];
        if (pfn >= range->start_pfn && pfn < range->end_pfn)
            return range;
    }
    return NULL;
}

static inline const pfa_range_t *pfa_range_for_pa(paddr_t pa) {
    for (size_t i = 0; i < pfa.nr_ranges; i++) {
        const pfa_range_t *range = &pfa.ranges[i];
        if (pa >= range->base && pa < range->end)
            return range;
    }
    return NULL;
}

static inline void *pfn_to_virt(pfn_t pfn) {
    const pfa_range_t *range = pfa_range_for_pfn(pfn);
    if (!range) return NULL;
    return (void *)(PAGE_OFFSET + range->base +
                    (((paddr_t)(pfn - range->start_pfn)) << PAGE_SIZE_BITS));
}

static inline paddr_t pfn_to_phys(pfn_t pfn) {
    const pfa_range_t *range = pfa_range_for_pfn(pfn);
    if (!range) return (paddr_t)-1;
    return range->base + (((paddr_t)(pfn - range->start_pfn)) << PAGE_SIZE_BITS);
}

static inline pfn_t phys_to_pfn(paddr_t pa) {
    const pfa_range_t *range = pfa_range_for_pa(pa);
    if (!range) return PFN_NONE;
    return range->start_pfn + (pfn_t)((pa - range->base) >> PAGE_SIZE_BITS);
}

static inline int pfn_valid(pfn_t pfn) {
    return pfa_range_for_pfn(pfn) != NULL;
}

static inline void frame_mark_page_cache(pfn_t pfn) {
    if (pfn_valid(pfn))
        __atomic_fetch_or(&pfa.meta[pfn].flags, FRAME_F_PAGECACHE,
                          __ATOMIC_RELEASE);
}

static inline void frame_clear_page_cache(pfn_t pfn) {
    if (pfn_valid(pfn))
        __atomic_fetch_and(&pfa.meta[pfn].flags, (uint8_t)~FRAME_F_PAGECACHE,
                           __ATOMIC_RELEASE);
}

static inline int frame_is_page_cache(pfn_t pfn) {
    return pfn_valid(pfn) &&
           (__atomic_load_n(&pfa.meta[pfn].flags, __ATOMIC_ACQUIRE) &
            FRAME_F_PAGECACHE) != 0;
}

static inline pfn_t virt_to_pfn(const void *va) {
    paddr_t pa = (paddr_t)(uintptr_t)va - PAGE_OFFSET;
    return phys_to_pfn(pa);
}

/* Pre-shutdown audit: walk every buddy free list, verify consistency and
 * return the number of errors found. */
int pfa_audit_lists(void);

/* Post-mortem: dump the last buddy push/remove operations (corruption). */
void pfa_hist_dump(void);

/* Called from trap entry when the interrupted kernel sp is corrupted. */
void trap_sp_corrupted_report(unsigned long bad_sp, unsigned long sstatus,
                              unsigned long sepc, unsigned long stval);

/* Direct-map freemap — visible to trap entry asm for sp validity checks.
 * Bit set → page is on a buddy free list (not safe to use as stack).
 * direct_map_end is the exclusive upper bound of the direct map: a
 * kernel sp above it can never be touched again, so the riscv64 trap
 * entry asm rejects it before the frame save recurses on it.
 * It is UINT64_MAX (check disabled) until pfa_init fills it in. */
extern uint8_t *g_pfa_freemap;
extern uint64_t g_pfa_direct_map_end;
extern const pfa_range_t *g_pfa_ranges;
extern uint64_t g_pfa_nr_ranges;

#endif /* _FRAME_H */
