#ifndef _MM_VM_INTERNAL_H
#define _MM_VM_INTERNAL_H

#include "mm/vm.h"

/*
 * Private helpers shared between mm/vm.c and the split-out translation units
 * (mm/vma.c, mm/cow.c, mm/pte_flags.c).  These are not part of the public mm
 * API in mm/vm.h and must not be referenced outside kernel/mm/.
 */

void vma_release_file(mm_seg_t *vma);
void mm_arch_context_set(mm_struct_t *mm, uint32_t asid);
void vma_release_ipc(mm_seg_t *vma);
void vma_release(mm_seg_t *vma);
int  vma_ref_file(mm_seg_t *vma);
int  vma_ref_fork(mm_seg_t *vma);
int  vma_ref_aux(mm_seg_t *vma);
void mm_seg_index_invalidate(mm_struct_t *mm);
/* Drop the index's reference before unlinking a mapping. Caller holds mm->lock. */
void mm_seg_index_remove(mm_struct_t *mm, mm_seg_t *vma);
/* Insert a freshly split tail directly after head without rebuilding the index.
 * Caller holds mm->lock. */
void mm_seg_index_insert_after(mm_struct_t *mm, mm_seg_t *head, mm_seg_t *tail);
/* Incrementally insert a newly linked VMA into a valid index. Caller holds mm->lock. */
void mm_seg_index_insert_vma(mm_struct_t *mm, mm_seg_t *vma);
/* Caller holds mm->lock. */
mm_seg_t *mm_first_vma_ending_after(const mm_struct_t *mm, vaddr_t addr);
#if defined(ARCH_HAS_PGTABLE_OPS) && !defined(CONFIG_NOMMU)
/* Detach a run of ordinary frame-backed leaves and return their mapping refs. */
int pt_unmap_frame_run(mm_struct_t *mm, vaddr_t va, int max_pages, pfn_t *frames);
int mm_tlb_unmap_frame_run(mm_struct_t *mm, vaddr_t va, size_t pages);
#endif
mm_seg_t *vma_split(mm_struct_t *mm, mm_seg_t *vma, vaddr_t split);
mm_seg_t *vma_try_merge(mm_struct_t *mm, mm_seg_t *vma);
struct page_cache_page *mm_file_cache_mapping_get(mm_seg_t *vma,
                                                   vaddr_t va, pfn_t pfn);

void free_vma_pages(mm_struct_t *mm, mm_seg_t *vma);
#ifndef CONFIG_NOMMU
void mm_file_zap_range(mm_struct_t *mm, struct vnode *vn, uint64_t first_byte,
                       uint64_t end_byte, bool remap);
#endif

#ifdef CONFIG_SWAP
/* Source mm lock required; duplicate a non-present slot reference, not a zero page. */
int mm_clone_swap_page(mm_struct_t *dst, vaddr_t dst_va,
                        mm_struct_t *src, vaddr_t src_va);
#endif
int mm_fork_clone_page(mm_struct_t *child, mm_struct_t *parent, vaddr_t va,
                       int shared);
int mm_fork_clone_range(mm_struct_t *child, mm_struct_t *parent,
                        vaddr_t start, vaddr_t end, int shared);
int mm_fork_clone_leaf(mm_struct_t *child, mm_struct_t *parent,
                       pte_t *src_pte, vaddr_t va, int level, int shared);
int mm_fork_clone_present_level(mm_struct_t *child, mm_struct_t *parent,
                                pte_t *table, int level, vaddr_t base,
                                vaddr_t start, vaddr_t end, int shared);
int mm_fork_clone_present_range(mm_struct_t *child, mm_struct_t *parent,
                                vaddr_t start, vaddr_t end, int shared);
int mm_fork_clone_present_range_vma(mm_struct_t *child, mm_struct_t *parent,
                                    mm_seg_t *vma, int shared);

#endif /* _MM_VM_INTERNAL_H */
