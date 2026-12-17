#include "mm/vm.h"
#include "mm/vm_internal.h"
#include "mm/mm.h"
#include "mm/frame.h"
#include "mm/slab.h"
#include "mm/vmo.h"
#include "mm/mapping_owner.h"
#include "mm/vmar.h"
#include "mm/fault.h"
#include "mm/swap.h"
#include "mm/pt.h"
#include "fs/vfs.h"
#include "fs/fdtable.h"
#include "fs/page_cache.h"
#include "ipc/sysv_shm.h"
#include "proc/proc.h"
#include "proc/proc_internal.h"
#include "core/string.h"
#include "core/panic.h"
#include "core/klog.h"
#include "core/errno.h"
#include "core/fcntl.h"

/* Mapping creation: mmap/mmap_file/mmap_vmo plus the shared file-mapping
 * dirty sync used by writeback paths.
 *
 * The creation transaction itself -- validation, W^X, the Linux fixed/hint
 * address contracts, address selection, the vm_flags/pte_flags/capability
 * policy, mlock admission, and the ordering and rollback of every fallible
 * step -- lives in kernel/mm/mmap_policy.rs.  What remains here is the
 * mm_seg_t layout (one repr(C) spec), the flat NOMMU allocation, the
 * mm/task/vfile/vmo field access the Rust module cannot name, the arch
 * constants that live in headers it cannot include, the page-table segment
 * annotation helpers, and the file-mapping dirty sync. */

extern vaddr_t a20_mmap_anon_rust(mm_struct_t *mm, vaddr_t addr, size_t len,
                                  int prot, int flags, int native_cap);
extern vaddr_t a20_mmap_file_rust(mm_struct_t *mm, vaddr_t addr, size_t len,
                                  int prot, int flags, struct vfile *file,
                                  uint64_t file_offset, int native_cap,
                                  struct vmar *owner);
extern vaddr_t a20_mmap_vmo_rust(mm_struct_t *mm, vaddr_t addr, size_t len,
                                 int prot, int flags, struct vmo *vmo,
                                 uint64_t vmo_offset, int native_cap,
                                 struct vmar *owner);

extern vaddr_t a20_mmap_physical_rust(mm_struct_t *, vaddr_t, size_t, int, int,
                                      uint64_t, pte_t);
extern vaddr_t a20_mmap_physical_owned_rust(mm_struct_t *, vaddr_t, size_t, int, int,
                                            uint64_t, pte_t, struct mm_mapping_owner *);
void a20_mmap_physical_owner_get(struct mm_mapping_owner *owner) {
    mm_mapping_owner_get(owner);
}

/* Physical mapping policy lives beside the other Rust creation transactions.
 * These bridges only expose layout, architecture and lock/TLB primitives. */
int a20_mmap_physical_supported(const mm_struct_t *mm, uint64_t physical,
                                 size_t len, pte_t memory_flags) {
#ifdef PTE_MAT2
    if (memory_flags == PTE_MEMORY_FLAGS)
        return 0;
#endif
    return mm && mm->pgdir && physical == (uint64_t)(paddr_t)physical &&
           len && (uint64_t)(len - 1) <= (uint64_t)(paddr_t)-1 - physical &&
           !(memory_flags & ~PTE_MEMORY_FLAGS);
}
pte_t a20_mmap_physical_pte(int prot, pte_t memory_flags) {
    return (mm_prot_to_pte_flags(prot) & ~PTE_MEMORY_FLAGS) | memory_flags;
}
uint64_t a20_mmap_physical_enter(mm_struct_t *mm) {
    mm_tlb_invalidate_begin(mm);
    return spin_lock_irqsave(&mm->lock);
}
void a20_mmap_physical_finish(mm_struct_t *mm, uint64_t irq_flags,
                              mm_seg_t *discard) {
    spin_unlock_irqrestore(&mm->lock, irq_flags);
    mm_tlb_invalidate_finish(mm);
    if (discard) vma_put(mm, discard);
    mm_vma_flush_deferred(mm);
}
int a20_mmap_physical_occupied(mm_struct_t *mm, vaddr_t va) {
    pte_t *pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
    return pte && (*pte & PTE_V);
}
int a20_mmap_physical_install(mm_struct_t *mm, vaddr_t va, uint64_t pa, pte_t flags) {
    return pt_map(mm->pgdir, va, (paddr_t)pa, flags);
}
void a20_mmap_physical_unmap(mm_struct_t *mm, vaddr_t va) { (void)pt_unmap(mm, va); }
void a20_mmap_physical_note(mm_struct_t *mm, vaddr_t va, size_t len) {
    mm_tlb_note_change(mm, va, len);
}
void a20_mmap_physical_rss(mm_struct_t *mm, size_t pages) { mm_rss_add(mm, pages); }

vaddr_t mm_mmap_physical(mm_struct_t *mm, vaddr_t addr, size_t len,
                         int prot, int flags, uint64_t physical, pte_t memory_flags) {
#ifdef CONFIG_NOMMU
    (void)mm; (void)addr; (void)len; (void)prot; (void)flags;
    (void)physical; (void)memory_flags;
    return (vaddr_t)-EOPNOTSUPP;
#else
    return a20_mmap_physical_rust(mm, addr, len, prot, flags, physical, memory_flags);
#endif
}

vaddr_t mm_mmap_physical_owned(mm_struct_t *mm, vaddr_t addr, size_t len,
                               int prot, int flags, uint64_t physical,
                               pte_t memory_flags, struct mm_mapping_owner *owner) {
#ifdef CONFIG_NOMMU
    (void)mm; (void)addr; (void)len; (void)prot; (void)flags;
    (void)physical; (void)memory_flags; (void)owner;
    return (vaddr_t)-EOPNOTSUPP;
#else
    if (!owner) return (vaddr_t)-EINVAL;
    return a20_mmap_physical_owned_rust(mm, addr, len, prot, flags, physical,
                                        memory_flags, owner);
#endif
}

struct a20_mmap_seg_spec {
    uintptr_t start;
    uintptr_t end;
    uint64_t  vm_flags;
    uintptr_t pte_flags;
    uint32_t  max_prot;
    uint32_t  reserved;
    void     *file;
    uint64_t  backing_offset;
    void     *file_vnode;
    void     *vmo;
    void     *vmar_owner;
};
#if __SIZEOF_POINTER__ == 8
_Static_assert(sizeof(struct a20_mmap_seg_spec) == 80,
               "Rust/C mmap seg spec ABI");
#elif __SIZEOF_POINTER__ == 4
_Static_assert(sizeof(struct a20_mmap_seg_spec) == 56,
               "Rust/C mmap seg spec ABI");
#endif

/* Copy the transaction's decisions into the record.  `nommu_raw` is the flat
 * allocation the mapping owns on NOMMU and NULL everywhere else; it is kept out
 * of the spec so the Rust/C spec ABI does not change with CONFIG_NOMMU. */
void a20_mmap_seg_fill(void *vma_ptr, const struct a20_mmap_seg_spec *spec,
                       void *nommu_raw)
{
    mm_seg_t *vma = vma_ptr;
    if (!vma || !spec)
        return;
    vma->start = spec->start;
    vma->end = spec->end;
    vma->vm_flags = spec->vm_flags;
    vma->pte_flags = spec->pte_flags;
    vma->max_prot = spec->max_prot;
    vma->file = spec->file;
    vma->backing_offset = spec->backing_offset;
    vma->file_vnode = spec->file_vnode;
    if (vma->file_vnode &&
        (vma->vm_flags & (VM_FILE | VM_SHARED)) == (VM_FILE | VM_SHARED)) {
        if (vma->vm_flags & VM_WRITE)
            __atomic_store_n(&vma->file_vnode->shared_file_write_seen, true,
                             __ATOMIC_RELEASE);
        if (vma->max_prot & PROT_WRITE)
            vnode_shared_write_map_inc(vma->file_vnode);
    }
    vma->vmo = spec->vmo;
    vma->vmar_owner = spec->vmar_owner;
#ifdef CONFIG_NOMMU
    vma->nommu_alloc = nommu_raw;
#else
    (void)nommu_raw;
#endif
}

uintptr_t a20_mmap_mmap_base(const void *mm_ptr)
{
    const mm_struct_t *mm = mm_ptr;
    return mm ? (uintptr_t)mm->mmap_base : 0;
}

void *a20_mmap_shared_anon_create(uintptr_t len)
{
#ifdef CONFIG_NOMMU
    (void)len;
    return NULL;
#else
    return vmo_create(VMO_SHARED_ANON, len, 0);
#endif
}

int a20_mmap_def_locked(const void *mm_ptr)
{
    const mm_struct_t *mm = mm_ptr;
    return mm && (mm->def_flags & VM_LOCKED);
}

uintptr_t a20_mmap_locked_vm(const void *mm_ptr)
{
    const mm_struct_t *mm = mm_ptr;
    return mm ? (uintptr_t)mm->locked_vm : 0;
}

void a20_mmap_locked_vm_add(void *mm_ptr, uintptr_t len)
{
    mm_struct_t *mm = mm_ptr;
    if (mm)
        mm->locked_vm += len;
}

void a20_mmap_total_vm_add(void *mm_ptr, uintptr_t pages)
{
    mm_struct_t *mm = mm_ptr;
    if (mm)
        mm->total_vm += pages;
}

uint64_t a20_mmap_memlock_limit(void)
{
    task_t *cur = proc_current();
    return cur ? cur->limits.memlock : 0;
}

int a20_mmap_has_cap_admin(void)
{
    return proc_has_cap(proc_current(), CAP_SYS_ADMIN);
}

void *a20_mmap_file_vnode(void *file_ptr)
{
    struct vfile *file = file_ptr;
    return file ? file->vnode : NULL;
}

/* O_ACCMODE is 3, not a bit: O_RDONLY is 0, O_WRONLY is 1 and O_RDWR is 2.
 * A MAP_SHARED mapping of an O_RDONLY file gets a read/execute-only max_prot
 * so mprotect cannot turn it into a writable view behind the open check. */
int a20_mmap_file_writable(void *file_ptr)
{
    struct vfile *file = file_ptr;
    return file && (file->flags & 3) != 0 &&
           !(vfile_get_seals(file) & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE));
}

uint64_t a20_mmap_vmo_size(void *vmo_ptr)
{
    struct vmo *vmo = vmo_ptr;
    return vmo ? vmo->size : 0;
}

void a20_mmap_vnode_shared_map_inc(void *vn_ptr)
{
    vnode_shared_map_inc(vn_ptr);
}

void a20_mmap_provision_anon(void *mm_ptr, uintptr_t start, uintptr_t end,
                             uintptr_t ptef)
{
#if defined(ARCH_HAS_PGTABLE_OPS) && !defined(CONFIG_NOMMU)
    (void)mm_pt_provision_anon(mm_ptr, start, end, (pte_t)ptef);
#else
    (void)mm_ptr;
    (void)start;
    (void)end;
    (void)ptef;
#endif
}

uintptr_t a20_mmap_user_va_limit(void)
{
    return USER_VA_LIMIT;
}

uintptr_t a20_mmap_base_addr(void)
{
    return MMAP_BASE_ADDR;
}

int a20_mmap_32bit_supported(void)
{
#ifdef CONFIG_X86_64
    return 1;
#else
    return 0;
#endif
}

uintptr_t a20_mmap_find_gap_32bit(void *mm_ptr, uintptr_t len)
{
#ifdef CONFIG_X86_64
    mm_struct_t *mm = mm_ptr;
    if (!mm || !len)
        return 0;
    /* Search strictly within the Linux x86_64 MAP_32BIT ceiling (< 2 GiB):
     * prefer [1 GiB, 2 GiB), falling back to [1 MiB, 1 GiB) if crowded. */
    vaddr_t va = mm_find_gap_bounded(mm, 0x40000000UL, (size_t)len,
                                     0x80000000UL);
    if (!va)
        va = mm_find_gap_bounded(mm, 0x00100000UL, (size_t)len,
                                 0x40000000UL);
    return va;
#else
    (void)mm_ptr;
    (void)len;
    return 0;
#endif
}

int a20_mmap_is_nommu(void)
{
#ifdef CONFIG_NOMMU
    return 1;
#else
    return 0;
#endif
}

/*
 * Pick the memory a NOMMU mapping is made of, and where it lands.
 *
 * With page tables a caller may name the address and the kernel either honours
 * it or picks a gap.  Here there is no address space to place anything at: a
 * named address is only ever compared against *this* process's VMAs, so an
 * address that misses them is not free memory -- it is another process's
 * image, a slab, a kernel object, or this process's own already-loaded
 * executable.  Laying a mapping over any of those silently aliases it.
 * glibc's allocator reaches this on its second mmap-backed arena, which is why
 * a small workload survives and a larger one walks a corrupted heap; and an
 * exec that MAP_FIXEDs over its own image is how a process ends up jumping to
 * a freshly zeroed page and dying on SIGILL.
 *
 * The transaction therefore drops the hint unconditionally -- MAP_FIXED
 * included -- and every mapping gets freshly allocated memory instead.  The
 * returned pointer is the raw allocation the record owns; the caller frees it
 * with kfree() if the mapping is refused before publication.
 */
void *a20_mmap_nommu_alloc(uintptr_t len, uintptr_t *addr_out)
{
#ifdef CONFIG_NOMMU
    size_t alloc_len = len + PAGE_SIZE - 1;
    void *raw = kmalloc(alloc_len);
    if (!raw)
        return NULL;
    uintptr_t addr = ROUND_UP((uintptr_t)raw, PAGE_SIZE);
    memset((void *)addr, 0, len);
    if (addr_out)
        *addr_out = addr;
    return raw;
#else
    (void)len;
    (void)addr_out;
    return NULL;
#endif
}

/* ------------------------------------------------------------------ *
 * Backing-object segments  (P6, docs/zh/archive/mm/mm-single-level-migration-log.md 12.6)
 * ------------------------------------------------------------------ *
 * A mapping's backing object -- the vnode, the file offset, whether it is
 * MAP_SHARED -- is currently only reachable through the VMA, which is why the
 * VMA still has to exist.  Recording it on the mapping's page-table path is
 * what lets fault dispatch answer "which object backs this address?" from the
 * page tables alone.
 *
 * Only file and VMO mappings get one.  An anonymous page needs no object, and
 * giving it a segment anyway would make every process pay a page per PT node.
 *
 * Every function here is best effort.  A failure to allocate, or a page-table
 * path that needs more than MM_SEGTAB_MAX distinct segments, leaves the range
 * unannotated -- and an unannotated range behaves exactly as it did before the
 * segment table existed, because the VMA-based fault path is still in place.
 */
#if defined(ARCH_HAS_PGTABLE_OPS) && !defined(CONFIG_NOMMU)

/* Whether this mapping's name belongs in the node-entry index.
 *
 * Annotating is about the 2 MiB node-entry table, which is a dispatch cache:
 * it is only read for MM_SEG_FILE, and a node entry holds at most
 * MM_SEGTAB_NAMES names, so spending those on mappings nothing dispatches
 * from evicts the ones that are used.  With anon annotated unconditionally the
 * gate measured table_full=42384, nibbles_full=47965 and seg_miss 1572 (3.6%),
 * against 265 (0.6%) without.
 *
 * An earlier version of this file guarded on VM_VMO|VM_FILE and, because the
 * segment was built behind the same guard, skipped BUILDING as well.  That
 * measured as 10 of 14 mappings in the gate's own process having no segment at
 * all -- heap, stack and brk among them -- which is exactly the hole an ordered
 * index over segments cannot tolerate.  The two decisions are now separate, and
 * building one is not a decision at all: every mapping is a segment. */
static int seg_dispatchable(const mm_seg_t *m)
{
    return (m->vm_flags & (VM_VMO | VM_FILE)) != 0;
}

/* Name [start, end) of @m in whatever page-table path already exists.
 *
 * Caller holds mm->lock.  Best effort: a range that cannot be named is left
 * unannotated, and an unannotated range behaves exactly as it did before the
 * segment table existed.
 *
 * The extent is a parameter rather than read off @m because the callers that
 * change a mapping's bounds have already changed them by the time they get
 * here, and the node entries must be told what the mapping named BEFORE as
 * well as after.  That is what mm_mmap_seg_retire() is for. */
void mm_mmap_seg_annotate(mm_struct_t *mm, mm_seg_t *m, vaddr_t start,
                          vaddr_t end)
{
    if (!mm || !m || end <= start || !seg_dispatchable(m))
        return;
    (void)mm_pt_annotate_seg(mm, start, end, m);
}

/* Stop naming [start, end) as @m.  The mirror of the above, and the reason the
 * extent is passed in: a split narrows the mapping, and the half that was cut
 * away must stop being named too.
 *
 * Passing the mapping's own bounds here instead left the CUT-AWAY part still
 * named.  That part is exactly the range the unmap just freed, so a later
 * mapping landing there resolved to the mapping that used to be there.  The
 * gate's shadow check reported anonymous mappings shadowing file mappings of
 * the identical one-page extent, and git died with SIGSEGV.  The leak was in
 * all three split branches and predates them. */
void mm_mmap_seg_retire(mm_struct_t *mm, mm_seg_t *m, vaddr_t start, vaddr_t end)
{
    if (!mm || !m || end <= start || !seg_dispatchable(m))
        return;
    mm_pt_unannotate_seg(mm, start, end, m);
}

/* Re-apply after a fault has built part of the page-table path.
 *
 * mmap does not create any page-table path -- the path is built lazily by the
 * first fault -- so annotating inside the mmap call labelled nothing: the walk
 * descends only into nodes that exist, and at that moment none of them did.
 * Measured on the real-software gate: seg_ok=6532, seg_miss=37626, i.e. the
 * segment table answered 15% of file faults.
 *
 * Coverage therefore converges as the mapping is touched, and every call is one
 * walk of the mapping's own path, which is short. */
void mm_mmap_seg_label(mm_struct_t *mm, mm_seg_t *m)
{
    if (!m)
        return;
    mm_mmap_seg_annotate(mm, m, m->start, m->end);
}

#else /* !ARCH_HAS_PGTABLE_OPS || CONFIG_NOMMU */

void mm_mmap_seg_annotate(mm_struct_t *mm, mm_seg_t *m, vaddr_t start,
                          vaddr_t end)
{ (void)mm; (void)m; (void)start; (void)end; }
void mm_mmap_seg_retire(mm_struct_t *mm, mm_seg_t *m, vaddr_t start, vaddr_t end)
{ (void)mm; (void)m; (void)start; (void)end; }
void mm_mmap_seg_label(mm_struct_t *mm, mm_seg_t *m) { (void)mm; (void)m; }

#endif

void mm_sync_shared_dirty_for_vnode(vnode_t *vn)
{
    if (!vn)
        return;

    /* A file with only read-only shared mappings cannot have dirty PTEs.
     * Remember any prior write permission because mprotect may leave a
     * dirty bit on a leaf that is now read-only. */
    if (!__atomic_load_n(&vn->shared_file_write_seen, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&vn->shared_file_maps, __ATOMIC_ACQUIRE) == 0)
        return;

    /* E2: tasklist_lock walks the global list; the address space is pinned
     * with mm_get() under the owning task's park_lock so a concurrent exit
     * cannot drop the last reference mid-scan.  Order stays
     * tasklist_lock -> park_lock -> mm->lock. */
    uint64_t proc_flags = spin_lock_irqsave(&tasklist_lock);
    for (task_t *t = proc_first_task_locked(); t; t = proc_next_task_locked(t)) {
        if (proc_task_state_get(t) == PROC_UNUSED)
            continue;
        mm_struct_t *mm = proc_task_get_mm(t);
        if (!mm)
            continue;
        spin_lock(&mm->lock);
        for (mm_seg_t *vma = mm->mmap; vma; vma = vma->next) {
            if (!(vma->vm_flags & VM_SHARED) || !(vma->vm_flags & VM_FILE))
                continue;
            if (vma->file_vnode != vn)
                continue;
            for (uint64_t va = vma->start; va < vma->end; ) {
                mm_leaf_info_t leaf;
                if (mm_query_leaf(mm->pgdir, va, &leaf) && leaf.dirty) {
                    uint64_t idx = (vma->backing_offset + (va - vma->start)) / PAGE_SIZE;
                    page_cache_page_t *pcp = page_cache_get(vn, idx, 0);
                    if (pcp) {
                        page_cache_mark_dirty(pcp);
                        page_cache_put(pcp);
                    }
                }
                /* Large shared file reservations often have only a few PTEs.
                 * Skip absent subtrees while retaining the dirty-leaf checks. */
                va = leaf.size ? leaf.base + leaf.size : va + PAGE_SIZE;
            }
        }
        spin_unlock(&mm->lock);
        mm_destroy(mm);   /* drop the scan's reference */
    }
    spin_unlock_irqrestore(&tasklist_lock, proc_flags);
}

static vaddr_t mm_mmap_impl_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                                   int prot, int flags, int native_cap) {
    return a20_mmap_anon_rust(mm, addr, len, prot, flags, native_cap);
}

vaddr_t mm_mmap_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                       int prot, int flags)
{
    return mm_mmap_impl_locked(mm, addr, len, prot, flags, -1);
}

vaddr_t mm_mmap_native_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                              int prot, int flags)
{
    return mm_mmap_impl_locked(mm, addr, len, prot, flags, prot);
}

static vaddr_t mm_mmap_file_impl_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                            int prot, int flags, struct vfile *file,
                            uint64_t file_offset, int native_cap, struct vmar *owner)
{
    /* @file arrives referenced. On success the record takes ownership; on
     * failure ownership stays with the caller so it can release the reference
     * after dropping mm->lock.
     *
     * Serialize writable MAP_SHARED admission with F_ADD_SEALS(F_SEAL_WRITE)
     * through vnode->seal_lock: hold a provisional shared_write_maps count
     * across a20_mmap_file_rust() so a concurrent F_SEAL_WRITE cannot observe
     * zero while a writable VMA is being published. */
    int provisional_write_map = 0;
    vnode_t *vn = file ? file->vnode : NULL;
    if (vn && (flags & MAP_SHARED) && (file->flags & 3) != 0 &&
        (native_cap < 0 || (native_cap & PROT_WRITE))) {
        uint64_t sf = spin_lock_irqsave(&vn->seal_lock);
        int seals = vn->seals | file->seals;
        if (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
            spin_unlock_irqrestore(&vn->seal_lock, sf);
            if (prot & PROT_WRITE)
                return (vaddr_t)-EPERM;
        } else {
            vn->shared_write_maps++;
            provisional_write_map = 1;
            spin_unlock_irqrestore(&vn->seal_lock, sf);
        }
    }
    vaddr_t ret = a20_mmap_file_rust(mm, addr, len, prot, flags, file,
                                     file_offset, native_cap, owner);
    if (provisional_write_map)
        vnode_shared_write_map_dec(vn);
    return ret;
}

vaddr_t mm_mmap_file_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                            int prot, int flags, struct vfile *file,
                            uint64_t offset)
{
    return mm_mmap_file_impl_locked(mm, addr, len, prot, flags, file, offset, -1, NULL);
}

vaddr_t mm_mmap_file_cap_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                                int prot, int flags, struct vfile *file,
                                uint64_t offset, uint32_t cap, struct vmar *owner)
{
    return mm_mmap_file_impl_locked(mm, addr, len, prot, flags, file, offset, cap, owner);
}

static vaddr_t mm_mmap_vmo_impl_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                              int prot, int flags, struct vmo *vmo,
                              uint64_t vmo_offset, int native_cap, struct vmar *owner)
{
    return a20_mmap_vmo_rust(mm, addr, len, prot, flags, vmo, vmo_offset,
                             native_cap, owner);
}

vaddr_t mm_mmap_vmo_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                           int prot, int flags, struct vmo *vmo,
                           uint64_t offset)
{
    return mm_mmap_vmo_impl_locked(mm, addr, len, prot, flags, vmo, offset, -1, NULL);
}

vaddr_t mm_mmap_vmo_cap_locked(mm_struct_t *mm, vaddr_t addr, size_t len,
                               int prot, int flags, struct vmo *vmo,
                               uint64_t offset, uint32_t cap, struct vmar *owner)
{
    return mm_mmap_vmo_impl_locked(mm, addr, len, prot, flags, vmo, offset, cap, owner);
}

vaddr_t mm_mmap(mm_struct_t *mm, vaddr_t addr, size_t len, int prot, int flags)
{
    if (!mm) return (vaddr_t)-EINVAL;
    int need_tlb = (flags & MAP_FIXED) != 0;
    if (need_tlb) mm_tlb_invalidate_begin(mm);
    uint64_t flags_l = spin_lock_irqsave(&mm->lock);
    vaddr_t r = mm_mmap_locked(mm, addr, len, prot, flags);
    spin_unlock_irqrestore(&mm->lock, flags_l);
    if (need_tlb) mm_tlb_invalidate_finish(mm);
    else mm_vma_flush_deferred(mm);
    return r;
}

vaddr_t mm_mmap_file(mm_struct_t *mm, vaddr_t addr, size_t len,
                     int prot, int flags, int file_fd, uint64_t file_offset)
{
    if (!mm) return (vaddr_t)-EINVAL;
    /* Resolve the caller's fd to a referenced vfile, then transfer ownership
     * through the same wrapper used by handle-based callers. */
    vfile_t *file = fdtable_get_current_file_ref(file_fd);
    if (!file)
        return (vaddr_t)-EBADF;
    return mm_mmap_vfile(mm, addr, len, prot, flags, file, file_offset);
}

/* Consumes one referenced vfile on success or failure. */
vaddr_t mm_mmap_vfile(mm_struct_t *mm, vaddr_t addr, size_t len,
                      int prot, int flags, struct vfile *file,
                      uint64_t file_offset)
{
    /* This API consumes one referenced vfile on every path. The locked helper
     * only transfers it to the VMA on success; failure cleanup stays outside
     * mm->lock because dropping a vfile can run filesystem finalizers. */
    if (!mm) {
        vfs_put_file(file);
        return (vaddr_t)-EINVAL;
    }
    int need_tlb = (flags & MAP_FIXED) != 0;
    if (need_tlb) mm_tlb_invalidate_begin(mm);
    uint64_t flags_l = spin_lock_irqsave(&mm->lock);
    vaddr_t r = mm_mmap_file_locked(mm, addr, len, prot, flags, file,
                                    file_offset);
    spin_unlock_irqrestore(&mm->lock, flags_l);
    if (need_tlb) mm_tlb_invalidate_finish(mm);
    else mm_vma_flush_deferred(mm);
    if (mm_addr_is_error(r))
        vfs_put_file(file);
    return r;
}

vaddr_t mm_mmap_vmo(mm_struct_t *mm, vaddr_t addr, size_t len,
                    int prot, int flags, struct vmo *vmo, uint64_t vmo_offset)
{
    if (!mm) return (vaddr_t)-EINVAL;
    int need_tlb = (flags & MAP_FIXED) != 0;
    if (need_tlb) mm_tlb_invalidate_begin(mm);
    uint64_t flags_l = spin_lock_irqsave(&mm->lock);
    vaddr_t r = mm_mmap_vmo_locked(mm, addr, len, prot, flags, vmo,
                                   vmo_offset);
    spin_unlock_irqrestore(&mm->lock, flags_l);
    if (need_tlb) mm_tlb_invalidate_finish(mm);
    else mm_vma_flush_deferred(mm);
    return r;
}

vaddr_t mm_mmap_vmo_cap(mm_struct_t *mm, vaddr_t addr, size_t len,
                        int prot, int flags, struct vmo *vmo,
                        uint64_t offset, uint32_t cap)
{
    if (!mm || !vmo || (cap & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) ||
        (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))) return (vaddr_t)-EINVAL;
    if ((uint32_t)prot & ~cap) return (vaddr_t)-EACCES;
    int need_tlb = (flags & MAP_FIXED) != 0;
    if (need_tlb) mm_tlb_invalidate_begin(mm);
    uint64_t irq = spin_lock_irqsave(&mm->lock);
    vaddr_t result = mm_mmap_vmo_cap_locked(mm, addr, len, prot, flags, vmo,
                                           offset, cap, NULL);
    spin_unlock_irqrestore(&mm->lock, irq);
    if (need_tlb) mm_tlb_invalidate_finish(mm);
    else mm_vma_flush_deferred(mm);
    return result;
}
