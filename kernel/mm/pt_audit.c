#include "core/defs.h"
#include "core/string.h"
#include "mm/frame.h"
#include "mm/mm.h"
#include "mm/pt.h"
#include "mm/vm.h"
#include "proc/proc.h"
#include "proc/proc_internal.h"
#ifdef CONFIG_SWAP
#include "mm/swap.h"
#endif

#if defined(ARCH_HAS_PGTABLE_OPS) && !defined(CONFIG_NOMMU)

/*
 * Cold page-table and stage-2 invariant auditor (split out of mm/pt.c to keep
 * the hot cursor/fault path compact and focused).
 */

static int audit_pte_present(pt_root_t *pgdir, vaddr_t addr)
{
    pte_t *table = pgdir;
    for (int l = ARCH_PT_ROOT_LEVEL; l > 0; l--) {
        pte_t e = table[arch_pt_vpn(addr, l)];
        if (!(e & PTE_V))
            return 0;
        if (arch_pte_is_leaf(e))
            return 1;
        table = arch_pte_to_ptr(e);
    }
    pte_t e = table[arch_pt_vpn(addr, 0)];
    return (e & PTE_V) && arch_pte_is_leaf(e);
}

static int audit_class_compatible(uint8_t cls, const mm_seg_t *v)
{
    if (cls == MM_ST_SWAPPED)
        return 1;
    if ((v->vm_flags & VM_FILE) && (v->vm_flags & VM_SHARED))
        return cls == MM_ST_FILE_SHARED;
    if (v->vm_flags & VM_FILE)
        return cls == MM_ST_FILE_PRIVATE || cls == MM_ST_ANON_MAPPED ||
               cls == MM_ST_ANON_SHARED;
    if (v->vm_flags & VM_VMO)
        return cls == MM_ST_VMO || cls == MM_ST_ANON_MAPPED ||
               cls == MM_ST_ANON_SHARED;
    return cls == MM_ST_ANON_MAPPED || cls == MM_ST_ANON_SHARED;
}

static void audit_node_segtab(const pt_meta_t *m, int i, vaddr_t va,
                              mm_pt_audit_report_t *rep, mm_struct_t *mm,
                              int check_vma)
{
    if (!m->segtab)
        return;
    for (int k = 0; k < MM_SEGTAB_NAMES; k++) {
        uint8_t slot = 0;
        mm_seg_t *s = mm_pt_segtab_audit_entry(m, i, k, &slot);
        if (!slot)
            continue;
        rep->seg_slots++;
        if (!s || s->magic != MM_SEG_MAGIC) {
            if (!rep->seg_bad_slot)
                rep->seg_bad_va = va;
            rep->seg_bad_slot++;
            continue;
        }
        rep->seg_pages++;
        if (!check_vma)
            continue;
        mm_seg_t *v = mm_seg_find(mm, va);
        uint8_t want = (v && (v->vm_flags & VM_VMO))
                           ? MM_SEG_VMO
                           : ((v && (v->vm_flags & VM_FILE)) ? MM_SEG_FILE : MM_SEG_ANON);
        if (v && va >= s->start && va < s->end && mm_seg_kind(s) != want) {
            if (!rep->seg_kind_mismatch) {
                rep->seg_kind_bad_va = va;
                rep->seg_kind_bad = mm_seg_kind(s);
            }
            rep->seg_kind_mismatch++;
        }
    }
}

static void audit_leaf_entry(int level, vaddr_t va, pte_t pte, uint8_t byte,
                             int present, mm_pt_audit_report_t *rep,
                             mm_struct_t *mm, int check_vma)
{
    uint8_t cls = MM_ST_GET_CLASS(byte);
    int cow = (byte & MM_ST_COW_BIT) ? 1 : 0;
    if (present) {
        if (cls == MM_ST_INVALID || cls == MM_ST_PT_NODE)
            rep->present_mismatch++;
        if (level > 0)
            rep->huge_leaves++;
        if ((byte & MM_ST_PROT_MASK) != mm_pt_prot_bits(pte))
            rep->prot_mismatch++;
        if (cow != ((pte & PTE_COW) ? 1 : 0))
            rep->cow_mismatch++;
    } else {
        if (cls != MM_ST_INVALID && cls != MM_ST_ANON_VIRT && cls != MM_ST_SWAPPED)
            rep->absent_mismatch++;
        else if (cls == MM_ST_ANON_VIRT)
            rep->anon_virt++;
        if (cow)
            rep->cow_mismatch++;
    }
    if (level != 0)
        return;
    rep->entries++;
    if (cls == MM_ST_INVALID || !check_vma)
        return;
    mm_seg_t *v = mm_seg_find(mm, va);
    if (!v || va < v->start || va >= v->end) {
        if (!rep->vmai_mismatch)
            rep->vmai_bad_va = va;
        rep->vmai_mismatch++;
    } else if (present && !audit_class_compatible(cls, v)) {
        if (!rep->cls_mismatch) {
            rep->cls_bad_va = va;
            rep->cls_bad_class = cls;
        }
        rep->cls_mismatch++;
    }
}

static void audit_table(pte_t *table, int level, int is_root,
                        mm_pt_audit_report_t *rep, mm_struct_t *mm,
                        vaddr_t base, int check_vma)
{
    pt_meta_t *m = mm_pt_meta(table);
    rep->pt_pages++;
    if (!m) {
        rep->missing_meta++;
        return;
    }

    int entries = arch_pt_level_entries(level);
    vaddr_t span = (vaddr_t)PAGE_SIZE << (ARCH_PT_BITS * level);
    for (int i = 0; i < entries; i++) {
        if (is_root && i >= ARCH_PT_USER_END)
            continue;
        pte_t pte = table[i];
        vaddr_t va = base + (vaddr_t)i * span;
        uint8_t byte = m->cls[i];
        uint8_t cls = MM_ST_GET_CLASS(byte);
#ifdef CONFIG_SWAP
        if (pte_is_swap(pte)) {
            if (cls != MM_ST_SWAPPED)
                rep->absent_mismatch++;
            continue;
        }
#endif
        if ((pte & PTE_V) && !arch_pte_is_leaf(pte)) {
            if (cls != MM_ST_PT_NODE)
                rep->present_mismatch++;
            if (level >= 1)
                audit_node_segtab(m, i, va, rep, mm, check_vma);
            audit_table(arch_pte_to_ptr(pte), level - 1, 0, rep, mm, va, check_vma);
            continue;
        }
        int present = (pte & PTE_V) && arch_pte_is_leaf(pte);
        audit_leaf_entry(level, va, pte, byte, present, rep, mm, check_vma);
    }
}

static void audit_vma_crosscheck(mm_struct_t *mm, mm_pt_audit_report_t *rep)
{
    mm_seg_t *prev = NULL;
    for (mm_seg_t *v = mm->mmap; v; v = v->next) {
        rep->seg_extent_vmas++;
        if (v->magic != MM_SEG_MAGIC || v->end <= v->start)
            rep->seg_extent_noseg++;
        else if (prev && v->start < prev->end)
            rep->seg_extent_mismatch++;
        else
            rep->seg_pte_agree++;
        prev = v;

        int any_known = 0, any_resident = 0;
        for (vaddr_t va = v->start & ~(vaddr_t)(PAGE_SIZE - 1);
             va < v->end && !any_known; va += PAGE_SIZE) {
            if (MM_ST_GET_CLASS(mm_pt_status_at(mm->pgdir, va)) != MM_ST_INVALID)
                any_known = 1;
            else if (!any_resident && audit_pte_present(mm->pgdir, va))
                any_resident = 1;
        }
        if (any_resident && !any_known) {
            if (!rep->vma_mismatch)
                rep->vma_bad_va = v->start;
            rep->vma_mismatch++;
        }

        int want = (v->vm_flags & VM_SEALED) ? 1 : 0;
        for (vaddr_t va = v->start & ~(vaddr_t)(PAGE_SIZE - 1);
             va < v->end; va += PAGE_SIZE) {
            pte_t *t = mm_pt_leaf_table(mm->pgdir, va);
            if (!t) continue;
            int idx = arch_pt_vpn(va, 0);
            if (MM_ST_GET_CLASS(mm_pt_peek(t, 0, idx)) == MM_ST_INVALID)
                continue;
            if (mm_pt_safe_test(t, 0, idx, MM_SAFE_NO_FA) != want)
                rep->safe_mismatch++;
        }
    }
}

int mm_pt_audit_addrspace(mm_struct_t *mm, int check_vma,
                          mm_pt_audit_report_t *out)
{
    mm_pt_audit_report_t local;
    mm_pt_audit_report_t *rep = out ? out : &local;
    memset(rep, 0, sizeof(*rep));
    if (!mm || !mm->pgdir)
        return -EINVAL;

    audit_table(mm->pgdir, ARCH_PT_ROOT_LEVEL, 1, rep, mm, 0, check_vma);
    if (check_vma)
        audit_vma_crosscheck(mm, rep);
    return mm_pt_audit_errors(rep) ? -EFAULT : 0;
}

int mm_pt_audit_all(mm_pt_audit_report_t *out)
{
    mm_pt_audit_report_t local;
    mm_pt_audit_report_t *rep = out ? out : &local;
    memset(rep, 0, sizeof(*rep));

    uint64_t pf = spin_lock_irqsave(&tasklist_lock);
    for (task_t *t = proc_first_task_locked(); t; t = proc_next_task_locked(t)) {
        if (proc_task_state_get(t) == PROC_UNUSED)
            continue;
        mm_struct_t *mm = proc_task_get_mm(t);
        if (!mm)
            continue;
        spin_lock(&mm->lock);
        mm_pt_audit_addrspace(mm, 1, rep);
        spin_unlock(&mm->lock);
        mm_destroy(mm);
    }
    spin_unlock_irqrestore(&tasklist_lock, pf);
    return mm_pt_audit_errors(rep) ? -EFAULT : 0;
}

/* Stage-2 (guest physical) frame-lending flags and auditor. */

void mm_pt_frame_lend(pfn_t pfn)
{
    if (!pfn_valid(pfn))
        return;
    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    if (pfa.meta[pfn].flags != FRAME_F_PT)
        pfa.meta[pfn].flags |= FRAME_F_GUEST;
    spin_unlock_irqrestore(&pfa.lock, flags);
}

void mm_pt_frame_return(pfn_t pfn)
{
    if (!pfn_valid(pfn))
        return;
    uint64_t flags = spin_lock_irqsave(&pfa.lock);
    pfa.meta[pfn].flags &= (uint8_t)~FRAME_F_GUEST;
    spin_unlock_irqrestore(&pfa.lock, flags);
}

int frame_is_lent_to_guest(pfn_t pfn)
{
    return pfn_valid(pfn) && (pfa.meta[pfn].flags & FRAME_F_GUEST) != 0;
}

static uint64_t s2_audit_flags(pte_t *table, int level)
{
    pt_meta_t *m = mm_pt_meta(table);
    if (!m)
        return 0;
    uint64_t bad = 0;
    int entries = arch_pt_level_entries(level);
    for (int i = 0; i < entries; i++) {
        pte_t pte = table[i];
        if (!(pte & PTE_V))
            continue;
        if (!arch_pte_is_leaf(pte)) {
            bad += s2_audit_flags(arch_pte_to_ptr(pte), level - 1);
            continue;
        }
        pfn_t pfn = phys_to_pfn(arch_pte_addr(pte));
        if (!pfn_valid(pfn) || !frame_is_lent_to_guest(pfn) ||
            pfa.meta[pfn].flags == FRAME_F_PT)
            bad++;
    }
    return bad;
}

int mm_s2_audit(pte_t *root, int root_level, mm_pt_audit_report_t *out)
{
    mm_pt_audit_report_t local;
    mm_pt_audit_report_t *rep = out ? out : &local;
    memset(rep, 0, sizeof(*rep));
    if (!root)
        return -EINVAL;

    audit_table(root, root_level, 0, rep, NULL, 0, 0);
    rep->seg_extent_mismatch += s2_audit_flags(root, root_level);
    return mm_pt_audit_errors(rep) ? -EFAULT : 0;
}

#endif /* ARCH_HAS_PGTABLE_OPS && !CONFIG_NOMMU */
