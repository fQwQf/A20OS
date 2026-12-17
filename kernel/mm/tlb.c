/*
 * A20OS core MM — address-space context and TLB shootdown.
 *
 * Scope: the CPU-side half of an address space.  mm_arch_context_init() binds
 * an mm to this CPU, mm_context_enter/leave() switch it, and the
 * mm_tlb_* family implements shootdown plus the hold counters that keep a page
 * frame alive across a remote CPU that may still have it translated.
 *
 * MM_TLB_HOLD_FRAME vs MM_TLB_HOLD_PAGE: a frame hold pins one physical page
 * for a range of virtual addresses that share it (huge pages and the
 * demote-then-free path); a page hold pins a page-cache page whose frame may
 * be released and reallocated while translations linger.  They take different
 * paths in mm_tlb_queue_hold() and must not be conflated.
 */
#include "mm/vm.h"
#include "mm/vm_internal.h"
#include "mm/mm.h"
#include "mm/frame.h"
#include "mm/pt.h"
#include "mm/slab.h"
#include "fs/page_cache.h"
#include "core/string.h"
#include "core/panic.h"
#include "core/perf.h"
#include "core/smp.h"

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
    hold->next = mm->tlb_holds;
    mm->tlb_holds = hold;
    return 0;
}

void mm_arch_context_set(mm_struct_t *mm, uint32_t asid)
{
    if (!mm)
        return;
    mm->arch_asid = asid;
    mm->tlb_generation = 0;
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
        __atomic_store_n(&mm->tlb_inflight, 1, __ATOMIC_RELEASE);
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
    if (mm->tlb_bypass_active) {
        if (!mm->tlb_bypass_end || addr < mm->tlb_bypass_start)
            mm->tlb_bypass_start = addr;
        if (end > mm->tlb_bypass_end)
            mm->tlb_bypass_end = end;
        return;
    }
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

void mm_tlb_invalidate_range(mm_struct_t *mm, vaddr_t addr, size_t size)
{
    if (!mm || !size)
        return;
    vaddr_t end = addr + size;
    if (end < addr)
        end = ~(vaddr_t)0;
    mm_tlb_invalidate_begin(mm);
    mm->tlb_start = addr;
    mm->tlb_end = end;
    mm->tlb_pending = 1;
    mm_tlb_invalidate_finish(mm);
}

void mm_context_enter(mm_struct_t *mm, unsigned cpu)
{
    if (!mm || cpu >= 32)
        return;
    __atomic_fetch_or(&mm->active_cpus, 1U << cpu, __ATOMIC_ACQ_REL);
    /* The active bit must be globally visible before the architecture can
     * install this mm's page-table token. */
    arch_mb();
    if (cpu < CONFIG_NR_CPUS) {
        unsigned flushes = 0;
        for (;;) {
            uint64_t generation = __atomic_load_n(&mm->tlb_generation, __ATOMIC_ACQUIRE);
            uint64_t seen = __atomic_load_n(&mm->tlb_cpu_generation[cpu], __ATOMIC_ACQUIRE);
            if (seen == generation)
                break;
            flushes++;
            arch_tlb_flush_asid_local(mm->arch_asid);
            __atomic_store_n(&mm->tlb_cpu_generation[cpu], generation, __ATOMIC_RELEASE);
            arch_mb();
            if (__atomic_load_n(&mm->tlb_generation, __ATOMIC_ACQUIRE) == generation)
                break;
        }
        a20_perf_count(A20_PERF_MM_CONTEXT_ENTERS);
        if (flushes) {
            a20_perf_count(A20_PERF_MM_TLB_CONVERGE_WAITS);
            a20_perf_add(A20_PERF_MM_TLB_CONVERGE_FLUSHES, flushes);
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
        page_cache_pin(page);
    } else {
        kfree(hold);
        return -EINVAL;
    }

    hold->next = mm->tlb_holds;
    mm->tlb_holds = hold;
    return 0;
}

int mm_tlb_hold_frame(mm_struct_t *mm, pfn_t pfn)
{
    if (!mm || !pfn_valid(pfn))
        return -EINVAL;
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
    pte_t *table = mm_pt_leaf_table(mm->pgdir, va);
    if (!table || mm_pt_meta_level(mm_pt_meta(table)) != 0 ||
        !(table[arch_pt_vpn(va, 0)] & PTE_V))
        return 0;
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
                            ? ARCH_PT_ROOT_ORDER : 0;
            pfa_free(hold->frame, order);
            hold->frame = PFN_NONE;
        } else if (hold->kind == MM_TLB_HOLD_FRAME_RUN) {
            mm_tlb_frame_run_t *run = (mm_tlb_frame_run_t *)hold;
            frame_put_many(run->frames, hold->nr_frames);
        } else if (hold->kind == MM_TLB_HOLD_FRAME || hold->kind == MM_TLB_HOLD_FRAMES) {
            int grouped = hold->kind == MM_TLB_HOLD_FRAMES;
            size_t n = grouped ? hold->nr_frames : 1;
            const pfn_t *frames = grouped ? hold->frames : &hold->frame;
            if (frame_count + n > ARRAY_SIZE(frame_chunk)) {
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

static void mm_tlb_flush_local_span(mm_struct_t *mm, uint64_t start,
                                    uint64_t size)
{
    if (size > 0 && size <= 32UL * PAGE_SIZE) {
        vaddr_t va = start & ~(vaddr_t)(PAGE_SIZE - 1);
        vaddr_t raw_end = start + size;
        vaddr_t end = (raw_end < start) ? ~(vaddr_t)0
                                        : ROUND_UP(raw_end, PAGE_SIZE);
        if (end > va) {
            for (; va < end; va += PAGE_SIZE)
                arch_tlb_flush_page_local(va);
            return;
        }
    }
    arch_tlb_flush_asid_local(mm->arch_asid);
}

static void mm_tlb_publish_generation(mm_struct_t *mm, uint32_t flushed,
                                      uint64_t generation)
{
    for (unsigned cpu = 0; cpu < CONFIG_NR_CPUS && cpu < 32; cpu++) {
        if (!(flushed & (1U << cpu)))
            continue;
        uint64_t seen = __atomic_load_n(&mm->tlb_cpu_generation[cpu],
                                        __ATOMIC_ACQUIRE);
        while (seen < generation &&
               !__atomic_compare_exchange_n(&mm->tlb_cpu_generation[cpu],
                                            &seen, generation, 0,
                                            __ATOMIC_RELEASE,
                                            __ATOMIC_ACQUIRE))
            ;
    }
}

static uint32_t mm_tlb_shootdown_remote(mm_struct_t *mm, uint32_t targets,
                                        uint64_t start, uint64_t size,
                                        const char *panic_msg)
{
    if (!targets)
        return 0;
    a20_perf_add(A20_PERF_MM_TLB_REMOTE_CPUS, (uint64_t)__builtin_popcount(targets));
    if (smp_remote_tlb_flush_asid(targets, start, size, mm->arch_asid) < 0)
        panic("%s", panic_msg);
    return targets;
}

static int mm_tlb_execute_shootdown(mm_struct_t *mm)
{
    if (!mm->tlb_pending)
        return 0;

    preempt_disable();
    int transaction_flushed = 0;
    uint32_t flushed_cpus = 0;
    uint64_t generation = __atomic_add_fetch(&mm->tlb_generation, 1, __ATOMIC_RELEASE);
    if (smp_remote_tlb_flush_supported()) {
        arch_mb();
        uint32_t targets = __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE) &
                           smp_online_cpu_mask();
        unsigned current = cpu_current_id();
        uint64_t start = mm->tlb_start;
        uint64_t size = mm->tlb_end - mm->tlb_start;
        if (current < 32 && (targets & (1U << current))) {
            mm_tlb_flush_local_span(mm, start, size);
            transaction_flushed = 1;
            flushed_cpus |= 1U << current;
            targets &= ~(1U << current);
        }
        if (targets) {
            transaction_flushed = 1;
            flushed_cpus |= mm_tlb_shootdown_remote(
                mm, targets, start, size, "mm: targeted remote TLB flush failed");
        }
    } else {
        arch_tlb_flush();
        transaction_flushed = 1;
        flushed_cpus = smp_online_cpu_mask();
    }

    mm_tlb_publish_generation(mm, flushed_cpus, generation);
    preempt_enable();
    return transaction_flushed;
}

static void mm_tlb_wait_pt_readers(mm_struct_t *mm, mm_tlb_hold_t **hold)
{
    while (__atomic_load_n(&mm->pt_readers, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&mm->tlb_holds, __ATOMIC_ACQUIRE)) {
            uint64_t spin_flags = spin_lock_irqsave(&mm->lock);
            mm_tlb_hold_t *again = mm->tlb_holds;
            mm->tlb_holds = NULL;
            spin_unlock_irqrestore(&mm->lock, spin_flags);
            for (mm_tlb_hold_t *t = again; t; ) {
                mm_tlb_hold_t *n = t->next;
                t->next = *hold;
                *hold = t;
                t = n;
            }
        }
        arch_cpu_relax();
    }
}

static void mm_tlb_drain_resources(mm_struct_t *mm, int lock_and_wait)
{
    pfn_t inline_frames[MM_TLB_INLINE_FRAMES];
    uint8_t inline_count = 0;
    mm_tlb_hold_t *hold = NULL;
    mm_tlb_hold_t *spares = NULL;

    /* Only the transaction owner (holding mm->tlb_lock) or exclusive final
     * teardown populates tlb_holds, tlb_spares, and tlb_inline_count. */
    if (__atomic_load_n(&mm->tlb_holds, __ATOMIC_ACQUIRE) ||
        mm->tlb_spares || mm->tlb_inline_count) {
        uint64_t flags = lock_and_wait ? spin_lock_irqsave(&mm->lock) : 0;
        hold = mm->tlb_holds;
        spares = mm->tlb_spares;
        inline_count = mm->tlb_inline_count;
        if (inline_count > MM_TLB_INLINE_FRAMES)
            inline_count = MM_TLB_INLINE_FRAMES;
        for (uint8_t i = 0; i < inline_count; i++)
            inline_frames[i] = mm->tlb_inline_frames[i];
        mm->tlb_inline_count = 0;
        mm->tlb_holds = NULL;
        mm->tlb_spares = NULL;
        if (lock_and_wait)
            spin_unlock_irqrestore(&mm->lock, flags);
    }

    if (lock_and_wait &&
        (hold || inline_count ||
         __atomic_load_n(&mm->pt_retire, __ATOMIC_ACQUIRE)))
        mm_tlb_wait_pt_readers(mm, &hold);

    if (inline_count)
        frame_put_many(inline_frames, inline_count);
    mm_tlb_release_holds(hold);
    mm_pt_retire_drain(mm);

    while (spares) {
        mm_tlb_hold_t *next = spares->next;
        kfree(spares);
        spares = next;
    }

    mm_vma_flush_deferred(mm);
    mm->tlb_pending = 0;
}

void mm_tlb_drain_unpublished(mm_struct_t *mm)
{
    if (mm)
        mm_tlb_drain_resources(mm, 0);
}

void mm_tlb_invalidate_finish(mm_struct_t *mm)
{
    if (!mm)
        return;

    if (mm_tlb_execute_shootdown(mm))
        a20_perf_count(A20_PERF_MM_TLB_TRANSACTION_FLUSHES);

    mm_tlb_drain_resources(mm, 1);
    __atomic_store_n(&mm->tlb_inflight, 0, __ATOMIC_RELEASE);
    mutex_unlock(&mm->tlb_lock);
}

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
        targets &= ~(1U << current);
        flushed |= 1U << current;
    }

    if (targets) {
        if (smp_remote_tlb_flush_supported())
            flushed |= mm_tlb_shootdown_remote(
                mm, targets, addr, PAGE_SIZE, "mm: targeted COW TLB shootdown failed");
        else {
            arch_tlb_flush();
            flushed = smp_online_cpu_mask();
        }
    }

    mm_tlb_publish_generation(mm, flushed, generation);
    preempt_enable();
}
