/* Shared mappings used by privileged userspace PCI services. */
#include "drivers/core/user_mapping.h"
#include "mm/vm.h"
#include "core/errno.h"
#include "mm/mm.h"
#include "mm/pt.h"
#include "proc/proc.h"
#include "proc/userns.h"

/* Each physical mapping is shared with this one owner, omitted from fork,
 * and revoked before its DMA allocation can be reused. */
int64_t drv_map_user_pages(uint64_t physical, size_t length, int device)
{
    mm_struct_t *mm = proc_current()->mm;
    if (!userns_capable(proc_current(), userns_init_ns(), CAP_SYS_RAWIO))
        return -EPERM;
    if (!mm || !length || ((length | physical) & (PAGE_SIZE - 1)) ||
        physical > (uint64_t)-1 - (length - 1))
        return -EINVAL;
    mm_seg_t *vma = mm_seg_new();
    if (!vma)
        return -ENOMEM;
    pte_t permissions = PTE_V | PTE_U | PTE_R | PTE_W | PTE_A | PTE_D | PTE_LEAF;
    if (device)
        permissions |= PTE_DEVICE;
    vma->vm_flags = VM_SHARED | VM_READ | VM_WRITE | VM_PFNMAP | VM_DONTFORK;
    vma->pte_flags = permissions;
    mm_tlb_invalidate_begin(mm);
    spin_lock(&mm->lock);
    vaddr_t address = mm_find_gap(mm, mm->mmap_base, length);
    size_t mapped = 0;
    if (!address)
        goto fail;
    while (mapped < length) {
        if (pt_map(mm->pgdir, address + mapped, physical + mapped, permissions) < 0)
            goto rollback;
        mapped += PAGE_SIZE;
    }
    vma->start = address;
    vma->end = address + length;
    mm_insert_vma(mm, vma);
    mm_tlb_note_change(mm, address, length);
    spin_unlock(&mm->lock);
    mm_tlb_invalidate_finish(mm);
    mm_vma_flush_deferred(mm);
    return address;
rollback:
    (void)pt_unmap(mm, address + mapped);
    while (mapped) {
        mapped -= PAGE_SIZE;
        (void)pt_unmap(mm, address + mapped);
    }
    mm_tlb_note_change(mm, address, length);
fail:
    spin_unlock(&mm->lock);
    mm_tlb_invalidate_finish(mm);
    vma_put(mm, vma);
    mm_vma_flush_deferred(mm);
    return -ENOMEM;
}
