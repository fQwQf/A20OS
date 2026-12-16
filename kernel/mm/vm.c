/*
 * A20OS core MM — address-space lifecycle, huge-page demotion, and fork.
 *
 * The raw page-table walk lives in mm/mm.c, the VMA list in mm/vma.c, ASID and
 * TLB shootdown machinery in mm/tlb.c, and map/unmap/protect in mm/mmap.c,
 * mm/munmap.c, and mm/mprotect.c.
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
    mm_struct_t *mm = kmalloc(sizeof(mm_struct_t));
    if (!mm) return NULL;
    /* Zero everything except the 8 KiB embedded seg_index[] buffer, whose
     * slots are only ever read below seg_index_count (0 here). */
    size_t seg_off = __builtin_offsetof(mm_struct_t, seg_index);
    size_t after_off = seg_off + sizeof(mm->seg_index);
    memset(mm, 0, seg_off);
    memset((char *)mm + after_off, 0, sizeof(*mm) - after_off);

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
    uint8_t uc_flags = 0;
    bool tracked = false;
    for (mm_seg_t *vma = mm->mmap; vma; vma = vma->next) {
        uc_flags |= mm_vma_usercopy_bits(vma->vm_flags);
        if (!tracked && (vma->vm_flags & VM_FILE) && vma->file_vnode) {
            mm_mappings_track(mm);
            tracked = true;
        }
    }
    if (uc_flags)
        __atomic_store_n(&mm->usercopy_flags,
                         (uint8_t)(mm->usercopy_flags | uc_flags),
                         __ATOMIC_RELEASE);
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

#if PTE_D == 0 && !defined(CONFIG_NOMMU)
static void mm_destroy_mark_shared_dirty(mm_struct_t *mm, mm_seg_t *vma)
{
    if ((vma->vm_flags & (VM_FILE | VM_SHARED | VM_WRITE)) !=
            (VM_FILE | VM_SHARED | VM_WRITE) ||
        !vma->file_vnode || !mm->pgdir)
        return;
    for (vaddr_t va = vma->start; va < vma->end; ) {
        int level = 0;
        vaddr_t base = va;
        size_t size = PAGE_SIZE;
        pte_t *pte = pt_lookup_leaf(mm->pgdir, va, &level, &base, &size);
        vaddr_t next = size && base + size > va ? base + size : va + PAGE_SIZE;
        if (pte && (*pte & PTE_V) && arch_pte_is_leaf(*pte) && (*pte & PTE_W)) {
            vaddr_t start = base > vma->start ? base : vma->start;
            uint64_t leaf_end = (uint64_t)base + size;
            vaddr_t end = leaf_end < vma->end ? (vaddr_t)leaf_end : vma->end;
            uint64_t index = (vma->backing_offset + start - vma->start) / PAGE_SIZE;
            for (vaddr_t page_va = start; page_va < end;
                 page_va += PAGE_SIZE, index++) {
                page_cache_page_t *cached = page_cache_get(vma->file_vnode, index, 0);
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

static void mm_destroy_impl(mm_struct_t *mm) {
    if (!mm) return;
    if (!refcount_dec_and_test(&mm->refcount)) return;
#ifndef CONFIG_NOMMU
    mm_mappings_untrack(mm);
#endif
    uint32_t active = __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE);
    int need_tlb = (active != 0) ||
                   __atomic_load_n(&mm->pt_readers, __ATOMIC_ACQUIRE) != 0;
    if (need_tlb)
        mm_tlb_invalidate_begin(mm);
    if (!mm->arch_asid && active)
        arch_tlb_flush();
    aio_context_reap_mm(mm);
    mm_vma_flush_deferred(mm);
    mm_seg_index_clear(mm);
    for (mm_seg_t *vma = mm->mmap; vma; vma = vma->next) {
#if PTE_D == 0 && !defined(CONFIG_NOMMU)
        mm_destroy_mark_shared_dirty(mm, vma);
#endif
        if (!mm_destroy_can_defer_leaf_release(vma))
            free_vma_pages(mm, vma);
    }
    mm_pt_retire_drain(mm);
#ifdef CONFIG_NOMMU
    for (int i = 0; i < mm->num_nommu_allocs; i++) {
        kfree(mm->nommu_allocs[i]);
        mm->nommu_allocs[i] = NULL;
    }
    mm->num_nommu_allocs = 0;
#endif
    if (need_tlb)
        mm_tlb_invalidate_finish(mm);
    else
        mm_tlb_drain_unpublished(mm);
    if (mm->pgdir) {
        pt_destroy_user_mm(mm);
        mm->pgdir = NULL;
    }
    for (mm_seg_t *vma = mm->mmap; vma; ) {
        mm_seg_t *next = vma->next;
        vma_put(mm, vma);
        vma = next;
    }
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
static void mm_fork_free_vma_pool(mm_seg_t *pool)
{
    while (pool) {
        mm_seg_t *next = pool->next;
        kfree(pool);
        pool = next;
    }
}

static size_t mm_fork_count_vmas_locked(const mm_struct_t *parent)
{
    size_t needed = 0;
    for (mm_seg_t *pv = parent->mmap; pv; pv = pv->next) {
        if (!(pv->vm_flags & VM_DONTFORK))
            needed++;
    }
    return needed;
}

static int mm_fork_lock_and_prepare_pool(mm_struct_t *parent,
                                         mm_seg_t **pool_out,
                                         size_t *cap_out,
                                         uint64_t *flags_out)
{
    mm_seg_t *vma_pool = NULL;
    size_t vma_capacity = 0;
    uint64_t parent_flags = 0;
    for (;;) {
        mm_tlb_invalidate_begin(parent);
        parent_flags = spin_lock_irqsave(&parent->lock);
        size_t needed = mm_fork_count_vmas_locked(parent);
        spin_unlock_irqrestore(&parent->lock, parent_flags);

        while (vma_capacity < needed) {
            /* Staging only: every slot is overwritten by `*cv = *pv` below
             * before it is linked, so kmalloc skips redundant zeroing while
             * keeping the exact same size class as mm_seg_new(). */
            mm_seg_t *node = kmalloc(sizeof(mm_seg_t));
            if (!node) {
                mm_fork_free_vma_pool(vma_pool);
                mm_tlb_invalidate_finish(parent);
                return -ENOMEM;
            }
            node->next = vma_pool;
            vma_pool = node;
            vma_capacity++;
        }

        parent_flags = spin_lock_irqsave(&parent->lock);
        if (mm_fork_count_vmas_locked(parent) <= vma_capacity)
            break;
        spin_unlock_irqrestore(&parent->lock, parent_flags);
        mm_tlb_invalidate_finish(parent);
    }
    *pool_out = vma_pool;
    *cap_out = vma_capacity;
    *flags_out = parent_flags;
    return 0;
}

static void mm_fork_init_child_locked(mm_struct_t *child,
                                      const mm_struct_t *parent,
                                      pt_root_t *child_pgdir,
                                      uint32_t child_asid)
{
    /* Copy everything except parent->seg_index[] (8 KiB of parent-owned
     * pointers); child's own index is populated inline as VMAs are cloned. */
    size_t seg_off = __builtin_offsetof(mm_struct_t, seg_index);
    size_t after_off = seg_off + sizeof(child->seg_index);
    memcpy(child, parent, seg_off);
    memcpy((char *)child + after_off, (const char *)parent + after_off,
           sizeof(*child) - after_off);

    child->seg_index_state = 0;
    child->seg_index_count = 0;
    child->seg_index_hint = 0;
    child->seg_index_large = NULL;
    child->seg_index_capacity = 0;
    memset(child->seg_index_region_hints, 0,
           sizeof(child->seg_index_region_hints));
    spin_init(&child->lock);
    spin_set_debug(&child->lock, "mm", child);
    spin_init(&child->vma_ref_lock);
    spin_set_debug(&child->vma_ref_lock, "mm_vma_ref", child);
    mutex_init(&child->tlb_lock);
    /*
     * MM_FORK_DEFERRED_STATE_REGRESSION_GUARD:
     *
     * parent->deferred_vma is transient writer state, not address-space
     * contents.  The child owns freshly cloned VMAs below, so it must start
     * with no deferred release work, just as it starts with no inherited TLB
     * holds.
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
    child->usercopy_flags = 0;
    child->tlb_inflight = 0;
    child->tlb_bypass_active = 0;
    child->tlb_start = 0;
    child->tlb_end = 0;
    child->tlb_bypass_start = 0;
    child->tlb_bypass_end = 0;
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
}

static int mm_fork_clone_vmas_locked(mm_struct_t *child, mm_struct_t *parent,
                                     mm_seg_t **vma_pool, size_t *vma_capacity)
{
    mm_seg_t **tail = &child->mmap;
    mm_seg_t *prev = NULL;
    int build_index = 1;
    for (mm_seg_t *pv = parent->mmap; pv; pv = pv->next) {
        if (pv->vm_flags & VM_DONTFORK)
            continue;
        mm_seg_t *cv = *vma_pool;
        *vma_pool = cv->next;
        (*vma_capacity)--;
        *cv = *pv;
        refcount_set(&cv->refcount, 1);
        cv->vm_flags &= ~VM_LOCKED;
        if (vma_ref_fork(cv) < 0) {
            vma_release_file(cv);
            kfree(cv);
            return -ENOMEM;
        }
        cv->prev = prev;
        cv->next = NULL;
        *tail = cv;
        tail = &cv->next;
        prev = cv;
        child->total_vm += (cv->end - cv->start) / PAGE_SIZE;
        mm_note_vma_flags(child, cv->vm_flags);
        if (build_index) {
            if (child->seg_index_count < MM_SEG_INDEX_CAPACITY) {
                child->seg_index[child->seg_index_count++] = mm_seg_get(cv);
            } else {
                mm_seg_index_clear(child);
                build_index = 0;
            }
        }
    }
    if (build_index)
        child->seg_index_state = MM_SEG_INDEX_VALID;
    return 0;
}

static int mm_fork_clone_mappings_locked(mm_struct_t *child,
                                         mm_struct_t *parent)
{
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
            if (mm_fork_clone_present_range_vma(child, parent, pv, 1) < 0)
                return -ENOMEM;
            continue;
        }
        if ((pv->vm_flags & (VM_SHARED | VM_FILE)) == VM_SHARED &&
            mm_populate_shared_range(parent, pv) < 0)
            return -ENOMEM;
        if (mm_fork_clone_present_range_vma(
                child, parent, pv, (pv->vm_flags & VM_SHARED) != 0) < 0)
            return -ENOMEM;
    }

    if (parent->start_brk < parent->brk &&
        mm_fork_clone_uncovered(child, parent, parent->start_brk,
                                parent->brk) < 0)
        return -ENOMEM;

    if (parent->stack_bottom && parent->stack_top &&
        mm_fork_clone_uncovered(child, parent, parent->stack_bottom,
                                parent->stack_top) < 0)
        return -ENOMEM;

    /* vDSO/vvar VMAs are VM_DONTFORK (skipped by the clone loops above);
     * re-map the global frames explicitly so the child's AT_SYSINFO_EHDR
     * stays valid (mm/vdso.h). */
    if (parent->has_vdso && vdso_fork_map(child) < 0)
        return -ENOMEM;
    return 0;
}

static mm_struct_t *mm_fork_impl(mm_struct_t *parent) {
    a20_perf_token_t timing = a20_perf_begin();
    uint32_t perf_timed = timing.generation != 0;
    uint64_t fork_impl_start = timing.ticks;
    uint64_t setup_ticks = 0;
    uint64_t clone_ticks = 0;
    if (!parent) return NULL;
    mm_struct_t *child = kmalloc(sizeof(mm_struct_t));
    if (!child) return NULL;
    pt_root_t *child_pgdir = pt_create();
    if (!child_pgdir) { kfree(child); return NULL; }
    pt_map_kernel(child_pgdir);
    uint32_t child_asid = arch_mm_context_alloc();

    mm_seg_t *vma_pool = NULL;
    size_t vma_capacity = 0;
    uint64_t parent_flags = 0;
    if (mm_fork_lock_and_prepare_pool(parent, &vma_pool, &vma_capacity,
                                      &parent_flags) < 0) {
        arch_mm_context_release(child_asid);
        pt_destroy_user(child_pgdir);
        kfree(child);
        return NULL;
    }

    mm_fork_init_child_locked(child, parent, child_pgdir, child_asid);
    if (mm_fork_clone_vmas_locked(child, parent, &vma_pool, &vma_capacity) < 0)
        goto fail_locked;

    if (perf_timed)
        setup_ticks = timer_get_ticks() - fork_impl_start;
    uint64_t clone_start = perf_timed ? timer_get_ticks() : 0;

    if (mm_fork_clone_mappings_locked(child, parent) < 0)
        goto fail_locked;

    if (perf_timed)
        clone_ticks = timer_get_ticks() - clone_start;
#ifndef CONFIG_NOMMU
    child->defer_mapping_publication = false;
    if (parent->mappings_tracked || child->had_huge_mapping)
        mm_mappings_track(child);
#endif
    spin_unlock_irqrestore(&parent->lock, parent_flags);
    uint64_t finish_start = perf_timed ? timer_get_ticks() : 0;

    mm_fork_free_vma_pool(vma_pool);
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
    mm_fork_free_vma_pool(vma_pool);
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
