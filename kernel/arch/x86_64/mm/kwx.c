/*
 * A20OS x86_64 — kernel's own W^X (KXAN)
 *
 * At boot, entry.S maps physical 0..4 GiB with 2 MiB leaves under
 * boot_pdpt_hh (RWX; EFER.NXE is turned on by trap_init). This
 * file runs after mm_init() (arch_kernel_wx_finalize, from kernel_main, still
 * in the BSP single-core stage) and refines them into:
 *
 *   - the 1 GiB slot intersecting RAM becomes 2 MiB NX blocks in a PD;
 *     boot_pdpt_hh is shared with all process page tables via PML4[256], so
 *     later modifications reach every address space.  The 2 MiB block holding
 *     the kernel image is split into 4 KiB PT pages per segment (.text ROX,
 *     .rodata RO+NX, .data/.bss RW+NX); MMIO/PCD slots only get the NX bit.
 *
 * The identity mapping (PML4[0]) is not handled here: the AP trampoline still
 * fetches through it before the 64-bit entry, and the existing
 * arch_unmap_boot_identity() already clears it after smp_boot_secondaries.
 *
 * drvmod modules execute through the direct map: arch_kwx_module_protect()
 * splits the module pages into 4 KiB, text=RX, data=RW+NX, restored on unload.
 */

#include "core/arch.h"
#include "core/stdio.h"
#include "core/panic.h"
#include "core/string.h"
#include "core/smp.h"
#include "mm/mm.h"
#include "mm/frame.h"
#include "platform.h"

extern char __text_start[], __rodata_start[], __data_start[], _bss_end[];
extern uint64_t boot_pdpt_hh[512];  /* entry.S, hung under PML4[256] */

#define X86_GIGA_SIZE   (1UL << 30)
#define X86_EFER        0xC0000080U
#define X86_EFER_NXE    (1ULL << 11)

/* the shared PD covering va (its 1 GiB slot must be downgraded already) */
static uint64_t *x86_kwx_pd(vaddr_t va)
{
    uint64_t e = boot_pdpt_hh[arch_pt_vpn(va, 2)];
    if (!(e & PTE_V) || (e & PTE_PS))
        return NULL;
    return arch_pte_to_ptr(e);
}

/* ensure the 2 MiB block holding va is split into 4 KiB; PT or NULL */
static uint64_t *x86_kwx_split_pmd(vaddr_t va)
{
    uint64_t *pd = x86_kwx_pd(va);
    if (!pd) {
        klog_event(KLOG_ERR, "KWX", "split_pmd: no PD for va=0x%lx vpn2=%u pdpt=0x%lx\n",
                   (unsigned long)va, arch_pt_vpn(va, 2),
                   (unsigned long)boot_pdpt_hh[arch_pt_vpn(va, 2)]);
        return NULL;
    }
    uint64_t *slot = &pd[arch_pt_vpn(va, 1)];
    uint64_t e = *slot;
    if ((e & PTE_V) && !(e & PTE_PS))
        return arch_pte_to_ptr(e);
    if (!(e & PTE_V)) {
        klog_event(KLOG_ERR, "KWX", "split_pmd: hole at va=0x%lx vpn1=%u pmd=0x%lx\n",
                   (unsigned long)va, arch_pt_vpn(va, 1), (unsigned long)e);
        return NULL;
    }
    uint64_t *pt = frame_alloc();
    if (!pt) {
        klog_event(KLOG_ERR, "KWX", "split_pmd: frame_alloc failed for va=0x%lx pmd=0x%lx\n",
                   (unsigned long)va, (unsigned long)e);
        return NULL;
    }
    paddr_t base = arch_pte_addr(e);
    for (int i = 0; i < 512; i++)
        pt[i] = arch_pte_leaf(base + (paddr_t)i * PAGE_SIZE, PTE_R | PTE_W);
    *slot = ((uint64_t)(uintptr_t)pt - PAGE_OFFSET) | PTE_V | PTE_W;
    return pt;
}

static int x86_kwx_set_pages(paddr_t pa, size_t size, pte_t flags)
{
    for (paddr_t p = pa; p < pa + size; p += PAGE_SIZE) {
        vaddr_t va = p + PAGE_OFFSET;
        uint64_t *pt = x86_kwx_split_pmd(va);
        if (!pt)
            return -ENOMEM;
        pt[arch_pt_vpn(va, 0)] = arch_pte_leaf(p, flags);
    }
    return 0;
}

static void x86_kwx_flush_all(void)
{
    arch_tlb_flush();
    if (smp_remote_tlb_flush_supported()) {
        uint32_t self = 1U << cpu_current_id();
        uint32_t targets = smp_online_cpu_mask() & ~self;
        if (targets && smp_remote_tlb_flush(targets, 0, 0) < 0)
            panic("kwx: remote TLB flush failed");
    }
}

int arch_kwx_module_protect(paddr_t base_pa, size_t exec_bytes,
                            size_t total_bytes)
{
    size_t exec_size = ROUND_UP(exec_bytes, PAGE_SIZE);
    size_t total_size = ROUND_UP(total_bytes, PAGE_SIZE);
    if (exec_size > total_size)
        return -EINVAL;
    /* Prepare every page-table block before changing any permissions.
     * A later allocation failure must leave the image RW+NX. */
    paddr_t end = base_pa + total_size;
    for (paddr_t block = ROUND_DOWN(base_pa, PMD_SIZE); block < end; block += PMD_SIZE) {
        if (!x86_kwx_split_pmd(block + PAGE_OFFSET))
            return -ENOMEM;
    }
    if (x86_kwx_set_pages(base_pa, exec_size, PTE_R | PTE_X) < 0)
        return -ENOMEM;
    if (x86_kwx_set_pages(base_pa + exec_size, total_size - exec_size,
                          PTE_R | PTE_W) < 0)
        return -ENOMEM;
    x86_kwx_flush_all();
    return 0;
}

int arch_kwx_module_unprotect(paddr_t base_pa, size_t total_bytes)
{
    int ret = x86_kwx_set_pages(base_pa, ROUND_UP(total_bytes, PAGE_SIZE),
                                PTE_R | PTE_W);
    x86_kwx_flush_all();
    return ret;
}

void arch_kernel_wx_finalize(void)
{
    /* trap_init() already enabled NXE on the BSP; double-check it here, since
     * this function first writes the NX bit into the boot huge pages. */
    uint64_t efer = rdmsr(X86_EFER);
    if (!(efer & X86_EFER_NXE))
        wrmsr(X86_EFER, efer | X86_EFER_NXE);

    vaddr_t ro_start   = (vaddr_t)(uintptr_t)__rodata_start;
    vaddr_t data_start = (vaddr_t)(uintptr_t)__data_start;
    vaddr_t img_start  = (vaddr_t)(uintptr_t)__text_start;
    vaddr_t img_end    = (vaddr_t)ROUND_UP((uintptr_t)_bss_end, PAGE_SIZE);

    /* 高半区 1 GiB 大页逐槽位重建：新 PD（连同内核映像块的 PT 拆分）先在
     * 旁路构建完整，再用一次写入替换 PDPT 项。整个过程中现有映射始终
     * 有效——若先装 NX 大页再拆块，TLB miss 会在 NX 的 .text 上取指
     * 故障，trap 处理程序同样 NX，直接三连环复位。 */
    /* RAM slots need leaf-level NX so module text can later be protected
     * at 4 KiB granularity, including firmware's partial 2 MiB blocks. */
    for (int slot = 0; slot < (int)(X86_HIGH_RAM_MAP_END >> 30); slot++) {
        uint64_t e = boot_pdpt_hh[slot];
        if (!(e & PTE_V))
            continue;
        uint64_t *old_pd = (e & PTE_PS) ? NULL :
            (uint64_t *)(uintptr_t)((e & ~0xfffULL & ~PTE_NX) + PAGE_OFFSET);
        paddr_t base = (paddr_t)slot * X86_GIGA_SIZE;
        int covers_ram = (slot == 0);   /* slot 0 holds the image; must downgrade */
        size_t nranges = arch_ram_range_count();
        for (size_t r = 0; r < nranges && !covers_ram; r++) {
            paddr_t rb = 0, re = 0;
            if (arch_ram_range(r, &rb, &re) == 0 &&
                base < re && base + X86_GIGA_SIZE > rb)
                covers_ram = 1;
        }
        if (!covers_ram) {
            if (old_pd) {
                for (int i = 0; i < 512; i++)
                    old_pd[i] |= PTE_NX;
            } else {
                boot_pdpt_hh[slot] = e | PTE_NX;
            }
            continue;
        }

        uint64_t *pd = frame_alloc();
        if (!pd)
            panic("kwx: cannot allocate PD");
        for (int i = 0; i < 512; i++) {
            uint64_t leaf = old_pd ? old_pd[i] :
                (base + (paddr_t)i * PMD_SIZE) | (e & 0xFFFUL);
            if ((leaf & (PTE_V | PTE_PS)) == PTE_V) {
                uint64_t *pt = arch_pte_to_ptr(leaf);
                for (int j = 0; j < 512; j++)
                    if (pt[j] & PTE_V)
                        pt[j] |= PTE_NX;
                pd[i] = leaf;
            } else {
                pd[i] = (leaf & PTE_V) ? leaf | PTE_NX : 0;
            }
        }

        /* the image's 2 MiB block in this slot, linked in once its PT is built */
        for (vaddr_t blk = ROUND_DOWN(img_start, PMD_SIZE); blk < img_end;
             blk += PMD_SIZE) {
            if (arch_pt_vpn(blk, 2) != slot)
                continue;
            uint64_t *pt = frame_alloc();
            if (!pt)
                panic("kwx: cannot allocate PT");
            paddr_t blk_pa = va_to_pa((void *)blk);
            for (int i = 0; i < 512; i++) {
                vaddr_t va = blk + (vaddr_t)i * PAGE_SIZE;
                pte_t flags = PTE_R | PTE_W;
                if (va >= img_start && va < img_end) {
                    if (va < ro_start)
                        flags = PTE_R | PTE_X;
                    else if (va < data_start)
                        flags = PTE_R;
                }
                pt[i] = arch_pte_leaf(blk_pa + (paddr_t)i * PAGE_SIZE,
                                      flags);
            }
            pd[arch_pt_vpn(blk, 1)] =
                ((uint64_t)(uintptr_t)pt - PAGE_OFFSET) | PTE_V | PTE_W;
        }

        /* the table is complete; switch over with a single write. */
        boot_pdpt_hh[slot] = ((uint64_t)(uintptr_t)pd - PAGE_OFFSET) |
                             PTE_V | PTE_W;
    }

    arch_tlb_flush();

    /* Self-check: query the page tables for the permissions of critical pages. */
    mm_leaf_info_t li;
    int ok = mm_query_leaf(boot_pgdir, img_start, &li) &&
             (li.flags & PTE_X) && !(li.flags & PTE_W);
    ok = ok && mm_query_leaf(boot_pgdir, ro_start, &li) &&
         !(li.flags & (PTE_W | PTE_X));
    ok = ok && mm_query_leaf(boot_pgdir, data_start, &li) &&
         (li.flags & PTE_W) && !(li.flags & PTE_X);
    ok = ok && mm_query_leaf(boot_pgdir, img_end, &li) &&
         (li.flags & PTE_W) && !(li.flags & PTE_X);
    if (!ok)
        panic("kwx: x86_64 kernel image permission self-check failed");
    printf("[KXAN] x86_64: text=ROX rodata=RO data=RW+NX dmap=NX "
           "(image 0x%lx..0x%lx)\n",
           (unsigned long)img_start, (unsigned long)img_end);
}
