/*
 * A20OS core MM — address-space context and TLB shootdown.
 *
 * Scope: the CPU-side half of an address space.  mm_arch_context_init() binds
 * an mm to this CPU, mm_context_enter/leave() switch it, and the
 * mm_tlb_* family implements shootdown plus the hold counters that keep a page
 * frame alive across a remote CPU that may still have it translated.
 *
 * The split from the rest of MM is load-bearing for readability: the raw
 * page-table walk lives in mm/mm.c, the VMA list in mm/vma.c, and the map /
 * unmap / protect request paths in mm/mmap.c, mm/munmap.c and mm/mprotect.c.
 * What stays here is only the state that outlives a single syscall -- the ASID,
 * the active_cpu bitmap, and the TLB hold queue.
 *
 * MM_TLB_HOLD_FRAME vs MM_TLB_HOLD_PAGE: a frame hold pins one physical page
 * for a range of virtual addresses that share it (huge pages and the
 * demote-then-free path); a page hold pins a page-cache page whose frame may
 * be released and reallocated while translations linger.  They take different
 * paths in mm_tlb_queue_hold() and must not be conflated.
 */
#include "mm/vm.h"
#include "mm/vm_internal.h"
#include "mm/shutdown_write.h"
#include "mm/mm.h"
#include "mm/vdso.h"
#include "mm/frame.h"
#include "mm/pt.h"
#include "mm/failinject.h"
#include "mm/slab.h"
#include "mm/vmo.h"
#include "mm/fault.h"
#include "mm/swap.h"
#include "fs/vfs.h"
#include "fs/page_cache.h"
#include "fs/aio.h"
#include "ipc/sysv_shm.h"
#include "proc/proc.h"
#include "proc/proc_internal.h"
#include "core/string.h"
#include "core/panic.h"
#include "core/klog.h"
#include "core/perf.h"
#include "core/smp.h"
#include "core/timer.h"

enum {
    MM_TLB_HOLD_FRAME = 1,
    MM_TLB_HOLD_PAGE = 2,
    MM_TLB_HOLD_PT = 3,
    MM_TLB_HOLD_PAGES = 4,
    MM_TLB_HOLD_FRAMES = 5,
    MM_TLB_HOLD_FRAME_RUN = 6,
};

/* One allocation retains a bounded run; the embedded list node is first so
 * the common drain can free the allocation through its mm_tlb_hold_t pointer. */
typedef struct mm_tlb_page_run {
    mm_tlb_hold_t hold;
    size_t count;
    page_cache_page_t *pages[];
} mm_tlb_page_run_t;

typedef struct mm_tlb_frame_run {
    mm_tlb_hold_t hold;
    pfn_t frames[32];
} mm_tlb_frame_run_t;

/* Caller owns mm->lock and a live pin for every supplied object. */
int mm_tlb_hold_pages(mm_struct_t *mm, page_cache_page_t **pages, size_t count)
{
    if (!mm || !pages || !count || count > 64)
        return -EINVAL;
    for (size_t i = 0; i < count; i++)
        if (!pages[i] || !pages[i]->vnode)
            return -EINVAL;
    mm_tlb_page_run_t *run = kcalloc_atomic(1, sizeof(*run) + count * sizeof(*pages));
    if (!run)
        return -ENOMEM;
    run->count = count;
    run->hold.kind = MM_TLB_HOLD_PAGES;
    for (size_t i = 0; i < count; i++) {
        page_cache_pin(pages[i]);
        run->pages[i] = pages[i];
    }
    run->hold.next = mm->tlb_holds;
    mm->tlb_holds = &run->hold;
    return 0;
}

/* Reserve bookkeeping before a mutation whose commit/rollback must not
 * allocate. The caller owns mm->lock and the transaction's tlb_lock. */
int mm_tlb_reserve_holds(mm_struct_t *mm, size_t count)
{
    if (!mm || count > SIZE_MAX / sizeof(mm_tlb_hold_t)) return -ENOMEM;
    while (count--) {
        mm_tlb_hold_t *hold = kcalloc_atomic(1, sizeof(*hold));
        if (!hold) return -ENOMEM;
        hold->next = mm->tlb_spares;
        mm->tlb_spares = hold;
    }
    return 0;
}

static mm_tlb_hold_t *mm_tlb_alloc_hold(mm_struct_t *mm)
{
    mm_tlb_hold_t *hold = mm->tlb_spares;
    if (!hold) return kcalloc_atomic(1, sizeof(*hold));
    mm->tlb_spares = hold->next;
    memset(hold, 0, sizeof(*hold));
    return hold;
}

/* Queue a detached page-table page for release after the shootdown barrier.
 * The hold list delays the page table's unique pfa_free ownership until
 * readers drain; this does not take a frame_get reference. */
int mm_pt_hold_table(mm_struct_t *mm, pfn_t pfn, int level)
{
    if (!mm) return -EINVAL;
    mm_tlb_hold_t *hold = mm_tlb_alloc_hold(mm);
    if (!hold)
        return -ENOMEM;
    if (!pfn_valid(pfn)) {
        kfree(hold);
        return -EINVAL;
    }
    hold->frame = pfn;
    hold->page = NULL;
    hold->kind = MM_TLB_HOLD_PT;
    hold->pt_level = (uint8_t)level;
    /* Caller holds mm->lock (or the final mm reference). The hold preserves
     * the page table's unique allocation ownership until the grace period;
     * do not frame_get/frame_put this PFN. */
    hold->next = mm->tlb_holds;
    mm->tlb_holds = hold;
    return 0;
}

static void mm_arch_context_set(mm_struct_t *mm, uint32_t asid)
{
    if (!mm)
        return;
    mm->arch_asid = asid;
    mm->tlb_generation = 1;
    memset(mm->tlb_cpu_generation, 0, sizeof(mm->tlb_cpu_generation));
}

void mm_arch_context_init(mm_struct_t *mm)
{
    if (!mm)
        return;
    mm_arch_context_set(mm, arch_mm_context_alloc());
}

uint64_t mm_address_space_token(const mm_struct_t *mm)
{
    if (!mm || !mm->pgdir)
        return 0;
    return arch_mm_address_space_token(mm->pgdir, mm->arch_asid);
}

void mm_tlb_invalidate_begin(mm_struct_t *mm)
{
    if (mm) {
        a20_perf_count(A20_PERF_MM_TLB_TRANSACTIONS);
        mutex_lock(&mm->tlb_lock);
        mm->tlb_pending = 0;
        mm->tlb_start = 0;
        mm->tlb_end = 0;
    }
}

void mm_tlb_note_change(mm_struct_t *mm, vaddr_t addr, size_t size)
{
    if (!mm || size == 0)
        return;
    vaddr_t end = addr + size;
    if (end < addr)
        end = ~(vaddr_t)0;
    if (!mm->tlb_pending) {
        mm->tlb_start = addr;
        mm->tlb_end = end;
        mm->tlb_pending = 1;
    } else {
        if (addr < mm->tlb_start)
            mm->tlb_start = addr;
        if (end > mm->tlb_end)
            mm->tlb_end = end;
    }
}

void mm_context_enter(mm_struct_t *mm, unsigned cpu)
{
    if (mm && cpu < 32) {
        __atomic_fetch_or(&mm->active_cpus, 1U << cpu, __ATOMIC_ACQ_REL);
        /* The active bit must be globally visible before the architecture can
         * install this mm's page-table token. */
        arch_mb();
        /* This convergence is not arch-specific.  Only riscv64 defines
         * ARCH_MM_CONTEXT_ALLOC, so on x86_64 mm->arch_asid is always 0 and
         * gating on it made the whole block dead code.  Without it a CPU that
         * sets its active_cpus bit after mm_tlb_invalidate_finish() sampled
         * the mask is neither IPI'd nor able to self-heal, and keeps stale
         * translations of frames the shootdown already released. */
        if (cpu < CONFIG_NR_CPUS) {
            unsigned flushes = 0;
            for (;;) {
                uint64_t generation = __atomic_load_n(
                    &mm->tlb_generation, __ATOMIC_ACQUIRE);
                uint64_t seen = __atomic_load_n(
                    &mm->tlb_cpu_generation[cpu], __ATOMIC_ACQUIRE);
                if (seen == generation)
                    break;
                flushes++;
                arch_tlb_flush_asid_local(mm->arch_asid);
                __atomic_store_n(&mm->tlb_cpu_generation[cpu], generation,
                                 __ATOMIC_RELEASE);
                arch_mb();
                if (__atomic_load_n(&mm->tlb_generation,
                                    __ATOMIC_ACQUIRE) == generation)
                    break;
            }
            a20_perf_count(A20_PERF_MM_CONTEXT_ENTERS);
            if (flushes) {
                a20_perf_count(A20_PERF_MM_TLB_CONVERGE_WAITS);
                a20_perf_add(A20_PERF_MM_TLB_CONVERGE_FLUSHES, flushes);
            }
        }
    }
}

void mm_context_leave(mm_struct_t *mm, unsigned cpu)
{
    if (mm && cpu < 32)
        __atomic_fetch_and(&mm->active_cpus, ~(1U << cpu), __ATOMIC_RELEASE);
}

static int mm_tlb_queue_hold(mm_struct_t *mm, pfn_t frame,
                             page_cache_page_t *page, uint8_t kind)
{
    if (!mm)
        return -EINVAL;
    mm_tlb_hold_t *hold = mm_tlb_alloc_hold(mm);
    if (!hold)
        return -ENOMEM;

    hold->frame = frame;
    hold->page = page;
    hold->kind = kind;

    if (kind == MM_TLB_HOLD_FRAME) {
        if (!pfn_valid(frame)) {
            kfree(hold);
            return -EINVAL;
        }
        frame_get(frame);
    } else if (kind == MM_TLB_HOLD_PAGE) {
        if (!page || !page->vnode) {
            kfree(hold);
            return -EINVAL;
        }
        /* Callers already own a mapping/lookup pin. Reacquire a reference
         * to that exact live object, without a redundant global hash lookup. */
        page_cache_pin(page);
    } else {
        kfree(hold);
        return -EINVAL;
    }

    /* The caller owns mm->lock (or the final mm reference in mm_destroy). */
    hold->next = mm->tlb_holds;
    mm->tlb_holds = hold;
    return 0;
}

int mm_tlb_hold_frame(mm_struct_t *mm, pfn_t pfn)
{
    if (!mm || !pfn_valid(pfn))
        return -EINVAL;
    /* A mutation with a reservation must remain allocation-free. Other
     * transactions can pack consecutive frame holds into the inline buffer
     * or an overflow heap node. */
    if (mm->tlb_spares)
        return mm_tlb_queue_hold(mm, pfn, NULL, MM_TLB_HOLD_FRAME);

    if (mm->tlb_inline_count < MM_TLB_INLINE_FRAMES) {
        frame_get(pfn);
        mm->tlb_inline_frames[mm->tlb_inline_count++] = pfn;
        return 0;
    }

    mm_tlb_hold_t *hold = mm->tlb_holds;
    if (!hold || hold->kind != MM_TLB_HOLD_FRAMES ||
        hold->nr_frames == ARRAY_SIZE(hold->frames)) {
        hold = mm_tlb_alloc_hold(mm);
        if (!hold)
            return -ENOMEM;
        hold->kind = MM_TLB_HOLD_FRAMES;
        hold->next = mm->tlb_holds;
        mm->tlb_holds = hold;
    }
    frame_get(pfn);
    hold->frames[hold->nr_frames++] = pfn;
    return 0;
}

#if defined(ARCH_HAS_PGTABLE_OPS) && !defined(CONFIG_NOMMU)
/* The caller owns mm->lock and the transaction. Retain the mapping refs
 * directly in the hold so no frame can be recycled before the shootdown. */
int mm_tlb_unmap_frame_run(mm_struct_t *mm, vaddr_t va, size_t pages)
{
    if (mm->tlb_spares)
        return 0;
    if (mm->tlb_inline_count < MM_TLB_INLINE_FRAMES) {
        size_t avail = MM_TLB_INLINE_FRAMES - mm->tlb_inline_count;
        size_t want = pages < avail ? pages : avail;
        int count = pt_unmap_frame_run(mm, va, (int)want,
                                       mm->tlb_inline_frames +
                                           mm->tlb_inline_count);
        if (!count)
            return 0;
        mm->tlb_inline_count = (uint8_t)(mm->tlb_inline_count + (uint8_t)count);
        mm_tlb_note_change(mm, va, (size_t)count * PAGE_SIZE);
        mm_rss_sub_clamped(mm, count);
        return count;
    }
    mm_tlb_frame_run_t *run = kmalloc_atomic(sizeof(*run));
    if (!run)
        return 0;
    if (pages > ARRAY_SIZE(run->frames))
        pages = ARRAY_SIZE(run->frames);
    int count = pt_unmap_frame_run(mm, va, pages, run->frames);
    if (!count) {
        kfree(run);
        return 0;
    }
    run->hold.kind = MM_TLB_HOLD_FRAME_RUN;
    run->hold.nr_frames = count;
    run->hold.next = mm->tlb_holds;
    mm->tlb_holds = &run->hold;
    mm_tlb_note_change(mm, va, (size_t)count * PAGE_SIZE);
    mm_rss_sub_clamped(mm, count);
    return count;
}
#endif

int mm_tlb_hold_page(mm_struct_t *mm, page_cache_page_t *page)
{
    return mm_tlb_queue_hold(mm, PFN_NONE, page, MM_TLB_HOLD_PAGE);
}

/* Release detached mappings after shootdown and page-table readers have
 * drained. Ordinary mapped frames own references and can be batched through
 * frame_put_many(); page-table pages instead retain their unique allocation
 * ownership and must be returned only through pfa_free(). */
static void mm_tlb_release_holds(mm_tlb_hold_t *hold)
{
    pfn_t frame_chunk[64];
    size_t frame_count = 0;

    while (hold) {
        mm_tlb_hold_t *next = hold->next;
        if (hold->kind == MM_TLB_HOLD_PT) {
            int order = (hold->pt_level == ARCH_PT_ROOT_LEVEL)
                            ? ARCH_PT_ROOT_ORDER
                            : 0;
            pfa_free(hold->frame, order);
            hold->frame = PFN_NONE;
        } else if (hold->kind == MM_TLB_HOLD_FRAME_RUN) {
            mm_tlb_frame_run_t *run = (mm_tlb_frame_run_t *)hold;
            frame_put_many(run->frames, hold->nr_frames);
        } else if (hold->kind == MM_TLB_HOLD_FRAME || hold->kind == MM_TLB_HOLD_FRAMES) {
            int grouped = hold->kind == MM_TLB_HOLD_FRAMES;
            size_t n = grouped ? hold->nr_frames : 1;
            const pfn_t *frames = grouped ? hold->frames : &hold->frame;
            if (frame_count + n > sizeof(frame_chunk) / sizeof(frame_chunk[0])) {
                frame_put_many(frame_chunk, frame_count);
                frame_count = 0;
            }
            for (size_t i = 0; i < n; i++)
                frame_chunk[frame_count++] = frames[i];
        } else if (hold->kind == MM_TLB_HOLD_PAGE) {
            page_cache_put(hold->page);
        } else if (hold->kind == MM_TLB_HOLD_PAGES) {
            mm_tlb_page_run_t *run = (mm_tlb_page_run_t *)hold;
            for (size_t i = 0; i < run->count; i++)
                page_cache_put(run->pages[i]);
        }
        kfree(hold);
        hold = next;
    }

    if (frame_count)
        frame_put_many(frame_chunk, frame_count);
}

void mm_tlb_invalidate_finish(mm_struct_t *mm)
{
    if (!mm)
        return;

    /* CPU identity, local flush and per-CPU generation publication form one
     * pinned operation, just as in the single-page shootdown path. */
    preempt_disable();
    int transaction_flushed = 0;

    uint64_t generation = __atomic_load_n(&mm->tlb_generation,
                                           __ATOMIC_RELAXED);
    uint32_t flushed_cpus = 0;
    if (mm->tlb_pending) {
        generation = __atomic_add_fetch(&mm->tlb_generation, 1,
                                        __ATOMIC_RELEASE);
    }

    if (mm->tlb_pending && smp_remote_tlb_flush_supported()) {
        /* Publish PTE changes before sampling active CPUs. A CPU which enters
         * after this snapshot flushes locally while switching page tables. */
        arch_mb();
        uint32_t targets =
            __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE) &
            smp_online_cpu_mask();
        unsigned current = cpu_current_id();
        uint64_t start = mm->tlb_start;
        uint64_t size = mm->tlb_end - mm->tlb_start;
        if (current < 32 && (targets & (1U << current))) {
            if (size > 0 && size <= 32UL * PAGE_SIZE) {
                vaddr_t va = start & ~(vaddr_t)(PAGE_SIZE - 1);
                vaddr_t raw_end = start + size;
                vaddr_t end = (raw_end < start) ? ~(vaddr_t)0 : ROUND_UP(raw_end, PAGE_SIZE);
                if (end > va) {
                    for (; va < end; va += PAGE_SIZE)
                        arch_tlb_flush_page_local(va);
                } else {
                    arch_tlb_flush_asid_local(mm->arch_asid);
                }
            } else {
                arch_tlb_flush_asid_local(mm->arch_asid);
            }
            transaction_flushed = 1;
            flushed_cpus |= 1U << current;
            targets &= ~(1U << current);
        }
        if (targets) {
            uint32_t remote_targets = targets;
            transaction_flushed = 1;
            a20_perf_add(A20_PERF_MM_TLB_REMOTE_CPUS,
                         (uint64_t)__builtin_popcount(targets));
            if (smp_remote_tlb_flush_asid(targets, start, size,
                                          mm->arch_asid) < 0)
                panic("mm: targeted remote TLB flush failed");
            flushed_cpus |= remote_targets;
        }
    } else if (mm->tlb_pending) {
        /* Keep the pre-Batch-B behavior on architectures or boards without
         * synchronous targeted shootdown support. */
        arch_tlb_flush();
        transaction_flushed = 1;
        flushed_cpus = smp_online_cpu_mask();
    }

    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS && cpu < 32; cpu++) {
        if (flushed_cpus & (1U << cpu))
            __atomic_store_n(&mm->tlb_cpu_generation[cpu], generation,
                             __ATOMIC_RELEASE);
    }

    preempt_enable();

    /* Count one transaction if it requested any local, global, or remote
     * shootdown. This is not a count of every architecture-local flush. */
    if (transaction_flushed)
        a20_perf_count(A20_PERF_MM_TLB_TRANSACTION_FLUSHES);

    pfn_t inline_frames[MM_TLB_INLINE_FRAMES];
    uint8_t inline_count = 0;

    uint64_t flags = spin_lock_irqsave(&mm->lock);
    mm_tlb_hold_t *hold = mm->tlb_holds;
    mm_tlb_hold_t *spares = mm->tlb_spares;
    inline_count = mm->tlb_inline_count;
    if (inline_count > MM_TLB_INLINE_FRAMES)
        inline_count = MM_TLB_INLINE_FRAMES;
    for (uint8_t i = 0; i < inline_count; i++)
        inline_frames[i] = mm->tlb_inline_frames[i];
    mm->tlb_inline_count = 0;
    mm->tlb_holds = NULL;
    mm->tlb_spares = NULL;
    spin_unlock_irqrestore(&mm->lock, flags);

    /* A detached page-table page may still be reachable by a cursor that
     * cached the pointer during its descent, so releasing it needs both the
     * shootdown above AND an empty read-side section.  The loop is bounded:
     * a cursor holds its lock only for the length of a few page-table
     * operations, so a stuck count means a lost cursor, not contention. */
    if (hold || inline_count ||
        __atomic_load_n(&mm->pt_retire, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&mm->pt_readers, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&mm->tlb_holds, __ATOMIC_ACQUIRE)) {
                uint64_t spin_flags = spin_lock_irqsave(&mm->lock);
                mm_tlb_hold_t *again = mm->tlb_holds;
                mm->tlb_holds = NULL;
                spin_unlock_irqrestore(&mm->lock, spin_flags);
                /* Republish so a concurrent queue survives the wait. */
                for (mm_tlb_hold_t *t = again; t; ) {
                    mm_tlb_hold_t *n = t->next;
                    t->next = hold;
                    hold = t;
                    t = n;
                }
            }
            arch_cpu_relax();
        }
    }

    /* The shootdown and pt_readers grace period above are unchanged; now
     * release ordinary references in batches and unique PT allocations via
     * pfa_free, never through both ownership paths. */
    if (inline_count)
        frame_put_many(inline_frames, inline_count);
    mm_tlb_release_holds(hold);
    mm_pt_retire_drain(mm);

    while (spares) {
        mm_tlb_hold_t *next = spares->next;
        kfree(spares);
        spares = next;
    }

    /* VMA release may drop the final VMO or page-cache owner and therefore
     * belongs after the same shootdown boundary. */
    mm_vma_flush_deferred(mm);
    mm->tlb_pending = 0;
    mutex_unlock(&mm->tlb_lock);
}

/*
 * mm_tlb_shootdown_page — local and remote shootdown for a single PTE change made
 * outside the mm_tlb_* transaction machinery (COW faults).
 *
 * Flush the calling CPU as well: COW may be triggered by copy_to_user(),
 * which writes through the direct map and does not take a hardware fault on
 * the stale user translation.  Keep the CPU pinned until all target and
 * generation bookkeeping is complete.
 * Publish the PTE change with a tlb_generation bump so a CPU that left this
 * address space and re-enters it (ASID hardware) flushes on the way in via
 * mm_context_enter, then invalidate only the CPUs currently running this
 * address space (mm->active_cpus) instead of broadcasting to every online
 * CPU.  On QEMU (no ASID) a CPU that is not active flushed its whole TLB on
 * the satp switch, so it cannot hold a stale translation.
 */
void mm_tlb_shootdown_page(mm_struct_t *mm, vaddr_t addr)
{
    if (!mm)
        return;

    preempt_disable();
    uint64_t generation =
        __atomic_add_fetch(&mm->tlb_generation, 1, __ATOMIC_RELEASE);
    arch_mb();
    arch_tlb_flush_page_local(addr);

    uint32_t targets =
        __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE) &
        smp_online_cpu_mask();
    unsigned current = cpu_current_id();
    uint32_t flushed = 0;
    if (current < 32) {
        /* This pinned CPU was flushed above. */
        targets &= ~(1U << current);
        flushed |= 1U << current;
    }

    if (targets) {
        if (smp_remote_tlb_flush_supported()) {
            a20_perf_add(A20_PERF_MM_TLB_REMOTE_CPUS,
                         (uint64_t)__builtin_popcount(targets));
            if (smp_remote_tlb_flush_asid(targets, addr, PAGE_SIZE,
                                          mm->arch_asid) < 0)
                panic("mm: targeted COW TLB shootdown failed");
            flushed |= targets;
        } else {
            arch_tlb_flush();
            flushed = smp_online_cpu_mask();
        }
    }

    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS && cpu < 32; cpu++)
        if (flushed & (1U << cpu))
            __atomic_store_n(&mm->tlb_cpu_generation[cpu], generation,
                             __ATOMIC_RELEASE);
    preempt_enable();
}

/*
 * MM_VMA_PTE_AUDIT:
 * - VMA write paths live in mm_mmap(), mm_mmap_file(), mm_munmap(),
 *   mm_mprotect(), mm_mremap(), mm_brk(), exec loaders, fork(), and exit
 *   teardown. They must preserve sorted/non-overlapping mmap lists and account
 *   total_vm/rss/locked_vm while holding the address-space write exclusion
 *   defined by MM_LOCK_MODEL.
 * - Page-table write paths live in COW/demand faults, file/VMO faults,
 *   huge-page demotion, unmap, mprotect, brk shrink, fork COW setup, ELF exec,
 *   and user-copy dirty marking. Each path must document whether it uses a page
 *   TLB flush or full address-space flush.
 */



int mm_demote_huge_page(mm_struct_t *mm, vaddr_t addr) {
    int level = 0;
    vaddr_t base = 0;
    size_t size = 0;
    pte_t *pte = pt_lookup_leaf(mm->pgdir, addr, &level, &base, &size);
    if (!pte || !(*pte & PTE_V) || level == 0)
        return 0;
    if (size != PMD_SIZE)
        return -EOPNOTSUPP;

    paddr_t old_pa = arch_pte_addr(*pte);
    pte_t flags = arch_pte_flags(*pte);
#ifdef ARCH_PTE_BLOCK_ONLY_FLAGS
    /* Demoted 4 KiB leaves must not reinterpret block-only PS (bit 7) as PAT. */
    flags &= ~(pte_t)ARCH_PTE_BLOCK_ONLY_FLAGS;
#endif
    pfn_t old_pfn = phys_to_pfn(old_pa);
    if (!pfn_valid(old_pfn))
        return -ENOMEM;
    if (mm_fail_inject(MM_FAIL_STAGE_HUGE_DEMOTE))
        return -ENOMEM;

    /* Exclusive huge frames split in place: every 4 KiB leaf keeps the exact
     * same physical address as the 2 MiB block, so sibling threads writing
     * through a cached 2 MiB TLB entry cannot lose stores during demote. */
    if (pfa_can_split_allocated(old_pfn, PMD_ORDER)) {
        if (pt_unmap_leaf(mm, base, NULL, NULL, NULL, NULL) < 0)
            return -EINVAL;
        int r0 = pt_map(mm->pgdir, base, old_pa, flags);
        if (r0 < 0) {
            (void)pt_map_huge(mm, base, old_pa, flags, MM_ST_ANON_MAPPED);
            return r0;
        }
        for (size_t i = 1; i < PMD_PAGE_COUNT; i++) {
            int r = pt_map(mm->pgdir, base + i * PAGE_SIZE,
                           old_pa + i * PAGE_SIZE, flags);
            if (r < 0)
                panic("mm_demote_huge_page: L0 map failed after L0 alloc");
        }
        if (pfa_split_allocated(old_pfn, PMD_ORDER) != 0)
            panic("mm_demote_huge_page: exclusive huge frame split failed");
        mm_tlb_note_change(mm, base, size);
        arch_tlb_flush_page_local(base);
        return 0;
    }

    if (mm_tlb_hold_frame(mm, old_pfn) < 0)
        return -ENOMEM;

    pfn_t pages[PMD_PAGE_COUNT];
    for (size_t i = 0; i < PMD_PAGE_COUNT; i++)
        pages[i] = PFN_NONE;

    for (size_t i = 0; i < PMD_PAGE_COUNT; i++) {
        pages[i] = pfa_alloc_page();
        if (pages[i] == PFN_NONE) {
            for (size_t j = 0; j < i; j++)
                frame_put(pages[j]);
            return -ENOMEM;
        }
        memcpy(pfn_to_virt(pages[i]),
               (void *)(old_pa + PAGE_OFFSET + i * PAGE_SIZE),
               PAGE_SIZE);
    }

    if (pt_unmap_leaf(mm, base, NULL, NULL, NULL, NULL) < 0) {
        for (size_t i = 0; i < PMD_PAGE_COUNT; i++)
            frame_put(pages[i]);
        return -EINVAL;
    }
    mm_tlb_note_change(mm, base, size);
    frame_put(old_pfn);

    for (size_t i = 0; i < PMD_PAGE_COUNT; i++) {
        int r = pt_map(mm->pgdir, base + i * PAGE_SIZE,
                       pfn_to_phys(pages[i]), flags);
        if (r < 0)
            return r;
    }
    arch_tlb_flush_page_local(base);  /* callers flush remotely after unlock */
    return 0;
}


static __attribute__((unused)) int mm_populate_shared_range(mm_struct_t *mm, mm_seg_t *vma) {
    if ((vma->vm_flags & (VM_FILE | VM_SHARED)) == (VM_FILE | VM_SHARED)) {
        vfile_t *vf = vma->file;
        if (!vf)
            return -EBADF;
        vfile_get(vf);
        if (!vf->vnode) {
            vfs_put_file(vf);
            return -EBADF;
        }
        uint64_t start = ROUND_DOWN(vma->start, PAGE_SIZE);
        uint64_t end = ROUND_UP(vma->end, PAGE_SIZE);
        for (uint64_t va = start; va < end; va += PAGE_SIZE) {
            pte_t *pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
            if (pte && (*pte & PTE_V))
                continue;
            if (mm_shared_file_fault(mm, vma, va, vf) < 0) {
                vfs_put_file(vf);
                return -ENOMEM;
            }
        }
        vfs_put_file(vf);
        return 0;
    }

    uint64_t start = ROUND_DOWN(vma->start, PAGE_SIZE);
    uint64_t end = ROUND_UP(vma->end, PAGE_SIZE);
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        pte_t *pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
        if (pte && (*pte & PTE_V))
            continue;

        pfn_t pfn = pfa_alloc_page();
        if (pfn == PFN_NONE)
            return -ENOMEM;
        memset(pfn_to_virt(pfn), 0, PAGE_SIZE);

        int r = pt_map(mm->pgdir, va, pfn_to_phys(pfn), vma->pte_flags);
        if (r < 0) {
            frame_put(pfn);
            return r;
        }
        mm_rss_add(mm, 1);
    }
    return 0;
}

/*
 * MAP_SHARED_DIRTY_SYNC_CONTRACT:
 * - Before writing back a vnode that may be mapped shared-writable, scan every
 *   task's page tables for VM_FILE+VM_SHARED VMAs backed by that vnode.
 * - For each present leaf with the hardware dirty bit set, mark the canonical
 *   page-cache page dirty so page_cache_writeback_* will flush it.
 * - mm->lock is held while touching VMAs and g_page_cache_lock; the lock order
 *   mm->lock -> g_page_cache_lock is already established and page_cache_get(0)
 *   does not perform blocking I/O.
 */

mm_struct_t *mm_create(void) {
    mm_struct_t *mm = kcalloc(1, sizeof(mm_struct_t));
    if (!mm) return NULL;

    mm->pgdir = pt_create();
    if (!mm->pgdir) { kfree(mm); return NULL; }
    pt_map_kernel(mm->pgdir);

    mm->dumpable   = 1;
    mm->mmap       = NULL;
    mm->brk        = 0;
    mm->start_brk  = 0;
    mm->mmap_base  = mm_aslr_mmap_base();
    mm->stack_top  = 0;
    mm->stack_bottom = 0;
    mm->total_vm   = 0;
    mm_rss_set(mm, 0);
    mm->locked_vm  = 0;
    mm->def_flags  = 0;
    spin_init(&mm->lock);
    spin_set_debug(&mm->lock, "mm", mm);
    spin_init(&mm->vma_ref_lock);
    spin_set_debug(&mm->vma_ref_lock, "mm_vma_ref", mm);
    spin_init(&mm->pt_retire_lock);
    spin_set_debug(&mm->pt_retire_lock, "mm_pt_retire", mm);
    mutex_init(&mm->tlb_lock);
    mm->tlb_holds = NULL;
    mm->tlb_spares = NULL;
    mm->tlb_inline_count = 0;
    mm->active_cpus = 0;
    mm_arch_context_init(mm);
    refcount_set(&mm->refcount, 1);
    ktrace_mm("[MMDBG] mm=%p lock=%p\n", (void *)mm, (void *)&mm->lock);
    return mm;
}

int mm_dumpable(const mm_struct_t *mm)
{
    return mm ? __atomic_load_n(&mm->dumpable, __ATOMIC_ACQUIRE) : 0;
}

void mm_set_dumpable(mm_struct_t *mm, int value)
{
    if (mm) __atomic_store_n(&mm->dumpable, value, __ATOMIC_RELEASE);
}

mm_struct_t *mm_get(mm_struct_t *mm) {
    if (!mm || !refcount_inc_not_zero(&mm->refcount))
        return NULL;
    return mm;
}

#ifndef CONFIG_NOMMU
/* Address spaces with file or huge mappings enter this list. Publish a forked
 * child at the tail before dropping its parent's address-space lock. A
 * truncation that has already visited the parent then sees either the child
 * in the list or a clone of the parent's already cleared page tables. */
static spinlock_t mappings_lock = SPINLOCK_INIT;
static mm_struct_t *mappings_head, *mappings_tail;

void mm_mappings_track(mm_struct_t *mm)
{
    /* ELF loading uses a temporary mm with no reference count. Its VMAs
     * are transferred to a live address space at image publication. */
    if (mm->mappings_tracked || mm->defer_mapping_publication || !refcount_read(&mm->refcount))
        return;
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    mm->mappings_prev = mappings_tail;
    if (mappings_tail)
        mappings_tail->mappings_next = mm;
    else
        mappings_head = mm;
    mappings_tail = mm;
    mm->mappings_tracked = true;
    spin_unlock_irqrestore(&mappings_lock, flags);
}

void mm_track_huge_mapping(mm_struct_t *mm)
{
    /* Once set, splits and unmaps need no bookkeeping. The report reads
     * current PMD leaves and can therefore distinguish split mappings. */
    __atomic_store_n(&mm->had_huge_mapping, true, __ATOMIC_RELEASE);
    mm_mappings_track(mm);
}

void mm_file_maps_adopt(mm_struct_t *mm)
{
    for (mm_seg_t *vma = mm->mmap; vma; vma = vma->next) {
        if ((vma->vm_flags & VM_FILE) && vma->file_vnode) {
            mm_mappings_track(mm);
            return;
        }
    }
}

static void mm_mappings_untrack(mm_struct_t *mm)
{
    if (!mm->mappings_tracked)
        return;
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    if (mm->mappings_prev)
        mm->mappings_prev->mappings_next = mm->mappings_next;
    else
        mappings_head = mm->mappings_next;
    if (mm->mappings_next)
        mm->mappings_next->mappings_prev = mm->mappings_prev;
    else
        mappings_tail = mm->mappings_prev;
    spin_unlock_irqrestore(&mappings_lock, flags);
}

mm_struct_t *mm_mappings_next(mm_struct_t *previous, bool huge_only)
{
    uint64_t flags = spin_lock_irqsave(&mappings_lock);
    mm_struct_t *mm = previous ? previous->mappings_next : mappings_head;
    while (mm && ((huge_only && !__atomic_load_n(&mm->had_huge_mapping, __ATOMIC_ACQUIRE)) ||
                  !mm_get(mm)))
        mm = mm->mappings_next;
    spin_unlock_irqrestore(&mappings_lock, flags);
    return mm;
}

static void mm_file_zap_mappings(vnode_t *vn, uint64_t first_byte, uint64_t end_byte, bool remap)
{
    if (!__atomic_load_n(&vn->has_file_mappings, __ATOMIC_ACQUIRE))
        return;
    mm_struct_t *mm = mm_mappings_next(NULL, false);
    while (mm) {
        mm_file_zap_range(mm, vn, first_byte, end_byte, remap);
        mm_struct_t *next = mm_mappings_next(mm, false);
        mm_destroy(mm);
        mm = next;
    }
}

void mm_file_truncate(vnode_t *vn, uint64_t size)
{
    if (size <= UINT64_MAX - (PAGE_SIZE - 1))
        mm_file_zap_mappings(vn, ROUND_UP(size, PAGE_SIZE), UINT64_MAX, false);
}

/* The caller holds write_lock and has made file_resize_seq odd, so mappings
 * removed here cannot refault until the replacement contents are published. */
void mm_file_remap_range(vnode_t *vn, uint64_t start, uint64_t end)
{
    if (end > start)
        mm_file_zap_mappings(vn, ROUND_DOWN(start, PAGE_SIZE), ROUND_UP(end, PAGE_SIZE), true);
}
#endif

/* The final unpublished MM may leave ordinary anonymous and private-file
 * leaves for the terminal page-table walk. Shared-file dirty harvesting, native
 * VMOs, PFNMAP and SysV retain VMA-specific teardown. Shared anonymous VMOs
 * retain their canonical pages until the walk has discarded borrowed leaves. */
#if defined(ARCH_HAS_PGTABLE_OPS) && !defined(CONFIG_NOMMU)
static int mm_destroy_can_defer_leaf_release(const mm_seg_t *vma)
{
    const uint64_t excluded = VM_PFNMAP | VM_VMO | VM_SYSV_SHM;

    /* The retained VMA keeps canonical sparse-VMO frames alive through the
     * final TLB barrier and root walk, which skips borrowed MM_ST_VMO leaves. */
    if (vma && vma->vmo && vma->vmo->type == VMO_SHARED_ANON &&
        (vma->vm_flags & (VM_VMO | VM_ANON | VM_SHARED | VM_PFNMAP | VM_SYSV_SHM | VM_FILE)) ==
            (VM_VMO | VM_ANON | VM_SHARED) && !vma->vmar_owner)
        return 1;

    /* Ordinary shared-anonymous leaves own one frame reference per mapping,
     * just like private anonymous leaves. Keep those references until the
     * final TLB synchronization, then release them in the terminal PT walk.
     * Shared files still need free_vma_pages() to harvest dirty state. */
    if (vma && (vma->vm_flags & (VM_SHARED | VM_FILE)) ==
                   (VM_SHARED | VM_FILE))
        return 0;

    if (!vma || !(vma->vm_flags & (VM_ANON | VM_FILE)) ||
        (vma->vm_flags & excluded) || vma->vmo || vma->vmar_owner)
        return 0;
    if (vma->vm_flags & VM_FILE)
        return vma->file_vnode != NULL;
    return !vma->file && !vma->file_vnode;
}
#else
static int mm_destroy_can_defer_leaf_release(const mm_seg_t *vma)
{
    (void)vma;
    return 0;
}
#endif

static void mm_destroy_impl(mm_struct_t *mm) {
    if (!mm) return;
    if (!refcount_dec_and_test(&mm->refcount)) return;
#ifndef CONFIG_NOMMU
    mm_mappings_untrack(mm);
#endif

    /* No task owns the final mm reference, but remote CPUs can still retain
     * translations from an earlier timeslice.  Clear those before the direct
     * free_vma_pages() drops ordinary leaf references. */
    mm_tlb_invalidate_begin(mm);
    /* The final mm cannot be entered again. Flush stale translations before
     * free_vma_pages() or deferred VMA release can return backing storage. */
    if (!mm->arch_asid)
        arch_tlb_flush();

    /* Reap Linux AIO contexts owned by this address space before the VMA
     * list and page table are torn down. */
    aio_context_reap_mm(mm);

    /* Publish any VMA whose teardown was deferred, then walk the list and drop
     * each VMA's own pages.  free_vma_pages() lives in mm/vma.c; the split
     * keeps the cold teardown path out of the hot map/unmap code. */
    mm_vma_flush_deferred(mm);
    /* The segment index holds OWNED references.  Drop them before the VMA
     * walk below, because vma_put() -> vma_release() -> mm_seg_put() ends the
     * last other reference to each segment; doing it in the other order would
     * put segments the index is still pointing at. */
    mm_seg_index_clear(mm);
    mm_seg_t *vma = mm->mmap;
    while (vma) {
#if PTE_D == 0 && !defined(CONFIG_NOMMU)
        /* ARM32 cannot report hardware dirty state. Before final teardown
         * removes the last evidence of a writable shared-file mapping, mark
         * its resident cache pages dirty conservatively. */
        if ((vma->vm_flags & (VM_FILE | VM_SHARED | VM_WRITE)) ==
                (VM_FILE | VM_SHARED | VM_WRITE) && vma->file_vnode &&
            mm->pgdir) {
            for (vaddr_t va = vma->start; va < vma->end; ) {
                int level = 0;
                vaddr_t base = va;
                size_t size = PAGE_SIZE;
                pte_t *pte = pt_lookup_leaf(mm->pgdir, va, &level,
                                           &base, &size);
                vaddr_t next = size && base + size > va
                                 ? base + size : va + PAGE_SIZE;
                if (pte && (*pte & PTE_V) && arch_pte_is_leaf(*pte) &&
                    (*pte & PTE_W)) {
                    vaddr_t start = base > vma->start ? base : vma->start;
                    uint64_t leaf_end = (uint64_t)base + size;
                    vaddr_t end = leaf_end < vma->end
                                    ? (vaddr_t)leaf_end : vma->end;
                    uint64_t index = (vma->backing_offset +
                                      start - vma->start) / PAGE_SIZE;
                    for (vaddr_t page_va = start; page_va < end;
                         page_va += PAGE_SIZE, index++) {
                        page_cache_page_t *cached = page_cache_get(
                            vma->file_vnode, index, 0);
                        if (cached) {
                            page_cache_mark_dirty(cached);
                            page_cache_put(cached);
                        }
                    }
                }
                va = next > va ? next : va + PAGE_SIZE;
            }
        }
#endif
        /* The final mm is unpublished and has no next executor. Eligible
         * leaves keep their references until the post-shootdown page-table
         * walk drops each resident/swap leaf exactly once. */
        if (!mm_destroy_can_defer_leaf_release(vma)) {
            free_vma_pages(mm, vma);
        }
        /* mm_tlb_invalidate_finish() also drains deferred VMA releases. Keep
         * the whole interval list alive across it: a terminal private-file
         * cache lookup may have to walk past anonymous neighbours. */
        vma_get(vma);
        mm_seg_t *next = vma->next;
        vma_put(mm, vma);
        vma = next;
    }

    /* free_vma_pages() retired the now-empty page-table pages through
     * mm_pt_retire_table(); reclaim them before the page table itself goes
     * away.  The final mm cannot be entered again, so pt_readers is zero here
     * and the drain completes on its first pass. */
    mm_pt_retire_drain(mm);

#ifdef CONFIG_NOMMU
    for (int i = 0; i < mm->num_nommu_allocs; i++) {
        if (mm->nommu_allocs[i]) {
            kfree(mm->nommu_allocs[i]);
            mm->nommu_allocs[i] = NULL;
        }
    }
    mm->num_nommu_allocs = 0;
#endif

    /* Drain any huge-page demotion holds before page-table frames are freed. */
    mm_tlb_invalidate_finish(mm);
    if (mm->pgdir) {
        pt_destroy_user_mm(mm);
        mm->pgdir = NULL;
    }
    vma = mm->mmap;
    while (vma) {
        mm_seg_t *next = vma->next;
        vma_put(mm, vma);
        vma = next;
    }
    /* PT metadata can drop the last VMA segment references while the tree is
     * destroyed. Their deferred releases run only after the root is gone, and
     * callbacks must not observe its stale address. Also drain any deferred
     * releases queued during the retire drain when there was no root left. */
    mm_vma_flush_deferred(mm);
#ifdef CONFIG_X86_64
    x86_64_ldt_destroy_mm(mm);
#endif
    arch_mm_context_release(mm->arch_asid);
    kfree(mm);
}

void mm_destroy(mm_struct_t *mm) {
    a20_perf_token_t timing = a20_perf_begin();
    uint32_t perf_timed = timing.generation != 0;
    mm_destroy_impl(mm);
    if (perf_timed)
        a20_perf_finish(A20_PERF_MM_DESTROY_CALLS, A20_PERF_MM_DESTROY_TICKS, timing);
}

/* All VMAs have already been cloned (or deliberately omitted). Legacy brk
 * and stack bounds may overlap them: walk only uncovered intervals instead
 * of probing every inherited page again. parent->lock keeps the list stable.
 * The checked walker remains responsible for huge-leaf boundaries and any
 * overlap between the two legacy ranges themselves. */
static int mm_fork_clone_uncovered(mm_struct_t *child, mm_struct_t *parent,
                                   vaddr_t start, vaddr_t end)
{
    for (mm_seg_t *v = parent->mmap; v && start < end; v = v->next) {
        if (v->end <= start)
            continue;
        if (v->start >= end)
            break;
        if (start < v->start) {
            int r = mm_fork_clone_range(child, parent, start, v->start, 0);
            if (r < 0)
                return r;
        }
        start = v->end;
    }
    return start < end ? mm_fork_clone_range(child, parent, start, end, 0) : 0;
}

/* MM_FORK_COW_REGRESSION_GUARD:
 * parent->lock is held while the parent's page table is modified (the COW flags
 * are set), which keeps this out of a race with the parent's concurrent page
 * fault handling.  Regression scenario: a multithreaded parent, or a simulated
 * concurrent page fault, touches the same writable PTE at the same time as
 * mm_fork(); both parent and child must see the COW PTE, and the old page's
 * refcount may only drop after the last PTE is replaced.
 * The original code modified the parent's PTE without taking the lock, which
 * corrupts data in these cases:
 *   1. in a multithreaded program, another thread of the parent faults at the
 *      same time;
 *   2. under SMP, another CPU is handling a page fault in the parent. */
static mm_struct_t *mm_fork_impl(mm_struct_t *parent) {
    a20_perf_token_t timing = a20_perf_begin();
    uint32_t perf_timed = timing.generation != 0;
    uint64_t fork_impl_start = timing.ticks;
    uint64_t setup_ticks = 0;
    uint64_t clone_ticks = 0;
    if (!parent) return NULL;
    mm_struct_t *child = kcalloc(1, sizeof(mm_struct_t));
    if (!child) return NULL;
    pt_root_t *child_pgdir = pt_create();
    if (!child_pgdir) { kfree(child); return NULL; }
    pt_map_kernel(child_pgdir);
    uint32_t child_asid = arch_mm_context_alloc();

    mm_seg_t *vma_pool = NULL;
    size_t vma_capacity = 0;
    uint64_t parent_flags = 0;
    for (;;) {
        mm_tlb_invalidate_begin(parent);
        parent_flags = spin_lock_irqsave(&parent->lock);
        size_t needed = 0;
        for (mm_seg_t *pv = parent->mmap; pv; pv = pv->next) {
            if (!(pv->vm_flags & VM_DONTFORK))
                needed++;
        }
        spin_unlock_irqrestore(&parent->lock, parent_flags);

        while (vma_capacity < needed) {
            /* Staging only: every slot is overwritten by the struct copy
             * below before it is linked, so this one does not need the
             * constructor's bookkeeping -- but it does need the same
             * allocator, or a pooled record would be a different size class
             * from the ones mm_seg_new() hands out. */
            mm_seg_t *node = kcalloc(1, sizeof(mm_seg_t));
            if (!node) {
                while (vma_pool) {
                    node = vma_pool->next;
                    kfree(vma_pool);
                    vma_pool = node;
                }
                mm_tlb_invalidate_finish(parent);
                arch_mm_context_release(child_asid);
                pt_destroy_user(child_pgdir);
                kfree(child);
                return NULL;
            }
            refcount_set(&node->refcount, 1);
            node->next = vma_pool;
            vma_pool = node;
            vma_capacity++;
        }

        parent_flags = spin_lock_irqsave(&parent->lock);
        needed = 0;
        for (mm_seg_t *pv = parent->mmap; pv; pv = pv->next) {
            if (!(pv->vm_flags & VM_DONTFORK))
                needed++;
        }
        if (needed <= vma_capacity)
            break;
        spin_unlock_irqrestore(&parent->lock, parent_flags);
        mm_tlb_invalidate_finish(parent);
    }

    *child = *parent;
    /* The copied index points at the parent's mapping records, and this is a
     * use-after-free rather than a stale-pointer question: `*child = *parent`
     * copied an array of OWNED references, so without dropping it the child
     * would release references it never took -- freeing mappings the parent is
     * still using, from two addresses that both believe they own them.  The
     * child's own entries are rebuilt lazily on first use. */
    child->seg_index_state = 0;
    child->seg_index_count = 0;
    child->seg_index_hint = 0;
    /* The dynamic index buffer is owned by the parent. Do not let the child
     * clear/free the shallow-copied pointer or treat its entries as owned. */
    child->seg_index_large = NULL;
    child->seg_index_capacity = 0;
    memset(child->seg_index, 0, sizeof(child->seg_index));
    spin_init(&child->lock);
    spin_set_debug(&child->lock, "mm", child);
    spin_init(&child->vma_ref_lock);
    spin_set_debug(&child->vma_ref_lock, "mm_vma_ref", child);
    mutex_init(&child->tlb_lock);
    /*
     * MM_FORK_DEFERRED_STATE_REGRESSION_GUARD:
     *
     * parent->deferred_vma is transient writer state, not address-space
     * contents.  A concurrent mmap writer can have detached VMAs queued here
     * after dropping parent->lock but before its TLB transaction flushes them.
     * Copying that queue into the child leaves a stale pointer after the
     * parent frees it.  If the slab object is then reused by the child's exec
     * image, destroying the pre-exec child mm frees a live VMA from the new
     * image and corrupts its mmap list.
     *
     * The child owns freshly cloned VMAs below, so it must start with no
     * deferred release work, just as it starts with no inherited TLB holds.
     */
    child->deferred_vma = NULL;
    child->tlb_holds = NULL;
    child->tlb_spares = NULL;
    child->tlb_inline_count = 0;
    child->active_cpus = 0;
#ifdef CONFIG_X86_64
    child->arch_ldt = NULL;
#endif
    child->tlb_pending = 0;
    child->tlb_start = 0;
    child->tlb_end = 0;
    child->pt_retire = NULL;
    spin_init(&child->pt_retire_lock);
    spin_set_debug(&child->pt_retire_lock, "mm_pt_retire", child);
    __atomic_store_n(&child->pt_readers, 0, __ATOMIC_RELAXED);
    mm_arch_context_set(child, child_asid);
    refcount_set(&child->refcount, 1);
    mm_rss_set(child, 0);
    child->total_vm = 0;
    child->locked_vm = 0;
    child->def_flags = 0;
    child->mmap = NULL;
#ifndef CONFIG_NOMMU
    child->mappings_tracked = false;
    child->had_huge_mapping = false;
    child->defer_mapping_publication = true;
    child->mappings_prev = child->mappings_next = NULL;
#endif

    child->pgdir = child_pgdir;

    // Copy every VMA
    mm_seg_t **tail = &child->mmap;
    mm_seg_t *prev = NULL;
    for (mm_seg_t *pv = parent->mmap; pv; pv = pv->next) {
        if (pv->vm_flags & VM_DONTFORK)
            continue;
        mm_seg_t *cv = vma_pool;
        vma_pool = vma_pool->next;
        vma_capacity--;
        *cv = *pv;
        refcount_set(&cv->refcount, 1);
        cv->vm_flags &= ~VM_LOCKED;
        if (vma_ref_fork(cv) < 0) {
            vma_release_file(cv);
            kfree(cv);
            goto fail_locked;
        }
        cv->prev = prev;
        cv->next = NULL;
        *tail = cv;
        tail = &cv->next;
        prev = cv;
        child->total_vm += (cv->end - cv->start) / PAGE_SIZE;
    }

    if (perf_timed)
        setup_ticks = timer_get_ticks() - fork_impl_start;
    uint64_t clone_start = perf_timed ? timer_get_ticks() : 0;

    /* parent->lock covers both the VMA snapshot and the page-table clone. */
    for (mm_seg_t *pv = parent->mmap; pv; pv = pv->next) {
        if (pv->vm_flags & (VM_DONTFORK | VM_WIPEONFORK))
            continue;
        if (pv->vm_flags & VM_VMO) {
            /* Shared-anonymous bulk data is recoverable through the retained
             * canonical object. Keep small/hot and executable mappings eager;
             * shared VMAs cannot carry a userfaultfd MISSING registration. */
            if (pv->vmo && pv->vmo->type == VMO_SHARED_ANON &&
                pv->end - pv->start >= 1024 * 1024 && !(pv->vm_flags & VM_EXEC) &&
                !arch_fork_requires_private_copy())
                continue;
            /* VMO mappings share canonical frames across fork: the child's
             * struct-copied VMA already holds a VMO reference (vma_ref_fork).
             * Clone already-present frames as shared and leave the rest to
             * lazy faults on the same canonical VMO pages. */
            if (mm_fork_clone_present_range_vma(child, parent, pv, 1) < 0) {
                goto fail_locked;
            }
            continue;
        }
        if (pv->vm_flags & VM_SHARED) {
            /* File-backed shared mappings are left populated on demand; fault
             * under parent->lock would perform blocking file I/O. Anonymous
             * shared mappings still need backing pages before COW logic runs. */
            if (!(pv->vm_flags & VM_FILE) &&
                mm_populate_shared_range(parent, pv) < 0) {
                goto fail_locked;
            }
        }
        if (mm_fork_clone_present_range_vma(
                child, parent, pv, (pv->vm_flags & VM_SHARED) != 0) < 0) {
            goto fail_locked;
        }
    }

    if (parent->start_brk < parent->brk) {
        if (mm_fork_clone_uncovered(child, parent, parent->start_brk,
                                parent->brk) < 0) {
            goto fail_locked;
        }
    }

    if (parent->stack_bottom && parent->stack_top) {
        if (mm_fork_clone_uncovered(child, parent, parent->stack_bottom,
                                parent->stack_top) < 0) {
            goto fail_locked;
        }
    }

    /* vDSO/vvar VMAs are VM_DONTFORK (skipped by the clone loops above);
     * re-map the global frames explicitly so the child's AT_SYSINFO_EHDR
     * stays valid (mm/vdso.h). */
    if (parent->has_vdso) {
        if (vdso_fork_map(child) < 0)
            goto fail_locked;
    }
    if (perf_timed)
        clone_ticks = timer_get_ticks() - clone_start;
#ifndef CONFIG_NOMMU
    child->defer_mapping_publication = false;
    if (parent->mappings_tracked || child->had_huge_mapping)
        mm_mappings_track(child);
#endif
    spin_unlock_irqrestore(&parent->lock, parent_flags);
    uint64_t finish_start = perf_timed ? timer_get_ticks() : 0;

    while (vma_pool) {
        mm_seg_t *next = vma_pool->next;
        kfree(vma_pool);
        vma_pool = next;
    }

    mm_tlb_invalidate_finish(parent);
#ifdef CONFIG_X86_64
    if (x86_64_ldt_clone_mm(child, parent) < 0) {
        mm_destroy(child);
        return NULL;
    }
#endif
    if (perf_timed) {
        a20_perf_add_epoch(A20_PERF_MM_FORK_SETUP_TICKS, setup_ticks, timing.generation);
        a20_perf_add_epoch(A20_PERF_MM_FORK_CLONE_TICKS, clone_ticks, timing.generation);
        a20_perf_add_epoch(A20_PERF_MM_FORK_FINISH_TICKS,
                     timer_get_ticks() - finish_start, timing.generation);
    }
    return child;
fail_locked:
    spin_unlock_irqrestore(&parent->lock, parent_flags);
    mm_tlb_invalidate_finish(parent);
    while (vma_pool) {
        mm_seg_t *next = vma_pool->next;
        kfree(vma_pool);
        vma_pool = next;
    }
    mm_destroy(child);
    return NULL;
}

mm_struct_t *mm_fork(mm_struct_t *parent)
{
    a20_perf_token_t timing = a20_perf_begin();
    uint32_t perf_timed = timing.generation != 0;
    if (mm_shared_write_enter_wait() < 0) {
        if (perf_timed)
            a20_perf_finish(A20_PERF_MM_FORK_CALLS, A20_PERF_MM_FORK_TICKS, timing);
        return NULL;
    }
    mm_struct_t *child = mm_fork_impl(parent);
    mm_shared_write_leave();
    if (perf_timed)
        a20_perf_finish(A20_PERF_MM_FORK_CALLS, A20_PERF_MM_FORK_TICKS, timing);
    return child;
}

#ifdef CONFIG_NOMMU
void mm_track_nommu_alloc(mm_struct_t *mm, void *ptr, size_t size, uint8_t type) {
    if (!mm || !ptr) return;
    if (mm->num_nommu_allocs < NOMMU_ALLOC_MAX) {
        mm->nommu_allocs[mm->num_nommu_allocs] = ptr;
        mm->nommu_alloc_sizes[mm->num_nommu_allocs] = size;
        mm->nommu_alloc_types[mm->num_nommu_allocs] = type;
        mm->num_nommu_allocs++;
    } else {
        printf("[NOMMU] WARNING: mm->nommu_allocs is full, leaking memory!\n");
    }
}
void mm_untrack_nommu_alloc(mm_struct_t *mm, void *ptr) {
    if (!mm || !ptr) return;
    for (int i = 0; i < mm->num_nommu_allocs; i++) {
        if (mm->nommu_allocs[i] == ptr) {
            mm->nommu_allocs[i] = mm->nommu_allocs[--mm->num_nommu_allocs];
            mm->nommu_alloc_sizes[i] = mm->nommu_alloc_sizes[mm->num_nommu_allocs];
            mm->nommu_alloc_types[i] = mm->nommu_alloc_types[mm->num_nommu_allocs];
            kfree(ptr);
            return;
        }
    }
}
#endif
