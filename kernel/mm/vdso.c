/*
 * A20OS vDSO — kernel side (riscv64).
 *
 * Design reference: docs/zh/hybrid-kernel/00-design.md §7.
 *
 * The vDSO image (built from arch/riscv64/vdso/) is embedded via objcopy
 * and mapped read-only+executable at A20_VDSO_VA into every Linux-ABI task
 * at exec; one global vvar data page is mapped read-only at A20_VVAR_VA.
 * Both VMAs are VM_PFNMAP|VM_DONTFORK so the generic VMA/fault/teardown
 * paths ignore them; fork re-maps them explicitly via vdso_fork_map().
 *
 * The vvar anchor is written once at boot and again whenever the realtime
 * clock is set; monotonic time needs no updates because both the kernel
 * and the vDSO read the same free-running time CSR.
 */
#include "core/arch.h"
#include "core/mman.h"
#include "core/types.h"
#include "drivers/core/driver_core.h"
#include "core/timer.h"
#include "cluster/ssi.h"

__attribute__((weak)) uint64_t arch_vdso_counter_freq(void)
{
    return TICKS_PER_SEC;
}

#ifdef ARCH_HAS_VDSO

#include "core/string.h"
#include "core/klog.h"
#include "mm/vdso.h"
#include "mm/mm.h"
#include "mm/vm.h"
#include "mm/vm_internal.h"
#include "mm/frame.h"
#include "mm/slab.h"
#include "core/timer.h"

extern const uint8_t _binary_vdso_elf_start[];
extern const uint8_t _binary_vdso_elf_end[];

#define A20_USER_STACK_LIMIT_VA \
    ((USER_STACK_TOP + PAGE_SIZE) - USER_STACK_MAX_SIZE)

_Static_assert((A20_VDSO_VA & PAGE_OFFSET_MASK) == 0,
               "vDSO address must be page aligned");
_Static_assert((A20_VVAR_VA & PAGE_OFFSET_MASK) == 0,
               "vvar address must be page aligned");
_Static_assert(A20_VDSO_VA + A20_VDSO_MAX_PAGES * PAGE_SIZE <= A20_VVAR_VA,
               "reserved vDSO image overlaps vvar");
_Static_assert(A20_VVAR_VA + 2 * PAGE_SIZE <= A20_USER_STACK_LIMIT_VA,
               "vvar must stay below the maximum user stack with a guard page");

static pfn_t          g_vdso_pfn[A20_VDSO_MAX_PAGES];
static uint32_t       g_vdso_pages;
static pfn_t          g_vvar_pfn;
static a20_vvar_t    *g_vvar;

void vdso_init(uint64_t boot_cycles, uint64_t timer_freq)
{
    if (!timer_freq) {
        klog_event(KLOG_INFO, NULL, "vdso: no user-readable counter; disabled\n");
        return;
    }
    /* The raw vdso.elf file is embedded: with p_offset == p_vaddr for the
     * single LOAD segment, the file layout is the in-memory layout, ELF
     * header included (musl parses it via AT_SYSINFO_EHDR). */
    uint32_t size = (uint32_t)(_binary_vdso_elf_end - _binary_vdso_elf_start);
    g_vdso_pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (g_vdso_pages == 0 || g_vdso_pages > A20_VDSO_MAX_PAGES) {
        klog_event(KLOG_ERR, NULL, "vdso: bad image size %u\n", size);
        g_vdso_pages = 0;
        return;
    }

    for (uint32_t i = 0; i < g_vdso_pages; i++) {
        g_vdso_pfn[i] = pfa_alloc_page();
        if (g_vdso_pfn[i] == PFN_NONE) {
            while (i > 0)
                pfa_free_page(g_vdso_pfn[--i]);
            g_vdso_pages = 0;
            klog_event(KLOG_ERR, NULL, "vdso: out of frames\n");
            return;
        }
        void *va = pfn_to_virt(g_vdso_pfn[i]);
        memset(va, 0, PAGE_SIZE);
        uint32_t off = i * PAGE_SIZE;
        uint32_t n = (size - off < PAGE_SIZE) ? size - off : PAGE_SIZE;
        memcpy(va, _binary_vdso_elf_start + off, n);
    }

    g_vvar_pfn = pfa_alloc_page();
    if (g_vvar_pfn == PFN_NONE) {
        for (uint32_t i = 0; i < g_vdso_pages; i++)
            pfa_free_page(g_vdso_pfn[i]);
        g_vdso_pages = 0;
        klog_event(KLOG_ERR, NULL, "vdso: out of frames for vvar\n");
        return;
    }
    g_vvar = (a20_vvar_t *)pfn_to_virt(g_vvar_pfn);
    memset(g_vvar, 0, PAGE_SIZE);

    g_vvar->mult = ((uint64_t)1000000000ULL << 32) / timer_freq;
    g_vvar->boot_cycles = boot_cycles;
    g_vvar->frequency = timer_freq;
    /* seq starts at 0; realtime anchor is filled by vdso_sync_realtime()
     * from timekeeping_init right after this. */

    klog_event(KLOG_INFO, NULL, "vdso: %u page(s) at 0x%lx, vvar at 0x%lx\n",
               g_vdso_pages, (unsigned long)A20_VDSO_VA, (unsigned long)A20_VVAR_VA);
}

void vdso_sync_realtime(uint64_t sec, uint64_t nsec, uint64_t base_cyc)
{
    if (!g_vvar)
        return;
    /* Seqlock: the vDSO reader retries while seq is odd or changes.  The
     * anchor cycle is the exact tick the timekeeping core recorded, so
     * the vDSO and the syscall path agree bit for bit. */
    g_vvar->seq++;
    __sync_synchronize();
    g_vvar->rt_base_cyc = base_cyc;
    g_vvar->rt_base_sec = sec;
    g_vvar->rt_base_nsec = nsec;
    __sync_synchronize();
    g_vvar->seq++;
}

vaddr_t vdso_auxv_ehdr(void)
{
    /* Managed execs must use the authoritative home clock syscalls. */
    if (cluster_ssi_managed(proc_current()))
        return 0;
#ifdef CONFIG_NOMMU
    /* Without page tables there is no way to place the vDSO image at
     * A20_VDSO_VA: pt_map() is a no-op, so vdso_map_image() reports success
     * while the address keeps whatever else lives there.  Advertising it then
     * hands libc a pointer to memory that is not the vDSO, and musl's
     * __vdsosym() dereferences it as an ELF header -- reading a nonsense
     * e_phnum and e_phentsize and walking phdrs until the walk leaves mapped
     * memory.  Report no vDSO so libc takes the syscall path, which costs
     * nothing here because there is no isolation to protect in the first
     * place.  The initial image already passes 0 for the same reason. */
    return 0;
#else
    /*
     * Where the firmware does not grant U-mode access to the time CSR on every
     * boot hart, advertising the vDSO makes libc retry the faulting rdtime
     * instruction forever.  Keep the mappings available for later bring-up, but
     * make libc use the syscall path, where the kernel reads the counter in
     * S-mode.
     */
    if (current_board && current_board->vdso_user_timer_unreliable)
        return 0;
    return g_vdso_pages ? (vaddr_t)A20_VDSO_VA : 0;
#endif
}

static void vdso_append_vma(mm_seg_t **list, mm_seg_t *newv)
{
    mm_seg_t **pp = list;
    mm_seg_t *prev = NULL;
    while (*pp && (*pp)->start < newv->start) {
        prev = *pp;
        pp = &(*pp)->next;
    }
    newv->next = *pp;
    newv->prev = prev;
    if (*pp) (*pp)->prev = newv;
    *pp = newv;

    /* Give the mapping a segment too.  This is a private re-implementation of
     * mm_insert_vma's linking, so it does not pick up the node-entry annotation
     * that lives there.
     *
     * It has to be linked here rather than by calling mm_insert_vma(), because
     * this same helper also links into the exec-time image list, which is not
     * an mm and has no index to invalidate.
     *
     * No annotation either: these are VM_PFNMAP with no backing object, and
     * the node-entry index is only for dispatchable kinds. */
}

/*
 * vdso_map_image — map the vDSO/vvar frames into @pgdir and append the
 * VMAs to @list.  The caller serializes the list (mm->lock, or the
 * exec-time image list which is not yet shared).
 */
static int vdso_map_image_out(pt_root_t *pgdir, mm_seg_t **list,
                              mm_seg_t **code_out, mm_seg_t **data_out)
{
    if (!pgdir || !list || !g_vdso_pages || !g_vvar)
        return -1;

    pte_t code_f = PTE_V | PTE_U | PTE_R | PTE_X | PTE_A | PTE_LEAF;
    pte_t data_f = PTE_V | PTE_U | PTE_R | PTE_A | PTE_LEAF;

    for (uint32_t i = 0; i < g_vdso_pages; i++) {
        if (pt_map(pgdir, A20_VDSO_VA + (vaddr_t)i * PAGE_SIZE,
                   pfn_to_phys(g_vdso_pfn[i]), code_f) < 0)
            return -1;
    }
    if (pt_map(pgdir, A20_VVAR_VA, pfn_to_phys(g_vvar_pfn), data_f) < 0)
        return -1;

    mm_seg_t *code = mm_seg_new();
    mm_seg_t *data = mm_seg_new();
    if (!code || !data) {
        kfree(code);
        kfree(data);
        return -1;
    }
    code->start = A20_VDSO_VA;
    code->end = A20_VDSO_VA + (vaddr_t)g_vdso_pages * PAGE_SIZE;
    code->vm_flags = VM_READ | VM_EXEC | VM_SHARED | VM_PFNMAP | VM_DONTFORK;
    code->max_prot = PROT_READ | PROT_EXEC;
    data->start = A20_VVAR_VA;
    data->end = A20_VVAR_VA + PAGE_SIZE;
    data->vm_flags = VM_READ | VM_SHARED | VM_PFNMAP | VM_DONTFORK;
    data->max_prot = PROT_READ;
    vdso_append_vma(list, code);
    vdso_append_vma(list, data);
    if (code_out)
        *code_out = code;
    if (data_out)
        *data_out = data;
    return 0;
}

int vdso_map_image(pt_root_t *pgdir, mm_seg_t **list)
{
    return vdso_map_image_out(pgdir, list, NULL, NULL);
}

static int vdso_map_mm(mm_struct_t *mm)
{
    if (!mm)
        return -1;
    uint64_t flags = spin_lock_irqsave(&mm->lock);
    mm_seg_t *code = NULL;
    mm_seg_t *data = NULL;
    int r = vdso_map_image_out(mm->pgdir, &mm->mmap, &code, &data);
    if (r == 0) {
        if (mm->seg_index_state == MM_SEG_INDEX_VALID) {
            mm_seg_index_insert_vma(mm, code);
            mm_seg_index_insert_vma(mm, data);
        } else {
            mm_seg_index_invalidate(mm);
        }
        mm->has_vdso = 1;
    }
    spin_unlock_irqrestore(&mm->lock, flags);
    return r;
}

int vdso_exec_map(mm_struct_t *mm)
{
    int r = vdso_map_mm(mm);
    if (r < 0)
        klog_event(KLOG_ERR, NULL, "vdso: exec map failed\n");
    return r;
}

int vdso_fork_map(mm_struct_t *child_mm)
{
    /* Called from mm_fork; frames are global and never freed, so this
     * cannot fail for lack of the pages themselves. */
    return vdso_map_mm(child_mm);
}

#endif /* ARCH_HAS_VDSO */
