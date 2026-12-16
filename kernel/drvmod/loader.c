/*
 * A20OS kernel driver modules — ELF loader (multi-architecture).
 *
 * Loads a driver module (ELF relocatable object, ET_REL) into the kernel
 * direct map and resolves its external symbols against the driver
 * framework export table ONLY (symbol whitelist).  Instruction encodings,
 * veneers, and paired relocations are supplied by kernel/arch/common.
 *
 * Every pointer derived from the module file (section table, symbol table,
 * string tables, relocation entries) is bounds-checked against the file
 * buffer before use; a malformed module is rejected instead of corrupting
 * the kernel heap.
 */

#include "drvmod/drvmod.h"
#include "drvmod/reloc.h"
#include "drvmod/export.h"
#include "drvmod/lifecycle.h"
#include "drvmod/unload_policy.h"

#include "core/klog.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/panic.h"
#include "fs/vfs.h"
#include "drivers/core/driver_core.h"
#include "mm/frame.h"
#include "mm/mm.h"
#include "mm/slab.h"

#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define SHN_XINDEX 0xFFFF

enum drvmod_state {
    DRVMOD_LOADED,
    DRVMOD_STARTING,
    DRVMOD_ACTIVE,
    DRVMOD_FAILED,
    DRVMOD_WITHDRAWING,
    DRVMOD_RETIRING,
};

struct drvmod_driver_link {
    driver_t *drv;
    struct drvmod_driver_link *next;
};

typedef struct drv_module {
    struct drv_module *next;
    struct drvmod_registration *registrations;
    struct drvmod_driver_link *drivers;
    int id;
    int entry_status;
    enum drvmod_state state;
    bool unloadable;
    bool withdrawing;
    char name[DRV_MOD_MAX_NAME];
    char package[sizeof(((a20_driver_descriptor_t *)0)->name)];
    uintptr_t base;         /* load address */
    uintptr_t entry;        /* DriverEntry address */
    size_t total_size;
    pfn_t alloc_pfn;
    uint32_t alloc_order;
} drv_module_t;

/* Membership, registration ownership and callbacks share lifecycle ordering
 * with driver_register/unregister. IDs are never reused during a boot. */
static drv_module_t *drv_modules;
static int next_module_id;
static drv_module_t *starting_module;

/* Driver-core ownership hooks.  driver_register() calls these while
 * DriverEntry() is running, so a later drvmod_unload() can withdraw every
 * unified driver_t the module installed before reclaiming its image. */
void *drvmod_current_module(void)
{
    return starting_module;
}

int drvmod_track_driver(driver_t *drv)
{
    if (!drv)
        return -EINVAL;
    if (!starting_module)
        return 0;
    if (starting_module->state != DRVMOD_STARTING || drv->module)
        return -EBUSY;
    struct drvmod_driver_link *link = kmalloc(sizeof(*link));
    if (!link)
        return -ENOMEM;
    link->drv = drv;
    link->next = starting_module->drivers;
    starting_module->drivers = link;
    drv->module = starting_module;
    return 0;
}

void drvmod_untrack_driver(driver_t *drv)
{
    if (!drv || !drv->module)
        return;
    drv_module_t *m = drv->module;
    for (struct drvmod_driver_link **at = &m->drivers; *at;
         at = &(*at)->next) {
        if ((*at)->drv != drv)
            continue;
        struct drvmod_driver_link *dead = *at;
        *at = dead->next;
        kfree(dead);
        break;
    }
    drv->module = NULL;
}

int drvmod_track_registration(const void *spec, size_t bytes,
                               struct drvmod_registration *registration)
{
    uintptr_t address = (uintptr_t)spec;
    for (drv_module_t *m = drv_modules; m; m = m->next) {
        if (!m->unloadable || address < m->base || address - m->base >= m->total_size)
            continue;
        if (m != starting_module || m->state != DRVMOD_STARTING)
            return -EBUSY;
        if (bytes > m->total_size - (address - m->base))
            return -EINVAL;
        registration->owner = m;
        registration->next = m->registrations;
        m->registrations = registration;
        return 0;
    }
    return starting_module && starting_module->unloadable ? -EINVAL : 0;
}

void drvmod_untrack_registration(struct drvmod_registration *registration)
{
    if (!registration->owner)
        return;
    struct drvmod_registration **link = &registration->owner->registrations;
    while (*link && *link != registration)
        link = &(*link)->next;
    if (*link)
        *link = registration->next;
    registration->next = NULL;
    registration->owner = NULL;
}

bool drvmod_registration_admits_probe(const struct drvmod_registration *registration)
{
    return !registration->owner || registration->owner->state == DRVMOD_ACTIVE ||
           registration->owner->state == DRVMOD_STARTING;
}

static bool drvmod_managed_import(const char *name)
{
    /* Each import either executes synchronously or installs a registration
     * that the module/device teardown owns. */
    static const char *const imports[] = {
        "memset", "memcpy", "memmove", "memcmp", "strlen",
        "drv_alloc", "drv_free", "drv_log", "drv_udelay", "drv_mdelay", "drv_clock_ticks",
        "klog_event_write",
        "drv_sdk_register_v1", "drv_sdk_unregister_v1", "drv_sdk_register_v2",
        "drv_sdk_dev_get_resource", "drv_sdk_dev_get_priv", "drv_sdk_dev_set_priv",
        "drv_sdk_dev_set_devfs_name", "drv_sdk_dev_name",
        "drv_device_set_devfs_name_indexed",
        "drv_sdk_dev_map_mmio", "drv_sdk_dev_request_irq",
        /* SDK v2 primitives.  Every handle they return is owned by the
         * caller, and the module's remove path/driver_unregister teardown
         * must release it before unload; the loader cannot inspect that
         * relation, so these names are the explicit managed contract. */
        "drv_sdk_v2_dma_domain_create", "drv_sdk_v2_dma_domain_create_direct",
        "drv_sdk_v2_dma_domain_destroy", "drv_sdk_v2_dma_map_pages",
        "drv_sdk_v2_dma_map_vmo", "drv_sdk_v2_dma_mapping_count",
        "drv_sdk_v2_dma_page_address", "drv_sdk_v2_dma_sync_for_device",
        "drv_sdk_v2_dma_sync_for_cpu", "drv_sdk_v2_dma_unmap",
        "drv_sdk_v2_dma_buffer_create", "drv_sdk_v2_dma_buffer_destroy",
        "drv_sdk_v2_dma_buffer_data", "drv_sdk_v2_dma_buffer_address",
        "drv_sdk_v2_dma_buffer_size", "drv_sdk_v2_irq_sync",
        "drv_sdk_v2_pci_read8", "drv_sdk_v2_pci_read16",
        "drv_sdk_v2_pci_read32", "drv_sdk_v2_pci_write16",
        "drv_sdk_v2_pci_write32", "drv_sdk_v2_pci_find_capability",
        "drv_sdk_v2_pci_msix_vectors_alloc", "drv_sdk_v2_pci_msix_release",
        "drv_sdk_v2_pci_msix_enable", "drv_sdk_v2_pci_msix_program",
        "drv_sdk_v2_pci_msix_commit", "drv_sdk_v2_pci_msix_disable",
        "drv_sdk_v2_workqueue_create", "drv_sdk_v2_work_create",
        "drv_sdk_v2_work_get", "drv_sdk_v2_work_put",
        "drv_sdk_v2_work_schedule", "drv_sdk_v2_work_cancel_sync",
        "drv_sdk_v2_workqueue_flush", "drv_sdk_v2_workqueue_destroy",
        "drv_sdk_v2_fence_create", "drv_sdk_v2_fence_get",
        "drv_sdk_v2_fence_put", "drv_sdk_v2_fence_signal",
        "drv_sdk_v2_fence_status", "drv_sdk_v2_fence_wait",
        "drv_sdk_v2_fence_watch_create", "drv_sdk_v2_fence_watch_remove",
        "drv_sdk_v2_register_display", "drv_sdk_v2_register_audio",
        "drv_sdk_v2_register_usb", "drv_sdk_v2_unregister_class",
        /* Generic subsystem handles own their provider/domain lifetime. */
        "clk_get", "clk_enable", "clk_disable", "clk_read", "clk_put",
        "clk_provider_register", "clk_provider_unregister",
        "reset_control_get", "reset_control_assert", "reset_control_deassert",
        "reset_control_status", "reset_control_put",
        "reset_controller_register", "reset_controller_unregister",
        "gpio_get", "gpio_get_value", "gpio_get_output", "gpio_set_value",
        "gpio_direction_input", "gpio_direction_output", "gpio_put",
        "gpio_chip_register", "gpio_chip_unregister",
        "pinctrl_get", "pinctrl_pin_read", "pinctrl_pin_write",
        "pinctrl_pin_update", "pinctrl_put",
        "pinctrl_controller_register", "pinctrl_controller_unregister",
        "iommu_stream_attach", "iommu_stream_activate", "iommu_stream_detach",
        "iommu_stream_fault_poll", "iommu_stream_dma_info",
        "iommu_stream_provider_register", "iommu_stream_provider_unregister",
    };
    for (size_t i = 0; i < sizeof(imports) / sizeof(imports[0]); i++)
        if (strcmp(imports[i], name) == 0)
            return true;
    return false;
}

#define SHT_PROGBITS 1
#define SHT_SYMTAB 2
#define SHT_NOBITS 8
#define SHT_RELA   4
#define SHF_ALLOC     0x2
#define SHF_EXECINSTR 0x4

/* ---- bounds helpers (all offsets are module-file or load-layout offsets) ---- */

static int drvmod_range_ok64(uint64_t off, uint64_t len, uint64_t cap)
{
    return off <= cap && len <= cap - off;
}

static int drvmod_range_ok32(uint32_t off, uint32_t len, uint32_t cap)
{
    return off <= cap && len <= cap - off;
}

/* Symbol name, validated against the string table size. */
static const char *drvmod_sym_name(const elf_sym_t *sym, const char *strtab,
                                   uint32_t strtab_size)
{
    if (!strtab || sym->st_name >= strtab_size)
        return NULL;
    const char *name = strtab + sym->st_name;
    return memchr(name, '\0', strtab_size - sym->st_name) ? name : NULL;
}

#define DRV_MOD_MAX_PLACED 8
#define DRV_MOD_MAX_RELA_SETS 8

static int drvmod_sec_lookup(const drvmod_secmap_t *map, uint32_t nmap,
                             uint32_t idx, uint32_t *load_off,
                             uint32_t *size)
{
    for (uint32_t i = 0; i < nmap; i++) {
        if (map[i].idx == idx) {
            if (load_off)
                *load_off = map[i].load_off;
            if (size)
                *size = map[i].size;
            return 0;
        }
    }
    return -1;
}

static uint32_t drvmod_order_for_bytes(size_t bytes)
{
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint32_t order = 0;
    while (((size_t)1 << order) < pages)
        order++;
    return order;
}

static void drvmod_free_pages(pfn_t pfn, uint32_t order)
{
    if (pfn != PFN_NONE)
        pfa_free(pfn, (int)order);
}

/* Optional architecture-owned allocator for memory outside the frame pool.
 * Return 1 when allocated, 0 to use the frame allocator, or a negative error. */
__attribute__((weak)) int arch_drvmod_alloc_reserved(uint32_t order,
                                                       uintptr_t *addr_out)
{
    (void)order;
    (void)addr_out;
    return 0;
}

__attribute__((weak)) void arch_drvmod_free_reserved(uintptr_t addr,
                                                       uint32_t order)
{
    (void)addr;
    (void)order;
}

static void drvmod_free_image(uintptr_t base, pfn_t pfn, uint32_t order)
{
    if (pfn == PFN_NONE)
        arch_drvmod_free_reserved(base, order);
    else
        drvmod_free_pages(pfn, order);
}

/* Resolve a relocation symbol to its final address.  Returns 0 on success;
 * on failure *err is set and the result must not be used. */
int drvmod_sym_addr(const elf_sym_t *sym, const char *strtab,
                           uint32_t strtab_size, const drvmod_secmap_t *map,
                           uint32_t nmap, uintptr_t load_base,
                           uintptr_t *out)
{
    if (sym->st_shndx == 0) {
        /* External symbols must be on a framework, runtime, or arch export table. */
        const char *nm = drvmod_sym_name(sym, strtab, strtab_size);
        const void *addr = drv_export_resolve(nm);
        if (!addr) {
            printf("[DRVMOD] unresolved symbol '%s'\n", nm ? nm : "?");
            return -1;
        }
        *out = (uintptr_t)addr;
        return 0;
    }
    uint32_t soff, sec_size;
    if (drvmod_sec_lookup(map, nmap, sym->st_shndx, &soff, &sec_size) < 0) {
        /* Symbol in a section we do not place (e.g. .debug): it has no
         * runtime address.  Referencing it is a module error. */
        printf("[DRVMOD] symbol in unplaced section %u\n", sym->st_shndx);
        return -1;
    }
    if (sym->st_value >= sec_size) {
        printf("[DRVMOD] symbol value 0x%lx outside section %u\n",
             (unsigned long)sym->st_value, sym->st_shndx);
        return -1;
    }
    *out = load_base + soff + sym->st_value;
    return 0;
}


typedef struct {
    uint32_t target_sec;
    elf_rela_t *rela;
    uint32_t nrela;
} drvmod_rela_set_t;

typedef struct {
    char *buf;
    size_t got;
    pfn_t buf_pfn;
    uint32_t buf_order;
    uint32_t machine;
    const arch_module_format_t *format;
    elf_shdr_t *shdrs;
    uint32_t nshdrs;
    const char *shstr;
    uint32_t shstr_size;
    const a20_driver_descriptor_t *descriptor;
    bool unloadable;
    elf_sym_t *syms;
    uint32_t nsyms;
    const char *strtab;
    uint32_t strtab_size;
    drvmod_secmap_t secmap[DRV_MOD_MAX_PLACED];
    uint32_t nmap;
    drvmod_rela_set_t rela_sets[DRV_MOD_MAX_RELA_SETS];
    uint32_t nrela_sets;
    elf_rela_t *rela_text;
    uint32_t nrela_text;
    uint32_t text_size;
    uint32_t text_region_size;
    uint32_t total_size;
    uint32_t *veneer_off;
    uint32_t *got_off;
} drvmod_load_ctx_t;

static void drvmod_ctx_cleanup(drvmod_load_ctx_t *ctx)
{
    kfree(ctx->veneer_off);
    kfree(ctx->got_off);
    drvmod_free_pages(ctx->buf_pfn, ctx->buf_order);
    ctx->veneer_off = NULL;
    ctx->got_off = NULL;
    ctx->buf_pfn = PFN_NONE;
}

static int drvmod_read_file(int fd, drvmod_load_ctx_t *ctx)
{
    /* Size the scratch buffer to this file. Parse only a complete read so
     * an oversized or concurrently truncated file cannot appear valid. */
    long file_size = vfs_lseek(fd, 0, SEEK_END);
    if (file_size < 0)
        return (int)file_size;
    if ((unsigned long)file_size > DRV_MOD_MAX_FILE_SIZE)
        return -E2BIG;
    if ((size_t)file_size < sizeof(elf_ehdr_t))
        return -ENOEXEC;
    if (vfs_lseek(fd, 0, SEEK_SET) < 0)
        return -EIO;

    ctx->buf_order = drvmod_order_for_bytes((size_t)file_size);
    ctx->buf_pfn = pfa_alloc((int)ctx->buf_order);
    if (ctx->buf_pfn == PFN_NONE)
        return -ENOMEM;
    ctx->buf = (char *)(PAGE_OFFSET + pfn_to_phys(ctx->buf_pfn));

    size_t got = 0;
    while (got < (size_t)file_size) {
        int n = vfs_read(fd, ctx->buf + got, (size_t)file_size - got);
        if (n <= 0)
            return n < 0 ? n : -EIO;
        got += (size_t)n;
    }
    char tail;
    int extra = vfs_read(fd, &tail, 1);
    if (extra != 0)
        return extra < 0 ? extra : -EIO;
    ctx->got = got;
    return 0;
}

static int drvmod_validate_descriptor(const char *name, drvmod_load_ctx_t *ctx)
{
    const a20_driver_descriptor_t *d = ctx->descriptor;
    /* ABI is reported apart from the rest so the two failures stay
     * distinguishable: a magic/version failure means the file is not a driver
     * package or is corrupt, an ABI failure means it is a driver package built
     * for a different kernel and has to be rebuilt. */
    if (d && !a20_driver_abi_supported(d->abi) &&
        d->magic == A20_DRIVER_DESCRIPTOR_MAGIC) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: driver ABI 0x%x, kernel expects %u, SDK v1 0x%x "
                   "or SDK v2 0x%x -- rebuild the module against this kernel\n",
                   name, d->abi, A20_DRIVER_ABI, A20_DRIVER_ABI_SDK_V1,
                   A20_DRIVER_ABI_SDK_V2);
        return -ENOEXEC;
    }
    if (!d || !a20_driver_descriptor_sane(d) ||
        !memchr(d->name, '\0', sizeof(d->name)) ||
        d->placement != A20_DRIVER_PLACEMENT_KERNEL_MODULE ||
        d->type < A20_DRIVER_TYPE_RTC || d->type > A20_DRIVER_TYPE_CHAR) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: missing or invalid kernel driver descriptor\n", name);
        return -ENOEXEC;
    }
    ctx->unloadable = (d->flags & A20_DRIVER_FLAG_UNLOADABLE) != 0;
    if (ctx->unloadable && d->abi != A20_DRIVER_ABI_SDK_V1 &&
        d->abi != A20_DRIVER_ABI_SDK_V2)
        return -EOPNOTSUPP;
    for (const drv_module_t *m = drv_modules; m; m = m->next)
        if (strcmp(m->package, d->name) == 0)
            return -EEXIST;
    return 0;
}

static int drvmod_validate_section_table(const char *name, drvmod_load_ctx_t *ctx)
{
    for (uint32_t i = 0; i < ctx->nshdrs; i++) {
        elf_shdr_t *sh = &ctx->shdrs[i];
        if (sh->sh_name >= ctx->shstr_size ||
            !memchr(ctx->shstr + sh->sh_name, '\0', ctx->shstr_size - sh->sh_name)) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: bad section name offset %u\n", name, sh->sh_name);
            return -ENOEXEC;
        }
        if ((sh->sh_type == SHT_PROGBITS || sh->sh_type == SHT_SYMTAB ||
             sh->sh_type == SHT_RELA) &&
            !drvmod_range_ok64(sh->sh_offset, sh->sh_size, ctx->got)) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: section %u escapes file\n", name, i);
            return -ENOEXEC;
        }
        if (strcmp(ctx->shstr + sh->sh_name, ".a20drv") == 0) {
            if (ctx->descriptor || sh->sh_type != SHT_PROGBITS ||
                sh->sh_offset % __alignof__(a20_driver_descriptor_t) ||
                sh->sh_size != sizeof(*ctx->descriptor)) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: bad .a20drv section type=%u size=%llu want=%lu\n",
                           name, sh->sh_type, (unsigned long long)sh->sh_size,
                           sizeof(*ctx->descriptor));
                return -ENOEXEC;
            }
            ctx->descriptor = (const a20_driver_descriptor_t *)(ctx->buf + sh->sh_offset);
        }
    }
    return drvmod_validate_descriptor(name, ctx);
}

static int drvmod_validate_elf_headers(const char *name, drvmod_load_ctx_t *ctx)
{
    elf_ehdr_t *eh = (elf_ehdr_t *)ctx->buf;
    if (memcmp(eh->e_ident, "\x7f" "ELF", 4) != 0 ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_type != 1 /* ET_REL */ || eh->e_version != 1)
        return -ENOEXEC;

    ctx->machine = eh->e_machine;
    ctx->format = arch_module_format(ctx->machine);
    if (ctx->machine != ARCH_ELF_MACHINE || !ctx->format) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: unsupported machine %u\n", name, ctx->machine);
        return -ENOEXEC;
    }
    if (eh->e_shnum == 0 || eh->e_shnum >= SHN_XINDEX ||
        eh->e_shentsize != sizeof(elf_shdr_t) ||
        eh->e_shoff % __alignof__(elf_shdr_t) ||
        !drvmod_range_ok64(eh->e_shoff, (uint64_t)eh->e_shnum * sizeof(elf_shdr_t), ctx->got) ||
        eh->e_shstrndx >= eh->e_shnum)
        return -ENOEXEC;

    ctx->nshdrs = eh->e_shnum;
    ctx->shdrs = (elf_shdr_t *)(ctx->buf + eh->e_shoff);
    elf_shdr_t *shstr_sh = &ctx->shdrs[eh->e_shstrndx];
    if (!drvmod_range_ok64(shstr_sh->sh_offset, shstr_sh->sh_size, ctx->got)) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: shstr escapes file\n", name);
        return -ENOEXEC;
    }
    ctx->shstr = (const char *)(ctx->buf + shstr_sh->sh_offset);
    ctx->shstr_size = (uint32_t)shstr_sh->sh_size;
    return drvmod_validate_section_table(name, ctx);
}

static bool drvmod_is_data_section(const elf_shdr_t *sh, const char *n)
{
    return (sh->sh_flags & SHF_ALLOC) && !(sh->sh_flags & SHF_EXECINSTR) &&
           (sh->sh_type == SHT_PROGBITS || sh->sh_type == SHT_NOBITS) &&
           strcmp(n, ".a20drv") != 0 && strcmp(n, ".a20drvid") != 0 &&
           strcmp(n, ".a20drvm") != 0 && strcmp(n, ".eh_frame") != 0;
}

static int drvmod_collect_one_section(const char *name, drvmod_load_ctx_t *ctx, uint32_t i)
{
    elf_shdr_t *sh = &ctx->shdrs[i];
    const char *n = ctx->shstr + sh->sh_name;
    if (strcmp(n, ".text") == 0) {
        if (ctx->text_size || sh->sh_type != SHT_PROGBITS || !sh->sh_size ||
            sh->sh_size > DRV_MOD_MAX_IMAGE_SIZE) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: .text type=%u\n", name, sh->sh_type);
            return -ENOEXEC;
        }
        if (ctx->nmap >= DRV_MOD_MAX_PLACED) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: too many loadable sections\n", name);
            return -ENOEXEC;
        }
        ctx->text_size = (uint32_t)sh->sh_size;
        ctx->secmap[ctx->nmap++] = (drvmod_secmap_t){ i, 0, (uint32_t)sh->sh_size };
    } else if (drvmod_is_data_section(sh, n)) {
        if (ctx->nmap >= DRV_MOD_MAX_PLACED) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: too many loadable sections\n", name);
            return -ENOEXEC;
        }
        if (sh->sh_size > DRV_MOD_MAX_IMAGE_SIZE ||
            sh->sh_addralign > DRV_MOD_MAX_IMAGE_SIZE ||
            (sh->sh_addralign & (sh->sh_addralign - 1))) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: invalid size or alignment for %s\n", name, n);
            return -ENOEXEC;
        }
        ctx->secmap[ctx->nmap++] = (drvmod_secmap_t){ i, 0, (uint32_t)sh->sh_size };
    } else if (sh->sh_type == SHT_SYMTAB) {
        if (ctx->syms || sh->sh_offset % __alignof__(elf_sym_t) ||
            sh->sh_size % sizeof(elf_sym_t) != 0 || sh->sh_link >= ctx->nshdrs) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: bad symtab size=%llu link=%u\n", name,
                       (unsigned long long)sh->sh_size, sh->sh_link);
            return -ENOEXEC;
        }
        elf_shdr_t *link_sh = &ctx->shdrs[sh->sh_link];
        if (!drvmod_range_ok64(link_sh->sh_offset, link_sh->sh_size, ctx->got))
            return -ENOEXEC;
        ctx->syms = (elf_sym_t *)(ctx->buf + sh->sh_offset);
        ctx->nsyms = (uint32_t)(sh->sh_size / sizeof(elf_sym_t));
        ctx->strtab = (const char *)(ctx->buf + link_sh->sh_offset);
        ctx->strtab_size = (uint32_t)link_sh->sh_size;
    } else if (sh->sh_type == SHT_RELA) {
        if (sh->sh_offset % __alignof__(elf_rela_t) ||
            sh->sh_size % sizeof(elf_rela_t) != 0 || sh->sh_info >= ctx->nshdrs) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: bad rela\n", name);
            return -ENOEXEC;
        }
        if (ctx->nrela_sets >= DRV_MOD_MAX_RELA_SETS) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: too many rela sections\n", name);
            return -ENOEXEC;
        }
        ctx->rela_sets[ctx->nrela_sets++] = (drvmod_rela_set_t){
            sh->sh_info, (elf_rela_t *)(ctx->buf + sh->sh_offset),
            (uint32_t)(sh->sh_size / sizeof(elf_rela_t)),
        };
    }
    return 0;
}

static int drvmod_collect_sections(const char *name, drvmod_load_ctx_t *ctx)
{
    for (uint32_t i = 0; i < ctx->nshdrs; i++) {
        int rc = drvmod_collect_one_section(name, ctx, i);
        if (rc < 0)
            return rc;
    }
    if (ctx->text_size == 0 || !ctx->syms || !ctx->strtab)
        return -ENOEXEC;
    if (ctx->unloadable) {
        for (uint32_t i = 1; i < ctx->nsyms; i++) {
            if (ctx->syms[i].st_shndx != 0)
                continue;
            const char *symbol = drvmod_sym_name(&ctx->syms[i], ctx->strtab, ctx->strtab_size);
            if (!symbol || !drvmod_managed_import(symbol)) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: import '%s' has no managed unload contract\n",
                           name, symbol ? symbol : "?");
                return -EOPNOTSUPP;
            }
        }
    }
    for (uint32_t i = 0; i < ctx->nrela_sets; i++) {
        uint32_t tidx = ctx->rela_sets[i].target_sec;
        if (tidx >= ctx->nshdrs || strcmp(ctx->shstr + ctx->shdrs[tidx].sh_name, ".text") != 0)
            continue;
        if (ctx->rela_text) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: multiple .text relocation sections\n", name);
            return -ENOEXEC;
        }
        ctx->rela_text = ctx->rela_sets[i].rela;
        ctx->nrela_text = ctx->rela_sets[i].nrela;
    }
    return 0;
}

static bool drvmod_is_ext_call(const drvmod_load_ctx_t *ctx, const elf_rela_t *r)
{
    uint32_t type = ELF_R_TYPE(r->r_info);
    if (type != ctx->format->call_types[0] && type != ctx->format->call_types[1])
        return false;
    uint32_t symidx = ELF_R_SYM(r->r_info);
    return symidx < ctx->nsyms && ctx->syms[symidx].st_shndx == 0;
}

static int drvmod_plan_veneers(drvmod_load_ctx_t *ctx, uint32_t *text_end_out)
{
    /* Veneers are executable, so they sit right after .text inside the RX
     * region (kernel W^X) rather than at the module tail. */
    const arch_module_format_t *fmt = ctx->format;
    uint32_t nveneers = 0;
    uint32_t veneer_base = 0;
    if (fmt->veneer_size && ctx->nrela_text) {
        for (uint32_t i = 0; i < ctx->nrela_text; i++)
            if (drvmod_is_ext_call(ctx, &ctx->rela_text[i]))
                nveneers++;
        if (nveneers) {
            veneer_base = (ctx->text_size + fmt->veneer_align - 1) & ~(fmt->veneer_align - 1);
            if (!drvmod_range_ok64(veneer_base, (uint64_t)nveneers * fmt->veneer_size,
                                   DRV_MOD_MAX_IMAGE_SIZE))
                return -ENOEXEC;
            ctx->veneer_off = kcalloc(ctx->nrela_text, sizeof(uint32_t));
            if (!ctx->veneer_off)
                return -ENOMEM;
            uint32_t voff = veneer_base;
            for (uint32_t i = 0; i < ctx->nrela_text; i++) {
                if (drvmod_is_ext_call(ctx, &ctx->rela_text[i])) {
                    ctx->veneer_off[i] = voff;
                    voff += fmt->veneer_size;
                }
            }
        }
    }
    uint32_t text_end = veneer_base + nveneers * fmt->veneer_size;
    *text_end_out = text_end < ctx->text_size ? ctx->text_size : text_end;
    return 0;
}

static int drvmod_plan_got(drvmod_load_ctx_t *ctx, uint32_t *total_size)
{
    const arch_module_format_t *fmt = ctx->format;
    if (!fmt->got_hi_type || !ctx->nrela_text)
        return 0;
    uint32_t ngot = 0;
    for (uint32_t i = 0; i < ctx->nrela_text; i++)
        if (ELF_R_TYPE(ctx->rela_text[i].r_info) == fmt->got_hi_type)
            ngot++;
    if (!ngot)
        return 0;

    *total_size = (*total_size + 7U) & ~7U;
    if (!drvmod_range_ok64(*total_size, (uint64_t)ngot * 8U, DRV_MOD_MAX_IMAGE_SIZE))
        return -ENOEXEC;
    ctx->got_off = kcalloc(ctx->nrela_text, sizeof(uint32_t));
    if (!ctx->got_off)
        return -ENOMEM;
    uint32_t goff = *total_size;
    for (uint32_t i = 0; i < ctx->nrela_text; i++) {
        if (ELF_R_TYPE(ctx->rela_text[i].r_info) == fmt->got_hi_type) {
            ctx->got_off[i] = goff;
            goff += 8;
        }
    }
    if (fmt->got_lo_type != 0) {
        for (uint32_t i = 0; i < ctx->nrela_text; i++) {
            if (ELF_R_TYPE(ctx->rela_text[i].r_info) != fmt->got_lo_type)
                continue;
            for (uint32_t j = 0; j < ctx->nrela_text; j++) {
                if (ELF_R_TYPE(ctx->rela_text[j].r_info) == fmt->got_hi_type &&
                    ctx->rela_text[j].r_offset == ctx->rela_text[i].r_offset - 4) {
                    ctx->got_off[i] = ctx->got_off[j];
                    break;
                }
            }
        }
    }
    *total_size += ngot * 8U;
    return 0;
}

static int drvmod_plan_layout(const char *name, drvmod_load_ctx_t *ctx)
{
    uint32_t text_end = 0;
    int rc = drvmod_plan_veneers(ctx, &text_end);
    if (rc < 0)
        return rc;
    ctx->text_region_size = (text_end + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
    uint32_t total_size = ctx->text_region_size;
    for (uint32_t k = 0; k < ctx->nmap; k++) {
        elf_shdr_t *sh = &ctx->shdrs[ctx->secmap[k].idx];
        if (strcmp(ctx->shstr + sh->sh_name, ".text") == 0)
            continue;
        uint32_t align = (uint32_t)sh->sh_addralign;
        if (align < 4)
            align = 4;
        total_size = (total_size + align - 1) & ~(align - 1);
        if (!drvmod_range_ok32(total_size, ctx->secmap[k].size, DRV_MOD_MAX_IMAGE_SIZE))
            return -E2BIG;
        ctx->secmap[k].load_off = total_size;
        total_size += ctx->secmap[k].size;
    }
    rc = drvmod_plan_got(ctx, &total_size);
    if (rc < 0)
        return rc;
    total_size = (total_size + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
    if (total_size == 0 || total_size > DRV_MOD_MAX_IMAGE_SIZE) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: bad total_size %u\n", name, total_size);
        return -ENOEXEC;
    }
    ctx->total_size = total_size;
    return 0;
}

static uintptr_t drvmod_find_entry(const char *name, const drvmod_load_ctx_t *ctx,
                                   uintptr_t load_base)
{
    for (uint32_t i = 0; i < ctx->nsyms; i++) {
        elf_sym_t *sym = &ctx->syms[i];
        if (sym->st_shndx == 0)
            continue;
        const char *nm = drvmod_sym_name(sym, ctx->strtab, ctx->strtab_size);
        if (nm && strcmp(nm, "DriverEntry") == 0) {
            uint32_t soff, sec_size;
            if (drvmod_sec_lookup(ctx->secmap, ctx->nmap, sym->st_shndx,
                                  &soff, &sec_size) < 0 ||
                soff != 0 || sym->st_value >= sec_size) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: DriverEntry not in .text\n", name);
                return 0;
            }
            return load_base + soff + sym->st_value;
        }
    }
    return 0;
}

static int drvmod_relocate_image(const char *name, const drvmod_load_ctx_t *ctx,
                                 uintptr_t load_base, uintptr_t *entry_out)
{
    uint8_t *image = (uint8_t *)load_base;
    memset(image, 0, ctx->total_size);
    if (ctx->veneer_off) {
        for (uint32_t i = 0; i < ctx->nrela_text; i++) {
            if (!ctx->veneer_off[i])
                continue;
            for (uint32_t word = 0; word < ctx->format->veneer_word_count; word++)
                *(uint32_t *)(image + ctx->veneer_off[i] + word * 4) =
                    ctx->format->veneer_words[word];
        }
    }
    for (uint32_t i = 0; i < ctx->nshdrs; i++) {
        elf_shdr_t *sh = &ctx->shdrs[i];
        uint32_t off, sec_size;
        if (sh->sh_type != SHT_PROGBITS ||
            drvmod_sec_lookup(ctx->secmap, ctx->nmap, i, &off, &sec_size) < 0)
            continue;
        if (!drvmod_range_ok32(off, sec_size, ctx->total_size))
            return -ENOEXEC;
        memcpy(image + off, ctx->buf + sh->sh_offset, (size_t)sh->sh_size);
    }

    uint32_t nslots = 0;
    uintptr_t *hi_targets = NULL;
    int rc = 0;
    if (ctx->format->pcrel_pairs) {
        nslots = ctx->total_size / 4 + 1;
        hi_targets = kcalloc(nslots, sizeof(uintptr_t));
        if (!hi_targets)
            return -ENOMEM;
        for (uint32_t i = 0; i < ctx->nrela_sets; i++) {
            uint32_t off, size;
            if (drvmod_sec_lookup(ctx->secmap, ctx->nmap, ctx->rela_sets[i].target_sec,
                                  &off, &size) < 0)
                continue;
            arch_module_prescan_pcrel(ctx->rela_sets[i].rela, ctx->rela_sets[i].nrela,
                                      ctx->syms, ctx->nsyms, ctx->strtab, ctx->strtab_size,
                                      load_base, ctx->secmap, ctx->nmap, off, size,
                                      hi_targets, nslots,
                                      ctx->rela_sets[i].rela == ctx->rela_text ? ctx->got_off : NULL);
        }
    }
    for (uint32_t i = 0; i < ctx->nrela_sets; i++) {
        uint32_t off, size;
        if (drvmod_sec_lookup(ctx->secmap, ctx->nmap, ctx->rela_sets[i].target_sec,
                              &off, &size) < 0)
            continue;
        if (arch_module_apply_reloc(ctx->machine, image, load_base, ctx->secmap, ctx->nmap,
                                    ctx->strtab, ctx->strtab_size, ctx->syms, ctx->nsyms,
                                    ctx->rela_sets[i].rela, ctx->rela_sets[i].nrela,
                                    off, size, hi_targets, nslots,
                                    ctx->rela_sets[i].rela == ctx->rela_text ? ctx->veneer_off : NULL,
                                    ctx->rela_sets[i].rela == ctx->rela_text ? ctx->got_off : NULL) ==
            0xFFFFFFFFU) {
            rc = -EINVAL;
            goto out;
        }
    }

    uintptr_t entry = drvmod_find_entry(name, ctx, load_base);
    if (!entry) {
        rc = -ENOENT;
        goto out;
    }
    *entry_out = entry;
out:
    kfree(hi_targets);
    return rc;
}

static int drvmod_load_locked(int fd, const char *name, drv_module_t **out)
{
    if (fd < 0 || !name)
        return -EINVAL;
    if (next_module_id == 0x7fffffff)
        return -ENOSPC;

    drvmod_load_ctx_t ctx = { .buf_pfn = PFN_NONE };

    int rc = drvmod_read_file(fd, &ctx);
    if (rc == 0) rc = drvmod_validate_elf_headers(name, &ctx);
    if (rc == 0) rc = drvmod_collect_sections(name, &ctx);
    if (rc == 0) rc = drvmod_plan_layout(name, &ctx);
    if (rc < 0) {
        drvmod_ctx_cleanup(&ctx);
        return rc;
    }

    /* Fill and relocate the final allocation while it is private to the
     * loader and writable. Publish it only after applying permissions below. */
    uint32_t alloc_order = drvmod_order_for_bytes(ctx.total_size);
    pfn_t alloc_pfn = PFN_NONE;
    uintptr_t load_base = 0;
    int reserved = arch_drvmod_alloc_reserved(alloc_order, &load_base);
    if (reserved < 0) {
        drvmod_ctx_cleanup(&ctx);
        return reserved;
    }
    if (!reserved) {
        alloc_pfn = pfa_alloc((int)alloc_order);
        if (alloc_pfn == PFN_NONE) {
            drvmod_ctx_cleanup(&ctx);
            return -ENOMEM;
        }
        load_base = PAGE_OFFSET + pfn_to_phys(alloc_pfn);
    }

    uintptr_t entry = 0;
    rc = drvmod_relocate_image(name, &ctx, load_base, &entry);
    drv_module_t *m = (rc == 0) ? kcalloc(1, sizeof(*m)) : NULL;
    if (m)
        memcpy(m->package, ctx.descriptor->name, sizeof(m->package));
    uint32_t text_region_size = ctx.text_region_size;
    uint32_t total_size = ctx.total_size;
    bool unloadable = ctx.unloadable;
    drvmod_ctx_cleanup(&ctx);
    if (rc < 0 || !m) {
        drvmod_free_image(load_base, alloc_pfn, alloc_order);
        return rc < 0 ? rc : -ENOMEM;
    }

    m->base = load_base;
    m->entry = entry;
    m->total_size = total_size;
    m->alloc_pfn = alloc_pfn;
    m->alloc_order = alloc_order;
    m->unloadable = unloadable;
    strncpy(m->name, name, DRV_MOD_MAX_NAME - 1);

    arch_flush_icache_range((void *)load_base, total_size);

    /* Kernel W^X: remap text+veneers read-only/executable and data non-exec
     * before DriverEntry runs. Under NOMMU the arena is already privileged RX. */
    if (alloc_pfn != PFN_NONE &&
        arch_kwx_module_protect(pfn_to_phys(alloc_pfn), text_region_size,
                                total_size) < 0) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: cannot mark module text executable\n", name);
        if (arch_kwx_module_unprotect(pfn_to_phys(alloc_pfn), total_size) < 0) {
            m->state = DRVMOD_RETIRING;
            m->id = next_module_id++;
            m->next = drv_modules;
            drv_modules = m;
            return -EIO;
        }
        drvmod_free_image(load_base, alloc_pfn, alloc_order);
        kfree(m);
        return -ENOMEM;
    }

    m->id = next_module_id++;
    drv_module_t **end = &drv_modules;
    while (*end)
        end = &(*end)->next;
    *end = m;
    *out = m;

    printf("[DRVMOD] loaded '%s' id=%d base=0x%lx size=%u entry=0x%lx\n",
           name, m->id, (unsigned long)load_base, total_size,
           (unsigned long)entry);
    return m->id;
}

static int drvmod_start_locked(drv_module_t *m)
{
    if (m->state == DRVMOD_ACTIVE)
        return 0;
    if (m->state == DRVMOD_FAILED)
        return m->entry_status;
    if (m->state != DRVMOD_LOADED)
        return -EBUSY;

    drv_module_t *previous = starting_module;
    starting_module = m;
    m->state = DRVMOD_STARTING;
    uintptr_t (*entry)(void) = (uintptr_t (*)(void))m->entry;
    arch_flush_icache_range((void *)m->base, m->total_size);
    arch_mb();
    intptr_t ret = (intptr_t)entry();
    starting_module = previous;
    if (!ret) {
        m->state = DRVMOD_ACTIVE;
        klog_event(KLOG_DEBUG, "DRVMOD", "'%s' DriverEntry ok\n", m->name);
        return 0;
    }

    m->state = DRVMOD_FAILED;
    m->entry_status = ret < 0 && ret >= -4095 ? (int)ret : -EIO;
    klog_event(KLOG_ERR, "DRVMOD", "'%s' DriverEntry failed (%d)\n", m->name, m->entry_status);
    return m->entry_status;
}

static int drvmod_unload_locked(drv_module_t *m)
{
    bool has_drivers = m->drivers != NULL;
    if (m->state == DRVMOD_STARTING || m->withdrawing)
        return -EBUSY;
    if (!m->unloadable && !has_drivers &&
        m->state != DRVMOD_LOADED && m->state != DRVMOD_RETIRING &&
        m->state != DRVMOD_FAILED)
        return -EBUSY;
    m->state = DRVMOD_WITHDRAWING;
    m->withdrawing = true;
    while (m->registrations) {
        int ret = m->registrations->withdraw(m->registrations);
        if (ret) {
            m->withdrawing = false;
            return ret;
        }
    }
    while (m->drivers) {
        driver_t *drv = m->drivers->drv;
        int ret = driver_unregister(drv);
        if (ret == -ENOENT) {
            /* The module already withdrew it; drop the stale link. */
            drvmod_untrack_driver(drv);
            continue;
        }
        if (ret) {
            m->withdrawing = false;
            return ret;
        }
    }
    klog_event(KLOG_INFO, "DRVMOD", "'%s': registrations withdrawn\n", m->name);
    m->withdrawing = false;
    m->state = DRVMOD_RETIRING;

    /* Restore the module pages to the plain RW+NX direct-map state before
     * returning them to the allocator, so the next owner never inherits an
     * executable (or read-only) mapping. */
    if (m->alloc_pfn != PFN_NONE) {
        int ret = arch_kwx_module_unprotect(pfn_to_phys(m->alloc_pfn), m->total_size);
        if (ret)
            return ret;
    }
    drv_module_t **link = &drv_modules;
    while (*link != m)
        link = &(*link)->next;
    *link = m->next;
    drvmod_free_image(m->base, m->alloc_pfn, m->alloc_order);
    klog_event(KLOG_INFO, "DRVMOD", "'%s': pages reclaimed bytes=%u\n", m->name, m->total_size);
    klog_event(KLOG_INFO, "DRVMOD", "unloaded '%s'\n", m->name);
    kfree(m);
    return 0;
}

int drvmod_load(int fd, const char *name)
{
    driver_lifecycle_begin();
    drv_module_t *m;
    int ret = drvmod_load_locked(fd, name, &m);
    driver_lifecycle_end();
    return ret;
}

int drvmod_load_and_init(int fd, const char *name)
{
    driver_lifecycle_begin();
    drv_module_t *m;
    int ret = drvmod_load_locked(fd, name, &m);
    if (ret >= 0) {
        ret = drvmod_start_locked(m);
        /* A failed entry may already have registered drivers.  Withdraw them
         * and reclaim the image instead of pinning a half-initialized module. */
        if (ret)
            (void)drvmod_unload_locked(m);
    }
    driver_lifecycle_end();
    return ret;
}

/* User-initiated unload is limited to the managed SDK contract.  The
 * loader keeps drvmod_unload_locked() for its own failed-entry rollback, which
 * must still reclaim a partially initialized image. */
static int drvmod_unload_user_locked(drv_module_t *m)
{
    int policy = drvmod_user_unload_policy(m->unloadable);
    if (policy)
        return policy;
    return drvmod_unload_locked(m);
}

int drvmod_unload(int id)
{
    int ret = -ENOENT;
    driver_lifecycle_begin();
    for (drv_module_t *m = drv_modules; m; m = m->next) {
        if (m->id != id)
            continue;
        ret = drvmod_unload_user_locked(m);
        break;
    }
    driver_lifecycle_end();
    return ret;
}

int drvmod_unload_by_name(const char *name)
{
    if (!name)
        return -EINVAL;
    int ret = -ENOENT;
    driver_lifecycle_begin();
    for (drv_module_t *m = drv_modules; m; m = m->next) {
        if (strcmp(m->name, name) != 0 && strcmp(m->package, name) != 0)
            continue;
        ret = drvmod_unload_user_locked(m);
        break;
    }
    driver_lifecycle_end();
    return ret;
}

/* Format loaded modules for /proc/modules (Linux format). */
int drvmod_list(char *buf, size_t sz)
{
    if (!buf)
        return -EINVAL;
    if (!sz)
        return 0;
    buf[0] = '\0';
    size_t off = 0;
    driver_lifecycle_begin();
    for (const drv_module_t *m = drv_modules; m; m = m->next) {
        const char *state = "Loading";
        if (m->state == DRVMOD_ACTIVE)
            state = "Live";
        else if (m->state == DRVMOD_FAILED)
            state = "Failed";
        else if (m->state == DRVMOD_WITHDRAWING || m->state == DRVMOD_RETIRING)
            state = "Unloading";
        int n = snprintf(buf + off, sz - off,
                         "%s %u 0 %d 0 %s 0x%lx\n",
                         m->name, (unsigned)m->total_size,
                         m->unloadable ? 0 : -1,
                         state,
                         (unsigned long)m->base);
        if (n < 0)
            break;
        if ((size_t)n >= sz - off) {
            off = sz - 1;
            break;
        }
        off += (size_t)n;
    }
    driver_lifecycle_end();
    return (int)off;
}

/* Format registered drivers for /proc/drivers. */
int drvmod_drivers(char *buf, size_t sz)
{
    extern int driver_core_list_drivers(char *buf, size_t sz);
    return driver_core_list_drivers(buf, sz);
}

void drvmod_init_all(void)
{
    driver_lifecycle_begin();
    for (drv_module_t *m = drv_modules; m; ) {
        drv_module_t *next = m->next;
        if (m->state == DRVMOD_LOADED) {
            (void)drvmod_start_locked(m);
            /* Entry failure can leave tracked registrations behind; reclaim
             * the module now.  @next stays valid even if @m is freed. */
            if (m->state == DRVMOD_FAILED)
                (void)drvmod_unload_locked(m);
        }
        m = next;
    }
    driver_lifecycle_end();
}
