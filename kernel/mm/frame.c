#include "mm/frame.h"
#include "core/lock.h"
#include "core/perf.h"
#include "core/panic.h"
#include "core/string.h"
#include "core/stdio.h"
#include "mm/oom.h"
struct task_t;
extern struct task_t *proc_current(void);
extern int proc_task_pid(const void *task);
#include "core/arch.h"
#include "core/timer.h"

/*
 * Release tracing and free-list audit are post-mortem diagnostics only, but
 * both sit on the per-page alloc/free path: frame_trace() runs on every frame
 * that reaches refcount zero and the fl_remove() membership checks run on
 * every buddy allocation.  Each costs a timer read, a proc_current() walk and a
 * ring write, which is a measurable tax on exactly the workload (page churn)
 * that makes the allocator hot.  Gate them so a release build carries only the
 * assertions, not the history.
 *
 * The freemap double-free bit below is NOT part of this: it is the check that
 * turns a silent corruption into an attributed panic, so it stays unconditional.
 */
#ifndef CONFIG_DEBUG_MM_TRACE
#define CONFIG_DEBUG_MM_TRACE 0
#endif

/* Release trace (diagnostics): last N frame releases with caller info. */
#define FRAME_TRACE_ENTRIES 128
struct frame_trace_ent {
    uint64_t tick;
    pfn_t    pfn;
    uintptr_t ra;
    int      pid;
};
static struct frame_trace_ent g_frame_trace[FRAME_TRACE_ENTRIES];
static uint32_t g_frame_trace_idx;

/* Always defined: trap.c and mm/slab.c call the dump helpers from panic paths
 * and are not gated, so the ring and its dumper must keep existing even when
 * nothing records into them. */
static void frame_trace(pfn_t pfn)
{
#if CONFIG_DEBUG_MM_TRACE
    uint32_t i = __atomic_fetch_add(&g_frame_trace_idx, 1, __ATOMIC_RELAXED) %
                 FRAME_TRACE_ENTRIES;
    g_frame_trace[i].tick = timer_get_ticks();
    g_frame_trace[i].pfn  = pfn;
    /* Level zero is supported by every target compiler; deeper levels are
     * rejected outright on ARM even when -Wframe-address is suppressed. */
    g_frame_trace[i].ra   = (uintptr_t)__builtin_return_address(0);
    g_frame_trace[i].pid  = proc_current() ? proc_task_pid(proc_current()) : -1;
#else
    (void)pfn;
#endif
}

void frame_trace_dump_pfn(pfn_t pfn)
{
    printf("[FRAME-TRACE] releases of pfn=%lu:\n", (unsigned long)pfn);
    uint32_t n = g_frame_trace_idx;
    uint32_t start = n > FRAME_TRACE_ENTRIES ? n - FRAME_TRACE_ENTRIES : 0;
    for (uint32_t i = start; i < n; i++) {
        struct frame_trace_ent *e = &g_frame_trace[i % FRAME_TRACE_ENTRIES];
        if (e->pfn != pfn)
            continue;
        printf("  tick=%lu ra=0x%lx pid=%d\n",
               (unsigned long)e->tick, (unsigned long)e->ra, e->pid);
    }
}


pfa_t pfa;

/*
 * Order-0 pages dominate user faults, page-table growth, and slab refills.
 * Taking the single buddy lock for every one of those allocations makes eight
 * rustc processes serialize in the kernel.  Refill a small CPU-local reserve
 * while holding the buddy lock once, then satisfy subsequent allocations with
 * only local IRQ exclusion.  Reserved pages keep their normal allocated
 * metadata/refcount until handed to a caller, so the existing free/refcount
 * paths remain the sole authority when they are eventually released.
 */
#define PFA_CPU_BATCH_CAP    128
#define PFA_CPU_BATCH_REFILL 32
typedef struct pfa_cpu_page_batch {
    pfn_t pages[PFA_CPU_BATCH_CAP];
    uint16_t count;
    uint16_t _pad;
} __attribute__((aligned(64))) pfa_cpu_page_batch_t;

static pfa_cpu_page_batch_t g_pfa_cpu_batches[CONFIG_NR_CPUS];

int __popcountdi2(unsigned long long a) {
    int count = 0;
    while (a) {
        a &= (a - 1); // clear the lowest set bit
        count++;
    }
    return count;
}

static inline frame_meta_t *meta_of(pfn_t pfn) {
    return &pfa.meta[pfn];
}

/* Free-frame bitmap: one bit per physical frame, set while the frame sits
 * on a buddy free list and cleared when it is removed.  Turns silent
 * double frees into an immediate, attributed panic at the second free. */
uint8_t *g_pfa_freemap;
static size_t   g_pfa_freemap_bytes;

#define PFA_FREEMAP_TEST(pfn) \
    (g_pfa_freemap && ((g_pfa_freemap[(pfn) >> 3] >> ((pfn) & 7)) & 1u))
#define PFA_FREEMAP_SET(pfn) \
    (g_pfa_freemap[(pfn) >> 3] |= (uint8_t)(1u << ((pfn) & 7)))
#define PFA_FREEMAP_CLR(pfn) \
    (g_pfa_freemap[(pfn) >> 3] &= (uint8_t)~(1u << ((pfn) & 7)))

/* Post-mortem operation history: the last buddy push/remove events, dumped
 * when a corruption panic fires so the damaging sequence is visible.
 * Cheap fixed-size ring, no allocation. */
#define PFA_OP_HIST_SZ 512u
typedef struct {
    uint64_t pfn;
    uintptr_t ra;       /* caller of fl_push/fl_remove */
    uint8_t  order;
    uint8_t  op;            /* 0 = alloc (remove), 1 = free (push) */
} pfa_op_rec_t;
static pfa_op_rec_t g_pfa_op_hist[PFA_OP_HIST_SZ];
static unsigned     g_pfa_op_hist_pos;
static unsigned     g_pfa_op_hist_wraps;

static void pfa_hist_record(uint8_t op, uint64_t pfn, int order, uintptr_t ra)
{
#if CONFIG_DEBUG_MM_TRACE
    pfa_op_rec_t *r = &g_pfa_op_hist[g_pfa_op_hist_pos];
    r->pfn   = pfn;
    r->order = (uint8_t)order;
    r->op    = op;
    r->ra    = ra;
    g_pfa_op_hist_pos++;
    if (g_pfa_op_hist_pos == PFA_OP_HIST_SZ) {
        g_pfa_op_hist_pos = 0;
        g_pfa_op_hist_wraps++;
    }
#else
    (void)op; (void)pfn; (void)order; (void)ra;
#endif
}

void pfa_hist_dump(void)
{
    printf("[PFA HIST] wraps=%u pos=%u (oldest first)\n",
           g_pfa_op_hist_wraps, g_pfa_op_hist_pos);
    unsigned start = (g_pfa_op_hist_wraps || g_pfa_op_hist_pos >= 48)
                     ? (g_pfa_op_hist_pos + PFA_OP_HIST_SZ - 48) % PFA_OP_HIST_SZ
                     : 0;
    for (unsigned i = 0; i < 48; i++) {
        unsigned idx = (start + i) % PFA_OP_HIST_SZ;
        const pfa_op_rec_t *r = &g_pfa_op_hist[idx];
        if (r->pfn == 0 && r->order == 0 && r->op == 0 && idx != start)
            continue;
        printf("[PFA HIST %02u] %s pfn=%llu order=%u ra=%p\n",
               i, r->op ? "FREE" : "ALLOC",
               (unsigned long long)r->pfn, r->order, (void *)r->ra);
    }
}

/* Full-history variant for the shutdown audit: the corruption typically
 * happened long before the audit runs, so the last-48 window misses it. */
void pfa_hist_dump_all(void)
{
    printf("[PFA HISTALL] wraps=%u pos=%u (oldest first)\n",
           g_pfa_op_hist_wraps, g_pfa_op_hist_pos);
    unsigned n = g_pfa_op_hist_wraps ? PFA_OP_HIST_SZ : g_pfa_op_hist_pos;
    unsigned start = g_pfa_op_hist_wraps ? g_pfa_op_hist_pos : 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned idx = (start + i) % PFA_OP_HIST_SZ;
        const pfa_op_rec_t *r = &g_pfa_op_hist[idx];
        printf("[PFA HISTALL %03u] %s pfn=%llu order=%u ra=%p\n",
               i, r->op ? "FREE" : "ALLOC",
               (unsigned long long)r->pfn, r->order, (void *)r->ra);
    }
}

static const pfa_range_t *find_range_by_pa(paddr_t pa) {
    for (size_t i = 0; i < pfa.nr_ranges; i++) {
        const pfa_range_t *range = &pfa.ranges[i];
        if (pa >= range->base && pa < range->end)
            return range;
    }
    return NULL;
}

/* The caller holds pfa.lock and obtained this range from pfn, so the PFN is
 * already validated.  PFNs index compact metadata; buddy geometry is PA-based.
 */
static pfn_t pfa_buddy_pfn(pfn_t pfn, int order,
                           const pfa_range_t *range)
{
    paddr_t pa = range->base +
        ((paddr_t)(pfn - range->start_pfn) << PAGE_SIZE_BITS);
    paddr_t buddy_pa = pa ^ ((paddr_t)PAGE_SIZE << order);
    if (buddy_pa < range->base || buddy_pa >= range->end)
        return PFN_NONE;

    return range->start_pfn +
        (pfn_t)((buddy_pa - range->base) >> PAGE_SIZE_BITS);
}

static void fl_push(pfn_t pfn, int order) {
    frame_meta_t *m = meta_of(pfn);
    if (m->prev != PFN_NONE || m->next != PFN_NONE) {
        printf("[PFA DOUBLE-PUSH] pfn=%lu order=%d prev=%lu next=%lu flags=0x%x refcount=%u cpu=%u\n",
               (unsigned long)pfn, order,
               (unsigned long)m->prev, (unsigned long)m->next,
               m->flags, m->refcount, cpu_current_id());
        panic("pfa: duplicate free-list push");
    }
    if (PFA_FREEMAP_TEST(pfn)) {
        /* The frame is already sitting on a free list: a double free
         * whose first half saw no intervening reallocation.  Panic here
         * instead of corrupting the list for some later allocation. */
        printf("[PFA DOUBLE-FREE] pfn=%lu order=%d flags=0x%x refcount=%u cpu=%u\n",
               (unsigned long)pfn, order, m->flags, m->refcount,
               cpu_current_id());
        pfa_hist_dump();
        panic("pfa: frame freed while already on free list");
    }
    m->prev = PFN_NONE;
    m->next = pfa.free_lists[order].head;
    if (m->next != PFN_NONE)
        meta_of(m->next)->prev = pfn;
    pfa.free_lists[order].head = pfn;
    pfa.free_lists[order].count++;
    PFA_FREEMAP_SET(pfn);
    pfa_hist_record(1, pfn, order, (uintptr_t)__builtin_return_address(0));
}

/*
 * Never publish a buddy block that still contains independently referenced
 * frames.  Huge-page demotion/COW and other split ownership paths can leave
 * live interior PFNs after the block head reaches zero references.  Putting
 * the whole block on a free list would let a later allocation overwrite those
 * live pages.  Split recursively and publish only completely unused pieces.
 *
 * A frame whose freemap bit is set is already on some free list; swallowing
 * it into a larger published block would double-list it (a later allocation
 * of the block overwrites its links and silently decapitates the other
 * list), so such frames also force the split path.
 */
static void fl_push_clean(pfn_t pfn, int order)
{
    if (order == 0) {
        if (__atomic_load_n(&pfa.meta[pfn].refcount, __ATOMIC_RELAXED) > 0 ||
            pfa.meta[pfn].flags != FRAME_F_FREE ||
            PFA_FREEMAP_TEST(pfn))
            return;
        pfa.meta[pfn].flags = FRAME_F_FREE;
        pfa.meta[pfn].refcount = 0;
        pfa.meta[pfn].order = 0;
        pfa.meta[pfn].prev = PFN_NONE;
        pfa.meta[pfn].next = PFN_NONE;
        fl_push(pfn, 0);
        return;
    }

    int used = 0;
    for (pfn_t i = pfn; i < pfn + (1u << order); i++) {
        if (__atomic_load_n(&pfa.meta[i].refcount, __ATOMIC_RELAXED) > 0 ||
            pfa.meta[i].flags != FRAME_F_FREE ||
            PFA_FREEMAP_TEST(i)) {
            used = 1;
            break;
        }
    }
    if (!used) {
        pfa.meta[pfn].flags = FRAME_F_FREE;
        pfa.meta[pfn].refcount = 0;
        pfa.meta[pfn].order = (uint8_t)order;
        pfa.meta[pfn].prev = PFN_NONE;
        pfa.meta[pfn].next = PFN_NONE;
        fl_push(pfn, order);
        return;
    }

    pfn_t half = 1u << (order - 1);
    fl_push_clean(pfn, order - 1);
    fl_push_clean(pfn + half, order - 1);
}

/* Seed one range's free lists after its reserved prefix.  The compact PFN
 * IDs only index metadata; every initial block boundary is chosen in PA space.
 */
static void pfa_seed_range(const pfa_range_t *range, pfn_t used_frames)
{
    paddr_t pa = range->base + ((paddr_t)used_frames << PAGE_SIZE_BITS);
    while (pa < range->end) {
        int order = MAX_ORDER;
        paddr_t block_bytes = (paddr_t)PAGE_SIZE << order;
        while ((pa & (block_bytes - 1)) || block_bytes > range->end - pa) {
            order--;
            block_bytes >>= 1;
        }
        pfn_t pfn = range->start_pfn +
            (pfn_t)((pa - range->base) >> PAGE_SIZE_BITS);
        pfa.meta[pfn].flags = FRAME_F_FREE;
        pfa.meta[pfn].refcount = 0;
        pfa.meta[pfn].order = (uint8_t)order;
        pfa.meta[pfn].prev = PFN_NONE;
        pfa.meta[pfn].next = PFN_NONE;
        fl_push_clean(pfn, order);
        pa += block_bytes;
        pfa.free_frames += (pfn_t)(block_bytes >> PAGE_SIZE_BITS);
    }
}

static void fl_remove(pfn_t pfn, int order) {
    frame_meta_t *m = meta_of(pfn);
    PFA_FREEMAP_CLR(pfn);
    /* Membership traps: a node that claims prev==NONE must be the list head,
     * and claimed neighbors must link back.  Removing a node that fails these
     * checks would silently decapitate or scramble the list (observed as
     * later count-vs-walk mismatch and orphaned sub-chains at audit time).
     *
     * These three overlap with the link validation below, which is NOT gated
     * because it gates the relink writes themselves: dropping it would turn a
     * detectable corruption into a wild write through a bad pfn rather than a
     * panic.  The traps cost a frame-trace dump and a 512-entry history dump
     * on the way out, so they are diagnostics and follow the trace gate. */
#if CONFIG_DEBUG_MM_TRACE
    if (m->prev == PFN_NONE && pfa.free_lists[order].head != pfn) {
        printf("[PFA CORRUPT] remove of non-head head-claimant: pfn=%lu "
               "order=%d head=%lu count=%lu next=%lu flags=0x%x ref=%u "
               "ra=%p cpu=%u\n",
               (unsigned long)pfn, order,
               (unsigned long)pfa.free_lists[order].head,
               (unsigned long)pfa.free_lists[order].count,
               (unsigned long)m->next, m->flags, m->refcount,
               (void *)__builtin_return_address(0),
               cpu_current_id());
        frame_trace_dump_pfn(pfn);
        frame_trace_dump_pfn(pfn ^ 1u);
        pfa_hist_dump_all();
        panic("pfa: free-list remove of unlisted node");
    }
    if (m->prev != PFN_NONE && pfn_valid(m->prev) &&
        pfa.meta[m->prev].order == (uint8_t)order &&
        pfa.meta[m->prev].flags == FRAME_F_FREE &&
        pfa.meta[m->prev].next != pfn) {
        printf("[PFA CORRUPT] prev back-link: pfn=%lu order=%d prev=%lu "
               "prev.next=%lu cpu=%u\n",
               (unsigned long)pfn, order, (unsigned long)m->prev,
               (unsigned long)pfa.meta[m->prev].next, cpu_current_id());
        pfa_hist_dump();
        panic("pfa: free-list prev back-link mismatch");
    }
    if (m->next != PFN_NONE && pfn_valid(m->next) &&
        pfa.meta[m->next].order == (uint8_t)order &&
        pfa.meta[m->next].flags == FRAME_F_FREE &&
        pfa.meta[m->next].prev != pfn) {
        printf("[PFA CORRUPT] next back-link: pfn=%lu order=%d next=%lu "
               "next.prev=%lu cpu=%u\n",
               (unsigned long)pfn, order, (unsigned long)m->next,
               (unsigned long)pfa.meta[m->next].prev, cpu_current_id());
        pfa_hist_dump();
        panic("pfa: free-list next back-link mismatch");
    }
#endif
    if (m->prev != PFN_NONE) {
        if (!pfn_valid(m->prev) || pfa.meta[m->prev].order != (uint8_t)order ||
            pfa.meta[m->prev].flags != FRAME_F_FREE) {
            printf("[PFA CORRUPT] prev link: pfn=%lu order=%d "
                   "prev=%lu prev.order=%u prev.flags=0x%x cpu=%u\n",
                   (unsigned long)pfn, order, (unsigned long)m->prev,
                   pfn_valid(m->prev) ? pfa.meta[m->prev].order : 0u,
                   pfn_valid(m->prev) ? pfa.meta[m->prev].flags : 0u,
                   cpu_current_id());
            pfa_hist_dump();
            panic("pfa: corrupted prev link");
        }
        meta_of(m->prev)->next = m->next;
    }
    else
        pfa.free_lists[order].head = m->next;
    if (m->next != PFN_NONE) {
        if (!pfn_valid(m->next) || pfa.meta[m->next].order != (uint8_t)order ||
            pfa.meta[m->next].flags != FRAME_F_FREE) {
            printf("[PFA CORRUPT] next link: pfn=%lu order=%d head=%lu count=%lu "
                   "next=%lu next.order=%u next.flags=0x%x next.ref=%u cpu=%u\n",
                   (unsigned long)pfn, order,
                   (unsigned long)pfa.free_lists[order].head,
                   (unsigned long)pfa.free_lists[order].count,
                   (unsigned long)m->next,
                   pfn_valid(m->next) ? pfa.meta[m->next].order : 0u,
                   pfn_valid(m->next) ? pfa.meta[m->next].flags : 0u,
                   pfn_valid(m->next) ? pfa.meta[m->next].refcount : 0u,
                   cpu_current_id());
            pfa_hist_dump();
            panic("pfa: corrupted next link");
        }
        meta_of(m->next)->prev = m->prev;
    }
    m->prev = PFN_NONE;
    m->next = PFN_NONE;
    pfa.free_lists[order].count--;
    pfa_hist_record(0, pfn, order, (uintptr_t)__builtin_return_address(0));
}

/* Exclusive upper bound of the direct map, exported for the riscv64
 * trap-entry sp guard.  Starts at UINT64_MAX (check disabled) until
 * pfa_init learns the RAM ranges. */
uint64_t g_pfa_direct_map_end = (uint64_t)-1;

/* Read-only views of the RAM range table for the riscv64 trap-entry sp
 * guard (trap.S __trap_from_kernel), which translates a physical address
 * to a compacted pfn without calling C.  The freemap is indexed by the
 * compacted pfn space (start_pfn accumulates from 0), never by raw
 * physical frame number. */
const pfa_range_t *g_pfa_ranges = NULL;
uint64_t g_pfa_nr_ranges = 0;

#ifndef CONFIG_32BIT
_Static_assert(sizeof(pfa_range_t) == 24, "trap.S walks pfa_range_t");
_Static_assert(__builtin_offsetof(pfa_range_t, base) == 0,
               "trap.S reads pfa_range_t.base at offset 0");
_Static_assert(__builtin_offsetof(pfa_range_t, end) == 8,
               "trap.S reads pfa_range_t.end at offset 8");
_Static_assert(__builtin_offsetof(pfa_range_t, start_pfn) == 16,
               "trap.S reads pfa_range_t.start_pfn at offset 16");
#endif

void pfa_init(paddr_t kernel_end) {
    pfa.nr_ranges = arch_ram_range_count();
    if (pfa.nr_ranges == 0 || pfa.nr_ranges > PFA_MAX_RANGES)
        panic("pfa_init: invalid ram range count");

    pfa.total_frames = 0;
    paddr_t max_end = 0;
    for (size_t i = 0; i < pfa.nr_ranges; i++) {
        paddr_t base = 0, end = 0;
        if (arch_ram_range(i, &base, &end) < 0 || end <= base || (base & (PAGE_SIZE - 1)) ||
            (end & (PAGE_SIZE - 1)))
            panic("pfa_init: invalid ram range");

        pfa.ranges[i].base = base;
        pfa.ranges[i].end = end;
        pfa.ranges[i].start_pfn = pfa.total_frames;
        pfa.total_frames += (pfn_t)((end - base) >> PAGE_SIZE_BITS);
        pfa.ranges[i].end_pfn = pfa.total_frames;
        if (end > max_end)
            max_end = end;
    }
    g_pfa_direct_map_end = (uint64_t)max_end + PAGE_OFFSET;
    g_pfa_ranges = pfa.ranges;
    g_pfa_nr_ranges = pfa.nr_ranges;

    /* Allocate the metadata area plus the free-frame bitmap; it follows the
     * metadata and belongs to the same kernel-reserved region. */
    size_t meta_sz = (size_t)pfa.total_frames * sizeof(frame_meta_t);
    size_t freemap_sz = ((size_t)pfa.total_frames + 7) / 8;
    paddr_t meta_pa = ROUND_UP(kernel_end, 64);
    const pfa_range_t *kernel_range = find_range_by_pa(kernel_end - 1);
    const pfa_range_t *meta_range = kernel_range;
    size_t metadata_bytes = meta_sz + freemap_sz;
    if (!kernel_range)
        panic("pfa_init: kernel end outside usable RAM");
    if (meta_pa > kernel_range->end ||
        metadata_bytes > kernel_range->end - meta_pa) {
        /* A firmware hole can leave the kernel in a short low RAM range.
         * Store metadata at the start of another mapped range in that case. */
        meta_range = NULL;
        for (size_t r = 0; r < pfa.nr_ranges; r++) {
            const pfa_range_t *range = &pfa.ranges[r];
            if (range != kernel_range && metadata_bytes <= range->end - range->base) {
                meta_range = range;
                meta_pa = range->base;
                break;
            }
        }
        if (!meta_range)
            panic("pfa_init: no usable range fits frame metadata");
    }

    frame_meta_t *meta = (frame_meta_t *)(meta_pa + PAGE_OFFSET);
    memset(meta, 0, meta_sz);
    pfa.meta = meta;
    pfa.free_frames = 0;
    printf("[PFA] meta=%p total_frames=%lu meta_sz=%lu\n",
           (void *)meta, (unsigned long)pfa.total_frames,
           (unsigned long)meta_sz);
    spin_init(&pfa.lock);

    /* Free-frame bitmap: a bit is set while the frame is on a free list.  It
     * turns a silent double free into an immediate panic. */
    g_pfa_freemap_bytes = freemap_sz;
    g_pfa_freemap = (uint8_t *)(meta_pa + meta_sz + PAGE_OFFSET);
    memset(g_pfa_freemap, 0, g_pfa_freemap_bytes);

    for (int i = 0; i <= MAX_ORDER; i++) {
        pfa.free_lists[i].head = PFN_NONE;
        pfa.free_lists[i].count = 0;
    }

    for (size_t r = 0; r < pfa.nr_ranges; r++) {
        const pfa_range_t *range = &pfa.ranges[r];
        paddr_t used_end_pa = range->base;
        if (range == meta_range)
            used_end_pa = ROUND_UP(meta_pa + metadata_bytes, PAGE_SIZE);
        else if (range == kernel_range)
            used_end_pa = ROUND_UP(kernel_end, PAGE_SIZE);
        pfn_t used_frames = (pfn_t)((used_end_pa - range->base) >> PAGE_SIZE_BITS);

        for (pfn_t i = range->start_pfn; i < range->start_pfn + used_frames; i++) {
            meta[i].flags    = FRAME_F_KDATA;
            meta[i].refcount = 1;
            meta[i].order    = 0;
            meta[i].prev     = PFN_NONE;
            meta[i].next     = PFN_NONE;
        }

        pfa_seed_range(range, used_frames);
    }
}

// Try to satisfy a high-order allocation by splitting lower-order blocks.
// Called with pfa.lock held. Returns PFN_NONE or a valid pfn.
static pfn_t pfa_take_block(pfn_t blk, int o, int order)
{
    fl_remove(blk, o);

    if (pfa.meta[blk].flags != FRAME_F_FREE || pfa.meta[blk].order != (uint8_t)o ||
        (pfn_to_phys(blk) & (((paddr_t)PAGE_SIZE << o) - 1)) != 0) {
        printf("[PFA DOUBLE-ALLOC] pfn=%lu flags=0x%x refcount=%u order_meta=%d list_order=%d free_lists[%d].count=%lu cpu=%u\n",
               (unsigned long)blk, pfa.meta[blk].flags, pfa.meta[blk].refcount,
               (int)pfa.meta[blk].order, o, o,
               (unsigned long)pfa.free_lists[o].count, cpu_current_id());
        panic("pfa: double allocation detected");
    }

    while (o > order) {
        o--;
        /* Keep the lower half as blk; compact PFN XOR is not PA geometry. */
        pfn_t buddy = blk + (1u << o);
        /* The buddy half must be entirely free; if any interior frame is
         * still allocated the block was corrupt when it entered the list. */
        for (pfn_t i = buddy; i < buddy + (1u << o); i++) {
            if (pfa.meta[i].flags != FRAME_F_FREE ||
                pfa.meta[i].refcount > 0) {
                printf("[PFA DIRTY-SPLIT] blk=%lu order=%d buddy=%lu "
                       "sub=%lu flags=0x%x refcount=%u order_meta=%d cpu=%u\n",
                       (unsigned long)blk, o, (unsigned long)buddy,
                       (unsigned long)i, pfa.meta[i].flags,
                       pfa.meta[i].refcount, (int)pfa.meta[i].order,
                       cpu_current_id());
                panic("pfa: dirty split block");
            }
        }
        pfa.meta[buddy].flags = FRAME_F_FREE;
        pfa.meta[buddy].refcount = 0;
        pfa.meta[buddy].order = (uint8_t)o;
        pfa.meta[buddy].prev = PFN_NONE;
        pfa.meta[buddy].next = PFN_NONE;
        fl_push(buddy, o);
    }

    pfa.meta[blk].flags    = FRAME_F_ALLOC;
    pfa.meta[blk].refcount = 1;
    pfa.meta[blk].order    = (uint8_t)order;
    pfa.meta[blk].prev     = PFN_NONE;
    pfa.meta[blk].next     = PFN_NONE;

    for (pfn_t i = blk + 1; i < blk + (1u << order); i++) {
        if (pfa.meta[i].refcount > 0) continue;
        pfa.meta[i].flags    = FRAME_F_ALLOC;
        pfa.meta[i].refcount = 0;
        pfa.meta[i].order    = 0;
        pfa.meta[i].prev     = PFN_NONE;
        pfa.meta[i].next     = PFN_NONE;
    }

    pfa.free_frames -= (1u << order);
    return blk;
}

static pfn_t pfa_alloc_from_buddy(int order)
{
    for (int o = order; o <= MAX_ORDER; o++)
        if (pfa.free_lists[o].head != PFN_NONE)
            return pfa_take_block(pfa.free_lists[o].head, o, order);
    return PFN_NONE;
}

pfn_t pfa_alloc_max(int order, uint64_t max_address)
{
    if (order < 0 || order > MAX_ORDER)
        return PFN_NONE;
    uint64_t bytes = (uint64_t)PAGE_SIZE << order;
    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    pfn_t result = PFN_NONE;
    for (int o = order; o <= MAX_ORDER && result == PFN_NONE; o++) {
        for (pfn_t blk = pfa.free_lists[o].head; blk != PFN_NONE;
             blk = pfa.meta[blk].next) {
            uint64_t pa = pfn_to_phys(blk);
            if (pa <= max_address && bytes - 1 <= max_address - pa) {
                result = pfa_take_block(blk, o, order);
                break;
            }
        }
    }
    spin_unlock_irqrestore(&pfa.lock, flags);
    return result;
}

static void pfa_release_to_buddy_locked(pfn_t pfn, int actual_order) {
    if (PFA_FREEMAP_TEST(pfn))
        panic("pfa: double free onto free list");

    pfa.free_frames += (1u << actual_order);
    const pfa_range_t *range = pfa_range_for_pfn(pfn);
    if (!range)
        return;

    while (actual_order < MAX_ORDER) {
        pfn_t buddy = pfa_buddy_pfn(pfn, actual_order, range);
        if (buddy == PFN_NONE) break;
        if (pfa.meta[buddy].flags != FRAME_F_FREE) break;
        if (pfa.meta[buddy].order != (uint8_t)actual_order) break;
        /* Stale metadata of a former block head keeps flags=FREE/order after
         * its frame was merged into a larger block or allocated (fl_remove
         * and the sub-page clearing loop deliberately skip FREE frames).
         * Only a frame actually sitting on this order's free list may be
         * merged out of it — everything else must stop the merge. */
        if (!PFA_FREEMAP_TEST(buddy)) break;
        int buddy_dirty = 0;
        for (pfn_t i = buddy + 1; i < buddy + (1u << actual_order); i++) {
            if (i >= pfa.total_frames) break;
            if (__atomic_load_n(&pfa.meta[i].refcount, __ATOMIC_RELAXED) > 0 ||
                pfa.meta[i].flags != FRAME_F_FREE ||
                PFA_FREEMAP_TEST(i)) {
                buddy_dirty = 1;
                break;
            }
        }
        if (buddy_dirty) break;

        fl_remove(buddy, actual_order);
        pfn = (pfn < buddy) ? pfn : buddy;
        actual_order++;
    }

    pfa.meta[pfn].flags = FRAME_F_FREE;
    __atomic_store_n(&pfa.meta[pfn].refcount, 0, __ATOMIC_RELAXED);
    pfa.meta[pfn].order = (uint8_t)actual_order;
    pfa.meta[pfn].prev = PFN_NONE;
    pfa.meta[pfn].next = PFN_NONE;

    /* When a multi-page block is released, clear the per-subpage metadata so a
     * buddy merge can still combine correctly.  Two guards:
     * - skip pages still in use (refcount > 0), so the clear loop that follows
     *   a merge cannot overwrite the metadata of an independently allocated
     *   page;
     * - skip pages not carrying FRAME_F_ALLOC (e.g. FRAME_F_FREE, FRAME_F_PCP,
     *   FRAME_F_PT, FRAME_F_KDATA), so clearing cannot corrupt a free list or
     *   swallow an independently owned/cached frame. */
    for (pfn_t i = pfn + 1; i < pfn + (1u << actual_order); i++) {
        if (i >= pfa.total_frames) break;
        if (__atomic_load_n(&pfa.meta[i].refcount, __ATOMIC_RELAXED) > 0) continue;
        if (pfa.meta[i].flags != FRAME_F_ALLOC) continue;
        pfa.meta[i].flags = FRAME_F_FREE;
        __atomic_store_n(&pfa.meta[i].refcount, 0, __ATOMIC_RELAXED);
        pfa.meta[i].order = 0;
        pfa.meta[i].prev = PFN_NONE;
        pfa.meta[i].next = PFN_NONE;
    }

    fl_push_clean(pfn, actual_order);
}

static void pfa_cpu_batch_drain_locked(pfa_cpu_page_batch_t *batch,
                                       uint16_t drain_count) {
    while (drain_count && batch->count) {
        pfn_t p = batch->pages[--batch->count];
        if (pfa.meta[p].flags != FRAME_F_PCP ||
            __atomic_load_n(&pfa.meta[p].refcount, __ATOMIC_ACQUIRE) != 0 ||
            PFA_FREEMAP_TEST(p))
            panic("pfa: corrupted per-cpu batch entry on drain");
        /* Normalize the drained order-0 frame to FRAME_F_FREE before buddy
         * merging can advance the block head to a lower-address buddy;
         * otherwise this frame would remain FRAME_F_PCP as an interior page
         * and fl_push_clean() would drop it from the free list. */
        pfa.meta[p].flags = FRAME_F_FREE;
        pfa.meta[p].order = 0;
        pfa.meta[p].prev = PFN_NONE;
        pfa.meta[p].next = PFN_NONE;
        pfa_release_to_buddy_locked(p, 0);
        drain_count--;
    }
}

static void pfa_lock_for_batch(void) {
    uint64_t plock_flags;
    if (!spin_trylock_irqsave(&pfa.lock, &plock_flags)) {
        a20_perf_count(A20_PERF_MM_PFA_LOCK_CONTENDED);
        spin_lock(&pfa.lock);
    }
    a20_perf_count(A20_PERF_MM_PFA_LOCK_ACQUIRES);
}

static void pfa_put_order0_local(pfn_t pfn) {
    uint64_t irq_flags = arch_irqs_enabled() ? 1 : 0;
    arch_local_irq_disable();
    unsigned cpu = arch_current_cpu_id();
    if (cpu >= CONFIG_NR_CPUS)
        cpu = 0;
    pfa_cpu_page_batch_t *batch = &g_pfa_cpu_batches[cpu];
    if (batch->count < PFA_CPU_BATCH_CAP) {
        batch->pages[batch->count++] = pfn;
        if (irq_flags)
            arch_local_irq_enable();
        return;
    }
    pfa_lock_for_batch();
    pfa_cpu_batch_drain_locked(batch, PFA_CPU_BATCH_CAP / 2);
    batch->pages[batch->count++] = pfn;
    spin_unlock(&pfa.lock);
    if (irq_flags)
        arch_local_irq_enable();
}

pfn_t pfa_alloc_flags(int order, int can_reclaim) {
    if (order < 0 || order > MAX_ORDER) return PFN_NONE;

    if (order == 0) {
        int retries = 0;
        while (retries < 2) {
            uint64_t irq_flags = arch_irqs_enabled() ? 1 : 0;
            arch_local_irq_disable();
            unsigned cpu = arch_current_cpu_id();
            if (cpu >= CONFIG_NR_CPUS)
                cpu = 0;
            pfa_cpu_page_batch_t *batch = &g_pfa_cpu_batches[cpu];
            if (batch->count) {
                pfn_t result = batch->pages[--batch->count];
                if (pfa.meta[result].flags != FRAME_F_PCP ||
                    __atomic_load_n(&pfa.meta[result].refcount, __ATOMIC_ACQUIRE) != 0 ||
                    PFA_FREEMAP_TEST(result))
                    panic("pfa: corrupted per-cpu batch entry on pop");
                pfa.meta[result].order = 0;
                pfa.meta[result].prev = PFN_NONE;
                pfa.meta[result].next = PFN_NONE;
                __atomic_store_n(&pfa.meta[result].refcount, 1, __ATOMIC_RELEASE);
                __atomic_store_n(&pfa.meta[result].flags, FRAME_F_ALLOC,
                                 __ATOMIC_RELEASE);
                if (irq_flags)
                    arch_local_irq_enable();
                return result;
            }

            pfa_lock_for_batch();
            pfn_t result = pfa_alloc_from_buddy(0);
            if (result != PFN_NONE) {
                uint16_t want = PFA_CPU_BATCH_REFILL - 1;
                if (want > PFA_CPU_BATCH_CAP)
                    want = PFA_CPU_BATCH_CAP;
                while (batch->count < want) {
                    pfn_t extra = pfa_alloc_from_buddy(0);
                    if (extra == PFN_NONE)
                        break;
                    __atomic_store_n(&pfa.meta[extra].flags, FRAME_F_PCP, __ATOMIC_RELAXED);
                    __atomic_store_n(&pfa.meta[extra].refcount, 0, __ATOMIC_RELEASE);
                    batch->pages[batch->count++] = extra;
                }
            }
            spin_unlock(&pfa.lock);
            if (irq_flags)
                arch_local_irq_enable();
            if (result != PFN_NONE)
                return result;

            if (retries == 0 && can_reclaim && oom_try_reclaim()) {
                retries++;
                continue;
            }
            break;
        }
        return PFN_NONE;
    }

    int retries = 0;
    while (retries < 2) {
        uint64_t irq_flags = arch_irqs_enabled() ? 1 : 0;
        arch_local_irq_disable();
        unsigned cpu = arch_current_cpu_id();
        if (cpu >= CONFIG_NR_CPUS)
            cpu = 0;
        pfa_lock_for_batch();
        pfn_t result = pfa_alloc_from_buddy(order);
        if (result == PFN_NONE) {
            pfa_cpu_page_batch_t *batch = &g_pfa_cpu_batches[cpu];
            if (batch->count) {
                pfa_cpu_batch_drain_locked(batch, batch->count);
                result = pfa_alloc_from_buddy(order);
            }
        }
        spin_unlock(&pfa.lock);
        if (irq_flags)
            arch_local_irq_enable();
        if (result != PFN_NONE)
            return result;

        if (retries == 0) {
            if (can_reclaim && oom_try_reclaim()) {
                retries++;
                continue;
            }
        }
        break;
    }

    return PFN_NONE;
}

pfn_t pfa_alloc(int order) { return pfa_alloc_flags(order, 1); }

void pfa_free(pfn_t pfn, int order) {
    if (pfn >= pfa.total_frames) return;

    if (order == 0 &&
        __atomic_load_n(&pfa.meta[pfn].flags, __ATOMIC_ACQUIRE) == FRAME_F_ALLOC &&
        pfa.meta[pfn].order == 0) {
        uint16_t rc = 1;
        if (__atomic_compare_exchange_n(&pfa.meta[pfn].refcount, &rc, 0, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            uint8_t fl = FRAME_F_ALLOC;
            if (__atomic_compare_exchange_n(&pfa.meta[pfn].flags, &fl,
                                            FRAME_F_PCP, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                frame_trace(pfn);
                pfa_put_order0_local(pfn);
                return;
            }
            /* Unexpected concurrent flag change (e.g. PT): restore and fall back. */
            __atomic_store_n(&pfa.meta[pfn].refcount, 1, __ATOMIC_RELEASE);
        }
    }

    uint64_t flags = spin_lock_irqsave(&pfa.lock);

    /* Premature-free detector: a frame whose refcount exceeds one still
     * has an outstanding reference besides the caller asking to free it.
     * Freeing it now would create a use-after-free for the remaining
     * holders -- report loudly instead of silently corrupting state. */
    uint16_t rc = __atomic_load_n(&pfa.meta[pfn].refcount, __ATOMIC_ACQUIRE);
    uint8_t mflags = pfa.meta[pfn].flags;
    if (mflags == FRAME_F_ALLOC && rc > 1) {
        printf("[PFA PREMATURE-FREE] pfn=%lu order=%d refcount=%u "
               "flags=0x%x cpu=%u\n",
               (unsigned long)pfn, order, rc,
               mflags,
               cpu_current_id());
        panic("pfa: premature free of referenced frame");
    }

    if (mflags == FRAME_F_PCP || PFA_FREEMAP_TEST(pfn) ||
        (mflags == FRAME_F_ALLOC && rc == 0))
        panic("pfa: double free of cached/listed frame");

    if (mflags == FRAME_F_FREE) {
        spin_unlock_irqrestore(&pfa.lock, flags);
        return;
    }

    int actual_order = (int)pfa.meta[pfn].order;
    if (actual_order < 0 || actual_order > MAX_ORDER) actual_order = order;
    /* pfa_free() releases the allocation's owning reference.  Clear it
     * before buddy selection so that, when the lower buddy becomes the
     * merged head, fl_push_clean() does not leave the released half marked
     * as independently live. */
    __atomic_store_n(&pfa.meta[pfn].refcount, 0, __ATOMIC_RELEASE);
    frame_trace(pfn);
    pfa_release_to_buddy_locked(pfn, actual_order);
    spin_unlock_irqrestore(&pfa.lock, flags);
}

pfn_t pfa_alloc_page(void) { return pfa_alloc(0); }
void  pfa_free_page(pfn_t pfn) { pfa_free(pfn, 0); }

/* Audit orphan scan: frames whose freemap bit is set (claimed on a buddy
 * free list) but that no list walk can reach.  A set-bit/unreachable frame
 * means its list links were severed after insertion — the signature of a
 * listed node being swallowed by a larger block or having its meta
 * overwritten.  Sized for 1M frames (4GB RAM); the scan is skipped on
 * larger machines rather than allocating. */
#define PFA_AUDIT_MAX_FRAMES (1u << 20)
static uint8_t g_pfa_audit_seen[PFA_AUDIT_MAX_FRAMES / 8];

static void pfa_audit_orphan_scan(void)
{
    if (!g_pfa_freemap || pfa.total_frames > PFA_AUDIT_MAX_FRAMES) {
        printf("[PFA AUDIT] orphan scan skipped (frames=%lu)\n",
               (unsigned long)pfa.total_frames);
        return;
    }
    memset(g_pfa_audit_seen, 0, (pfa.total_frames + 7) / 8);

    for (int o = 0; o <= MAX_ORDER; o++) {
        unsigned walked = 0;
        pfn_t p = pfa.free_lists[o].head;
        while (p != PFN_NONE && walked <= pfa.total_frames) {
            if (p < PFA_AUDIT_MAX_FRAMES)
                g_pfa_audit_seen[p >> 3] |= (uint8_t)(1u << (p & 7));
            walked++;
            pfn_t n = pfn_valid(p) ? pfa.meta[p].next : PFN_NONE;
            if (n == p)
                break;
            p = n;
        }
    }

    unsigned orphans = 0;
    for (pfn_t pfn = 0; pfn < pfa.total_frames; pfn++) {
        if (!PFA_FREEMAP_TEST(pfn))
            continue;
        if (g_pfa_audit_seen[pfn >> 3] & (uint8_t)(1u << (pfn & 7)))
            continue;
        orphans++;
        if (orphans <= 16) {
            printf("[PFA AUDIT] ORPHAN pfn=%lu flags=0x%x order=%u "
                   "refcount=%u prev=%lu next=%lu\n",
                   (unsigned long)pfn, pfa.meta[pfn].flags,
                   pfa.meta[pfn].order, pfa.meta[pfn].refcount,
                   (unsigned long)pfa.meta[pfn].prev,
                   (unsigned long)pfa.meta[pfn].next);
            frame_trace_dump_pfn(pfn);
        }
    }
    printf("[PFA AUDIT] orphan scan: %u frame(s) on freemap but unreachable\n",
           orphans);
    pfa_hist_dump_all();
}

/*
 * Pre-shutdown audit: walk every free list and check that the doubly-linked
 * links, the bitmap and the metadata agree.  Returns the number of errors
 * found (0 = the lists are intact).  A step bound keeps a corrupted cyclic list
 * from hanging the audit.
 */
int pfa_audit_lists(void)
{
    int errors = 0;
    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    for (int o = 0; o <= MAX_ORDER; o++) {
        pfn_t prev = PFN_NONE;
        unsigned walked = 0;
        pfn_t p = pfa.free_lists[o].head;
        while (p != PFN_NONE && walked <= pfa.total_frames) {
            if (!pfn_valid(p) ||
                pfa.meta[p].flags != FRAME_F_FREE ||
                pfa.meta[p].order != (uint8_t)o ||
                pfa.meta[p].prev != prev ||
                !PFA_FREEMAP_TEST(p)) {
                printf("[PFA AUDIT] order=%d node=%llu BAD: valid=%u "
                       "flags=0x%x order_meta=%u expected_prev=%llu "
                       "actual_prev=%llu freemap=%u\n",
                       o, (unsigned long long)p,
                       pfn_valid(p) ? 1u : 0u,
                       pfn_valid(p) ? pfa.meta[p].flags : 0u,
                       pfn_valid(p) ? pfa.meta[p].order : 0u,
                       (unsigned long long)prev,
                       pfn_valid(p) ? (unsigned long long)pfa.meta[p].prev : 0ull,
                       pfn_valid(p) ? PFA_FREEMAP_TEST(p) : 0u);
                errors++;
                break;
            }
            walked++;
            prev = p;
            p = pfa.meta[p].next;
        }
        if (walked > pfa.total_frames) {
            printf("[PFA AUDIT] order=%d walk overrun (cycle?)\n", o);
            errors++;
            continue;
        }
        if (walked != pfa.free_lists[o].count) {
            printf("[PFA AUDIT] order=%d count mismatch: walked=%u stored=%u\n",
                   o, walked, pfa.free_lists[o].count);
            errors++;
        }
    }
    if (errors)
        pfa_audit_orphan_scan();
    spin_unlock_irqrestore(&pfa.lock, flags);
    return errors;
}

static void frame_get_atomic(pfn_t pfn) {
    /* A zero-refcount frame is free or unowned: taking a reference on it
     * means the caller found it through a dangling PTE/stale bookkeeping.
     * Resurrecting it here would later surface as a double free or as a
     * bogus buddy merge against stale metadata — fail loudly instead. */
    uint16_t cur = __atomic_load_n(&pfa.meta[pfn].refcount, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0) {
            printf("[PFA GET-FREE] pfn=%lu flags=0x%x order=%u pid=%d ra=%p cpu=%u\n",
                   (unsigned long)pfn, pfa.meta[pfn].flags, pfa.meta[pfn].order,
                   proc_current() ? proc_task_pid(proc_current()) : -1,
                   (void *)__builtin_return_address(0), cpu_current_id());
            frame_trace_dump_pfn(pfn);
            panic("pfa: frame_get on unreferenced frame");
        }
        if (__atomic_compare_exchange_n(&pfa.meta[pfn].refcount, &cur,
                                        (uint16_t)(cur + 1), 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
    }
}

int pfa_can_split_allocated(pfn_t head, int order)
{
    if (order <= 0 || order > MAX_ORDER)
        return 0;
    const pfa_range_t *range = pfa_range_for_pfn(head);
    pfn_t count = 1u << order;
    if (!range || count > range->end_pfn - head)
        return 0;
    return pfa.meta[head].flags == FRAME_F_ALLOC &&
           pfa.meta[head].order == (uint8_t)order &&
           __atomic_load_n(&pfa.meta[head].refcount, __ATOMIC_ACQUIRE) == 1;
}

int pfa_split_allocated(pfn_t head, int order)
{
    if (order < 0 || order > MAX_ORDER)
        return -1;
    const pfa_range_t *range = pfa_range_for_pfn(head);
    pfn_t count = 1u << order;
    if (!range || count > range->end_pfn - head)
        return -1;
    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    if (pfa.meta[head].order != order ||
        __atomic_load_n(&pfa.meta[head].refcount, __ATOMIC_ACQUIRE) != 1) {
        spin_unlock_irqrestore(&pfa.lock, flags);
        return -1;
    }
    for (pfn_t i = 0; i < count; i++) {
        if (pfa.meta[head + i].flags != FRAME_F_ALLOC ||
            (i && __atomic_load_n(&pfa.meta[head + i].refcount, __ATOMIC_ACQUIRE))) {
            spin_unlock_irqrestore(&pfa.lock, flags);
            return -1;
        }
    }
    for (pfn_t i = 0; i < count; i++) {
        pfa.meta[head + i].order = 0;
        __atomic_store_n(&pfa.meta[head + i].refcount, 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&pfa.lock, flags);
    return 0;
}

void frame_get(pfn_t pfn) {
    if (!pfn_valid(pfn)) return;
    frame_get_atomic(pfn);
}

/* Retain a bounded set of already-owned frames without taking pfa.lock.
 * As with frame_get(), invalid PFNs are skipped. Callers requiring a complete
 * batch must own valid mappings/references and prevalidate every PFN first;
 * runtime PFA ranges are stable. A valid but unreferenced PFN still triggers
 * frame_get_atomic()'s panic diagnostic, not a recoverable batch failure. */
void frame_get_many(const pfn_t *pfns, size_t count) {
    if (!pfns || !count) return;
    for (size_t i = 0; i < count; i++) {
        if (pfn_valid(pfns[i]))
            frame_get_atomic(pfns[i]);
    }
}

/* Atomically drop one frame reference; returns 1 if this caller dropped the
 * final reference (now exclusively owning the zero-refcount frame), 0 else. */
static inline int frame_dec_to_zero(pfn_t pfn) {
    uint16_t cur = __atomic_load_n(&pfa.meta[pfn].refcount, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0)
            return 0;
        if (__atomic_compare_exchange_n(&pfa.meta[pfn].refcount, &cur,
                                        (uint16_t)(cur - 1), 1,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return cur == 1;
    }
}

void frame_put(pfn_t pfn) {
    if (!pfn_valid(pfn)) return;
    if (!frame_dec_to_zero(pfn))
        return;

    frame_trace(pfn);
    uint8_t fl = FRAME_F_ALLOC;
    if (pfa.meta[pfn].order == 0 &&
        __atomic_compare_exchange_n(&pfa.meta[pfn].flags, &fl,
                                    FRAME_F_PCP, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pfa_put_order0_local(pfn);
        return;
    }

    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    if (pfa.meta[pfn].flags == FRAME_F_PCP || PFA_FREEMAP_TEST(pfn))
        panic("pfa: double free in frame_put");
    int actual_order = (int)pfa.meta[pfn].order;
    if (actual_order >= 0 && actual_order <= MAX_ORDER)
        pfa_release_to_buddy_locked(pfn, actual_order);
    spin_unlock_irqrestore(&pfa.lock, flags);
}

void frame_put_many(const pfn_t *pfns, size_t count) {
    if (!pfns || !count) return;
    pfn_t slow[64];
    size_t slow_count = 0;

    for (size_t i = 0; i < count; i++) {
        pfn_t pfn = pfns[i];
        if (!pfn_valid(pfn))
            continue;
        if (!frame_dec_to_zero(pfn))
            continue;
        frame_trace(pfn);
        uint8_t fl = FRAME_F_ALLOC;
        if (pfa.meta[pfn].order == 0 &&
            __atomic_compare_exchange_n(&pfa.meta[pfn].flags, &fl,
                                        FRAME_F_PCP, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            pfa_put_order0_local(pfn);
        } else {
            slow[slow_count++] = pfn;
            if (slow_count == ARRAY_SIZE(slow)) {
                uint64_t flags = spin_lock_irqsave(&pfa.lock);
                for (size_t j = 0; j < slow_count; j++) {
                    pfn_t sp = slow[j];
                    if (pfa.meta[sp].flags == FRAME_F_PCP ||
                        PFA_FREEMAP_TEST(sp))
                        panic("pfa: double free in frame_put_many");
                    int o = (int)pfa.meta[sp].order;
                    if (o >= 0 && o <= MAX_ORDER)
                        pfa_release_to_buddy_locked(sp, o);
                }
                spin_unlock_irqrestore(&pfa.lock, flags);
                slow_count = 0;
            }
        }
    }

    if (slow_count) {
        uint64_t flags = spin_lock_irqsave(&pfa.lock);
        for (size_t j = 0; j < slow_count; j++) {
            pfn_t sp = slow[j];
            if (pfa.meta[sp].flags == FRAME_F_PCP || PFA_FREEMAP_TEST(sp))
                panic("pfa: double free in frame_put_many");
            int o = (int)pfa.meta[sp].order;
            if (o >= 0 && o <= MAX_ORDER)
                pfa_release_to_buddy_locked(sp, o);
        }
        spin_unlock_irqrestore(&pfa.lock, flags);
    }
}

/* pfa_t documents lock as protecting every mutable field above free_frames, so
 * read it under pfa.lock.  Include the per-CPU order-0 caches, which hold
 * already-taken frames ready for immediate local allocation. */
size_t pfa_free_count(void) {
    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    size_t n = pfa.free_frames;
    spin_unlock_irqrestore(&pfa.lock, flags);
    for (unsigned c = 0; c < CONFIG_NR_CPUS; c++)
        n += __atomic_load_n(&g_pfa_cpu_batches[c].count, __ATOMIC_RELAXED);
    return n;
}

void pfa_get_huge_stats(pfa_huge_stats_t *stats) {
    if (!stats)
        return;
    memset(stats, 0, sizeof(*stats));
    if (PMD_ORDER > MAX_ORDER)
        return;

    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    stats->total_huge_pages = pfa.total_frames / PMD_PAGE_COUNT;
    for (int order = PMD_ORDER; order <= MAX_ORDER; order++) {
        size_t huge_per_block = 1UL << (order - PMD_ORDER);
        stats->free_huge_pages += pfa.free_lists[order].count * huge_per_block;
    }
    spin_unlock_irqrestore(&pfa.lock, flags);
}
