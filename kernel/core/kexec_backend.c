#include "core/kexec_backend.h"

#include "boot/context.h"
#include "core/defs.h"
#include "core/fdt_view.h"
#include "core/klog.h"
#include "core/smp.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/timer.h"
#include "mm/frame.h"
#include "mm/mm.h"
#include "proc/proc.h"

struct kexec_source_chain {
    struct kexec_source_chain *next;
    uint8_t data[PAGE_SIZE - sizeof(void *)];
};

static pfn_t g_staged_fdt_pfn = PFN_NONE;
static int g_staged_fdt_order = 0;
static uint64_t g_staged_fdt_pa = 0;

static int ranges_overlap(uint64_t a, uint64_t asz, uint64_t b, uint64_t bsz)
{
    uint64_t aend;
    uint64_t bend;
    if (!asz || !bsz)
        return 0;
    if (__builtin_add_overflow(a, asz, &aend) ||
        __builtin_add_overflow(b, bsz, &bend))
        return 1;
    return a < bend && b < aend;
}

static int destination_ram_ok(uint64_t address, uint64_t size)
{
    if (!size)
        return 1;
    uint64_t end;
    if (__builtin_add_overflow(address, size, &end) || end == address)
        return 0;
    const pfa_range_t *first = pfa_range_for_pa(address);
    const pfa_range_t *last = pfa_range_for_pa(end - 1);
    return first && first == last && address >= first->base && end <= first->end;
}

static int destination_sources_ok(const a20_elf_kexec_ledger_t *image,
                                  uint64_t destination, uint64_t size,
                                  uint64_t control_pa)
{
    const boot_context_t *boot = boot_context_get();
    if (boot && ranges_overlap(destination, size, boot->fdt_physical,
                               boot->fdt_available))
        return 0;
    if (g_staged_fdt_pa &&
        ranges_overlap(destination, size, g_staged_fdt_pa,
                       (uint64_t)PAGE_SIZE << g_staged_fdt_order))
        return 0;
    if (ranges_overlap(destination, size, control_pa, PAGE_SIZE))
        return 0;
    for (uint32_t i = 0; i < image->nr; i++) {
        const struct kexec_source_chain *chain =
            (const void *)(uintptr_t)image->seg[i].pages;
        uint64_t remaining = image->seg[i].pages_bytes;
        while (chain && remaining) {
            uint64_t pa = (uint64_t)va_to_pa(chain);
            if (ranges_overlap(destination, size, pa, PAGE_SIZE))
                return 0;
            chain = chain->next;
            remaining = remaining > PAGE_SIZE - sizeof(void *)
                        ? remaining - (PAGE_SIZE - sizeof(void *)) : 0;
        }
        if (remaining)
            return 0;
    }
    return 1;
}

int kexec_handoff_build(const a20_elf_kexec_ledger_t *image,
                        kexec_handoff_t *control, uint64_t control_pa,
                        uint64_t boot_arg0, uint64_t boot_arg1)
{
    if (!image || !control || image->state != A20_ELF_KX_LOADED || !image->nr ||
        image->nr > KEXEC_MAX_SEGMENTS || image->nstaged != image->nr ||
        (image->entry & 1))
        return -ENOEXEC;
    memset(control, 0, sizeof(*control));
    control->entry = image->entry;
    control->boot_arg0 = boot_arg0;
    control->boot_arg1 = boot_arg1;
    control->nr = image->nr;
    for (uint32_t i = 0; i < image->nr; i++) {
        const a20_elf_kexec_slot_t *slot = &image->seg[i];
        if (slot->bufsz > slot->memsz || slot->pages_bytes != slot->memsz ||
            !destination_ram_ok(slot->mem, slot->memsz) ||
            !destination_sources_ok(image, slot->mem, slot->memsz, control_pa))
            return -EADDRNOTAVAIL;
        uint64_t bytes = 0;
        const struct kexec_source_chain *chain =
            (const void *)(uintptr_t)slot->pages;
        while (bytes < slot->memsz) {
            if (!chain)
                return -EIO;
            chain = chain->next;
            bytes += PAGE_SIZE - sizeof(void *);
        }
        control->seg[i].pages = slot->pages
                                ? (uint64_t)va_to_pa((const void *)(uintptr_t)slot->pages) : 0;
        control->seg[i].mem = slot->mem;
        control->seg[i].bufsz = slot->bufsz;
        control->seg[i].memsz = slot->memsz;
    }
    return 0;
}

int kexec_bind_boot_cpu(uint32_t *saved_affinity, int *changed)
{
    if (!saved_affinity || !changed)
        return -EINVAL;
    *changed = 0;
    task_t *task = proc_current();
    if (!task)
        return -ESRCH;
    if (task->cpus_allowed != 1U) {
        *saved_affinity = task->cpus_allowed;
        proc_sched_config_t config = {
            .fields = PROC_SCHED_AFFINITY,
            .affinity = 1U,
        };
        int rc = proc_sched_set(task, &config);
        if (rc < 0)
            return rc;
        *changed = 1;
    }
    if (arch_current_cpu_id() == 0)
        return 0;
    uint64_t start = timer_get_ticks();
    while (arch_current_cpu_id() != 0) {
        sched();
        if (arch_current_cpu_id() == 0)
            return 0;
        if (timer_get_ticks() - start > 5ULL * TICKS_PER_SEC)
            return -EBUSY;
        arch_cpu_relax();
    }
    return 0;
}

void kexec_restore_affinity(uint32_t saved_affinity, int changed)
{
    if (!changed)
        return;
    proc_sched_config_t config = {
        .fields = PROC_SCHED_AFFINITY,
        .affinity = saved_affinity,
    };
    (void)proc_sched_set(proc_current(), &config);
    sched();
}

void kexec_fdt_release(void)
{
    if (g_staged_fdt_pfn != PFN_NONE) {
        pfa_free(g_staged_fdt_pfn, g_staged_fdt_order);
        g_staged_fdt_pfn = PFN_NONE;
        g_staged_fdt_order = 0;
        g_staged_fdt_pa = 0;
    }
}

static int fdt_block_overlaps_image(const a20_elf_kexec_ledger_t *image,
                                    uint64_t pa, uint64_t size)
{
    for (uint32_t i = 0; i < image->nr; i++) {
        if (ranges_overlap(image->seg[i].mem, image->seg[i].memsz, pa, size))
            return 1;
    }
    return 0;
}

int kexec_fdt_stage(const a20_elf_kexec_ledger_t *image,
                    uint64_t orig_dtb_pa, uint64_t max_pa,
                    uint64_t *out_dtb_pa, void **out_va, size_t *out_size)
{
    if (!image || !out_dtb_pa)
        return -EINVAL;
    kexec_fdt_release();
    *out_dtb_pa = orig_dtb_pa;
    if (out_va)
        *out_va = NULL;
    if (out_size)
        *out_size = 0;

    const char *cmd = kexec_cmdline_get();
    if (!cmd)
        return 0;

    const boot_context_t *boot = boot_context_get();
    if (!orig_dtb_pa || !boot || !boot->fdt || boot->fdt_available < 40U)
        return -EINVAL;

    uint32_t fdt_total = fdt_u32((const uint8_t *)boot->fdt + 4);
    if (fdt_total < 40U || fdt_total > boot->fdt_available)
        return -EINVAL;

    size_t cmd_len = strlen(cmd);
    if (fdt_total > SIZE_MAX - cmd_len - 128U)
        return -E2BIG;
    size_t need = (size_t)fdt_total + cmd_len + 128U;

    int order = 0;
    while (order <= MAX_ORDER && ((size_t)PAGE_SIZE << order) < need)
        order++;
    if (order > MAX_ORDER)
        return -E2BIG;

    uint64_t max_addr = max_pa ? (max_pa - 1ULL) : UINT64_MAX;
    for (int retry = 0; retry < 2 && order <= MAX_ORDER; retry++, order++) {
        size_t cap = (size_t)PAGE_SIZE << order;
        pfn_t stash[64];
        unsigned nstash = 0;
        pfn_t picked = PFN_NONE;

        for (unsigned attempt = 0; attempt < 64; attempt++) {
            pfn_t pfn = pfa_alloc_max(order, max_addr);
            if (pfn == PFN_NONE)
                break;
            uint64_t pa = pfn_to_phys(pfn);
            if (!fdt_block_overlaps_image(image, pa, (uint64_t)cap)) {
                picked = pfn;
                break;
            }
            if (nstash < ARRAY_SIZE(stash)) {
                stash[nstash++] = pfn;
            } else {
                pfa_free(pfn, order);
                break;
            }
        }
        for (unsigned i = 0; i < nstash; i++)
            pfa_free(stash[i], order);
        if (picked == PFN_NONE)
            return -ENOMEM;

        void *dst_va = pfn_to_virt(picked);
        size_t patched_sz = 0;
        int rc = kexec_fdt_patch_bootargs(boot->fdt, boot->fdt_available, cmd,
                                          dst_va, cap, &patched_sz);
        if (rc == -ENOSPC) {
            pfa_free(picked, order);
            continue;
        }
        if (rc < 0) {
            pfa_free(picked, order);
            return rc;
        }

        uint64_t pa = pfn_to_phys(picked);
        g_staged_fdt_pfn = picked;
        g_staged_fdt_order = order;
        g_staged_fdt_pa = pa;
        *out_dtb_pa = pa;
        if (out_va)
            *out_va = dst_va;
        if (out_size)
            *out_size = patched_sz;
        klog_event(KLOG_INFO, "KEXEC", "fdt cmdline='%s' pa=0x%lx size=%lu\n",
                   cmd, (unsigned long)pa, (unsigned long)patched_sz);
        return 0;
    }
    return -E2BIG;
}
