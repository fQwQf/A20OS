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

static void *drvmod_resolve_symbol(const char *name)
{
    for (unsigned i = 0; i < drv_export_count; i++) {
        if (strcmp(drv_export_table[i].name, name) == 0)
            return drv_export_table[i].addr;
    }
    for (unsigned i = 0; i < arch_drv_export_count; i++) {
        if (strcmp(arch_drv_export_table[i].name, name) == 0)
            return arch_drv_export_table[i].addr;
    }
    return NULL;
}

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
        /* External symbol: framework whitelist only. */
        const char *nm = drvmod_sym_name(sym, strtab, strtab_size);
        void *addr = nm ? drvmod_resolve_symbol(nm) : NULL;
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


static int drvmod_load_locked(int fd, const char *name, drv_module_t **out)
{
    if (fd < 0 || !name)
        return -EINVAL;
    if (next_module_id == 0x7fffffff)
        return -ENOSPC;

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

    uint32_t buf_order = drvmod_order_for_bytes((size_t)file_size);
    pfn_t buf_pfn = pfa_alloc((int)buf_order);
    if (buf_pfn == PFN_NONE)
        return -ENOMEM;
    char *buf = (char *)(PAGE_OFFSET + pfn_to_phys(buf_pfn));

    size_t got = 0;
    while (got < (size_t)file_size) {
        int n = vfs_read(fd, buf + got, (size_t)file_size - got);
        if (n <= 0) {
            drvmod_free_pages(buf_pfn, buf_order);
            return n < 0 ? n : -EIO;
        }
        got += (size_t)n;
    }
    char tail;
    int extra = vfs_read(fd, &tail, 1);
    if (extra != 0) {
        drvmod_free_pages(buf_pfn, buf_order);
        return extra < 0 ? extra : -EIO;
    }

    elf_ehdr_t *eh = (elf_ehdr_t *)buf;

    /* ---- file-level identity checks ---- */
    if (memcmp(eh->e_ident, "\x7f" "ELF", 4) != 0 ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_type != 1 /* ET_REL */ || eh->e_version != 1) {
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    uint32_t machine = eh->e_machine;
    const arch_module_format_t *format = arch_module_format(machine);
    if (machine != ARCH_ELF_MACHINE || !format) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: unsupported machine %u\n", name, machine);
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    if (eh->e_shnum == 0 || eh->e_shnum >= SHN_XINDEX) {
        /* Extended section numbering is not supported. */
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }

    uint32_t nshdrs = eh->e_shnum;
    if (eh->e_shentsize != sizeof(elf_shdr_t) ||
        eh->e_shoff % __alignof__(elf_shdr_t) ||
        !drvmod_range_ok64(eh->e_shoff,
                           (uint64_t)nshdrs * sizeof(elf_shdr_t), got)) {
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    elf_shdr_t *shdrs = (elf_shdr_t *)(buf + eh->e_shoff);

    if (eh->e_shstrndx >= nshdrs) {
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    elf_shdr_t *shstr_sh = &shdrs[eh->e_shstrndx];
    if (!drvmod_range_ok64(shstr_sh->sh_offset, shstr_sh->sh_size, got)) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: shstr escapes file\n", name);
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    const char *shstr = (const char *)(buf + shstr_sh->sh_offset);
    uint32_t shstr_size = (uint32_t)shstr_sh->sh_size;
    const a20_driver_descriptor_t *descriptor = NULL;

    /* ---- per-section validity: every section we touch must be entirely
     * within the file buffer, and every name lookup inside the section
     * name table must stay in bounds ---- */
    for (uint32_t i = 0; i < nshdrs; i++) {
        elf_shdr_t *sh = &shdrs[i];
        if (sh->sh_name >= shstr_size ||
            !memchr(shstr + sh->sh_name, '\0', shstr_size - sh->sh_name)) {
            klog_event(KLOG_ERR, "DRVMOD", "%s: bad section name offset %u\n", name,
                       sh->sh_name);
            drvmod_free_pages(buf_pfn, buf_order);
            return -ENOEXEC;
        }
        switch (sh->sh_type) {
        case SHT_PROGBITS:
        case SHT_SYMTAB:
        case SHT_RELA:
            if (!drvmod_range_ok64(sh->sh_offset, sh->sh_size, got)) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: section %u escapes file\n", name, i);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            break;
        default:
            break;
        }
        if (strcmp(shstr + sh->sh_name, ".a20drv") == 0) {
            if (descriptor || sh->sh_type != SHT_PROGBITS ||
                sh->sh_offset % __alignof__(a20_driver_descriptor_t) ||
                sh->sh_size != sizeof(*descriptor)) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: bad .a20drv section type=%u size=%llu want=%lu\n",
                           name, sh->sh_type, (unsigned long long)sh->sh_size,
                           sizeof(*descriptor));
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            descriptor = (const a20_driver_descriptor_t *)(buf + sh->sh_offset);
        }
    }

    /* ABI is reported apart from the rest so the two failures stay
     * distinguishable: a magic/version failure means the file is not a driver
     * package or is corrupt, an ABI failure means it is a driver package built
     * for a different kernel and has to be rebuilt.  Without the check the
     * kernel reads vtable fields past the end of a module built against an
     * older net_dev_ops_t and calls them. */
    if (descriptor && !a20_driver_abi_supported(descriptor->abi) &&
        descriptor->magic == A20_DRIVER_DESCRIPTOR_MAGIC) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: driver ABI 0x%x, kernel expects %u, SDK v1 0x%x "
                   "or SDK v2 0x%x -- rebuild the module against this kernel\n",
                   name, descriptor->abi, A20_DRIVER_ABI, A20_DRIVER_ABI_SDK_V1,
                   A20_DRIVER_ABI_SDK_V2);
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }

    if (!descriptor || !a20_driver_descriptor_sane(descriptor) ||
        !memchr(descriptor->name, '\0', sizeof(descriptor->name)) ||
        descriptor->placement != A20_DRIVER_PLACEMENT_KERNEL_MODULE ||
        descriptor->type < A20_DRIVER_TYPE_RTC ||
        descriptor->type > A20_DRIVER_TYPE_CHAR) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: missing or invalid kernel driver descriptor\n", name);
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    bool unloadable = (descriptor->flags & A20_DRIVER_FLAG_UNLOADABLE) != 0;
    if (unloadable && descriptor->abi != A20_DRIVER_ABI_SDK_V1 &&
        descriptor->abi != A20_DRIVER_ABI_SDK_V2) {
        drvmod_free_pages(buf_pfn, buf_order);
        return -EOPNOTSUPP;
    }
    for (const drv_module_t *m = drv_modules; m; m = m->next) {
        if (strcmp(m->package, descriptor->name) == 0) {
            drvmod_free_pages(buf_pfn, buf_order);
            return -EEXIST;
        }
    }

    /* Locate sections and compute the in-memory layout. Every loadable section
     * gets its own aligned region; in particular .data must not overlap
     * .rodata strings. */
    uint32_t text_size = 0;
    uint32_t total_size = 0;
    elf_sym_t *syms = NULL;
    uint32_t nsyms = 0;
    const char *strtab = NULL;
    uint32_t strtab_size = 0;
    /* Every RELA section is applied against its own target section (the
     * .rela.text/.rela.data/.rela.rodata split must not be collapsed by
     * substring matching: ".rodata" contains ".data"). */
    typedef struct {
        uint32_t target_sec;
        elf_rela_t *rela;
        uint32_t nrela;
    } drvmod_rela_set_t;
    drvmod_rela_set_t rela_sets[DRV_MOD_MAX_RELA_SETS];
    uint32_t nrela_sets = 0;
    elf_rela_t *rela_text = NULL;
    uint32_t nrela_text = 0;
    uint32_t rela_text_off = 0, rela_text_size = 0;
    drvmod_secmap_t secmap[DRV_MOD_MAX_PLACED];
    uint32_t nmap = 0;

    /* Layout: [.text][veneers] page-aligned, then data/bss, then the GOT.
     * The text+veneer region is remapped read-only/executable after the
     * copy below (arch_kwx_module_protect, kernel W^X); data and the GOT
     * stay writable and non-executable.  Offsets for data sections are
     * assigned in the placement pass after the veneer count is known. */
    for (uint32_t i = 0; i < nshdrs; i++) {
        elf_shdr_t *sh = &shdrs[i];
        const char *n = shstr + sh->sh_name;
        if (strcmp(n, ".text") == 0) {
            if (text_size || sh->sh_type != SHT_PROGBITS || !sh->sh_size ||
                sh->sh_size > DRV_MOD_MAX_IMAGE_SIZE) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: .text type=%u\n", name, sh->sh_type);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            if (nmap >= DRV_MOD_MAX_PLACED) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: too many loadable sections\n", name);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            text_size = (uint32_t)sh->sh_size;
            secmap[nmap].idx = i;
            secmap[nmap].load_off = 0;
            secmap[nmap].size = (uint32_t)sh->sh_size;
            nmap++;
        } else if ((sh->sh_flags & SHF_ALLOC) &&
                   !(sh->sh_flags & SHF_EXECINSTR) &&
                   (sh->sh_type == SHT_PROGBITS ||
                    sh->sh_type == SHT_NOBITS) &&
                   strcmp(n, ".a20drv") != 0 &&
                   strcmp(n, ".a20drvid") != 0 &&
                   strcmp(n, ".a20drvm") != 0 &&
                   strcmp(n, ".eh_frame") != 0) {
            if (nmap >= DRV_MOD_MAX_PLACED) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: too many loadable sections\n", name);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            if (sh->sh_size > DRV_MOD_MAX_IMAGE_SIZE ||
                sh->sh_addralign > DRV_MOD_MAX_IMAGE_SIZE ||
                (sh->sh_addralign & (sh->sh_addralign - 1))) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: invalid size or alignment for %s\n", name, n);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            secmap[nmap].idx = i;
            secmap[nmap].load_off = 0;  /* assigned by the placement pass */
            secmap[nmap].size = (uint32_t)sh->sh_size;
            nmap++;
        } else if (sh->sh_type == SHT_SYMTAB) {
            if (syms || sh->sh_offset % __alignof__(elf_sym_t) ||
                sh->sh_size % sizeof(elf_sym_t) != 0 ||
                sh->sh_link >= nshdrs) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: bad symtab size=%llu link=%u\n", name,
                           (unsigned long long)sh->sh_size, sh->sh_link);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            syms = (elf_sym_t *)(buf + sh->sh_offset);
            nsyms = (uint32_t)(sh->sh_size / sizeof(elf_sym_t));
            elf_shdr_t *link_sh = &shdrs[sh->sh_link];
            if (!drvmod_range_ok64(link_sh->sh_offset, link_sh->sh_size,
                                   got)) {
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            strtab = (const char *)(buf + link_sh->sh_offset);
            strtab_size = (uint32_t)link_sh->sh_size;
        } else if (sh->sh_type == SHT_RELA) {
            if (sh->sh_offset % __alignof__(elf_rela_t) ||
                sh->sh_size % sizeof(elf_rela_t) != 0 ||
                sh->sh_info >= nshdrs) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: bad rela\n", name);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            if (nrela_sets >= DRV_MOD_MAX_RELA_SETS) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: too many rela sections\n", name);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            rela_sets[nrela_sets].target_sec = sh->sh_info;
            rela_sets[nrela_sets].rela =
                (elf_rela_t *)(buf + sh->sh_offset);
            rela_sets[nrela_sets].nrela =
                (uint32_t)(sh->sh_size / sizeof(elf_rela_t));
            nrela_sets++;
        }
    }
    if (text_size == 0 || !syms || !strtab) {
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    if (unloadable) {
        for (uint32_t i = 1; i < nsyms; i++) {
            if (syms[i].st_shndx != 0)
                continue;
            const char *symbol = drvmod_sym_name(&syms[i], strtab, strtab_size);
            if (!symbol || !drvmod_managed_import(symbol)) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: import '%s' has no managed unload contract\n",
                           name, symbol ? symbol : "?");
                drvmod_free_pages(buf_pfn, buf_order);
                return -EOPNOTSUPP;
            }
        }
    }
    for (uint32_t i = 0; i < nrela_sets; i++) {
        uint32_t tidx = rela_sets[i].target_sec;
        if (tidx >= nshdrs)
            continue;
        const char *tn = shstr + shdrs[tidx].sh_name;
        if (strcmp(tn, ".text") == 0) {
            if (rela_text) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: multiple .text relocation sections\n",
                           name);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            rela_text = rela_sets[i].rela;
            nrela_text = rela_sets[i].nrela;
            if (drvmod_sec_lookup(secmap, nmap, tidx, &rela_text_off,
                                  &rela_text_size) < 0)
                rela_text_off = rela_text_size = 0;
        }
    }

    /* AArch64 and RISC-V external calls may need a veneer.  Veneers are
     * executable, so they live immediately after .text inside the RX region
     * (kernel W^X), not at the module tail.  Reserve one for every external
     * call relocation before the final load address is known; relocation
     * only uses it when the direct displacement is out of range. */
    uint32_t *veneer_off = NULL;
    uint32_t nveneers = 0;
    uint32_t veneer_size = format->veneer_size;
    uint32_t veneer_align = format->veneer_align;
    uint32_t veneer_base = 0;
    if (format->veneer_size && nrela_text) {
        for (uint32_t i = 0; i < nrela_text; i++) {
            uint32_t type = ELF_R_TYPE(rela_text[i].r_info);
            int is_call = type == format->call_types[0] ||
                type == format->call_types[1];
            if (!is_call)
                continue;
            uint32_t symidx = ELF_R_SYM(rela_text[i].r_info);
            if (symidx >= nsyms)
                continue;
            if (syms[symidx].st_shndx != 0)
                continue;   /* module-internal: direct branch */
            nveneers++;
        }
        if (nveneers) {
            veneer_base = (text_size + veneer_align - 1) & ~(veneer_align - 1);
            if (!drvmod_range_ok64(veneer_base, (uint64_t)nveneers * veneer_size,
                                   DRV_MOD_MAX_IMAGE_SIZE)) {
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            veneer_off = kmalloc(nrela_text * sizeof(uint32_t));
            if (!veneer_off) {
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOMEM;
            }
            memset(veneer_off, 0, nrela_text * sizeof(uint32_t));
            uint32_t voff = veneer_base;
            for (uint32_t i = 0; i < nrela_text; i++) {
                uint32_t type = ELF_R_TYPE(rela_text[i].r_info);
                int is_call = type == format->call_types[0] ||
                type == format->call_types[1];
                if (!is_call)
                    continue;
                uint32_t symidx = ELF_R_SYM(rela_text[i].r_info);
                if (symidx >= nsyms || syms[symidx].st_shndx != 0)
                    continue;
                veneer_off[i] = voff;
                voff += veneer_size;
            }
        }
    }

    /* Placement pass: the RX text region is page-aligned apart from the
     * writable data area so the post-load permission split never shares a
     * page between code and data.  Veneers (riscv64/aarch64 only) sit right
     * after .text inside the RX region; on machines without veneers the
     * region still must cover .text itself. */
    uint32_t text_end = veneer_base + nveneers * veneer_size;
    if (text_end < text_size)
        text_end = text_size;
    uint32_t text_region_size =
        (text_end + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
    total_size = text_region_size;
    for (uint32_t k = 0; k < nmap; k++) {
        elf_shdr_t *sh = &shdrs[secmap[k].idx];
        const char *n = shstr + sh->sh_name;
        if (strcmp(n, ".text") == 0)
            continue;
        uint32_t align = (uint32_t)sh->sh_addralign;
        if (align < 4)
            align = 4;
        total_size = (total_size + align - 1) & ~(align - 1);
        if (!drvmod_range_ok32(total_size, secmap[k].size, DRV_MOD_MAX_IMAGE_SIZE)) {
            kfree(veneer_off);
            drvmod_free_pages(buf_pfn, buf_order);
            return -E2BIG;
        }
        secmap[k].load_off = total_size;
        total_size += secmap[k].size;
    }

    /* RISC-V and LoongArch64 external data references load the symbol address
     * through a module-local GOT. Allocate one 8-byte slot per HI relocation
     * at the module tail. */
    uint32_t *got_off = NULL;
    if (format->got_hi_type && nrela_text) {
        uint32_t ngot = 0;
        uint32_t got_hi_type = format->got_hi_type;
        for (uint32_t i = 0; i < nrela_text; i++)
            if (ELF_R_TYPE(rela_text[i].r_info) == got_hi_type)
                ngot++;
        if (ngot) {
            total_size = (total_size + 7) & ~7U;
            if (!drvmod_range_ok64(total_size, (uint64_t)ngot * 8U,
                                   DRV_MOD_MAX_IMAGE_SIZE)) {
                if (veneer_off)
                    kfree(veneer_off);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            got_off = kmalloc(nrela_text * sizeof(uint32_t));
            if (!got_off) {
                if (veneer_off)
                    kfree(veneer_off);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOMEM;
            }
            memset(got_off, 0, nrela_text * sizeof(uint32_t));
            uint32_t goff = total_size;
            for (uint32_t i = 0; i < nrela_text; i++) {
                if (ELF_R_TYPE(rela_text[i].r_info) == got_hi_type) {
                    got_off[i] = goff;
                    goff += 8;
                }
            }
            /* Pair every %got_pc_lo12 with the %got_pc_hi20 four bytes
             * before it (the pcalau12i + ld.d sequence).  Look the HI20
             * up by relocation offset: the list order is not guaranteed
             * to match address order. */
            if (format->got_lo_type != 0) {
                for (uint32_t i = 0; i < nrela_text; i++) {
                    if (ELF_R_TYPE(rela_text[i].r_info) != format->got_lo_type)
                        continue;
                    for (uint32_t j = 0; j < nrela_text; j++) {
                        if (ELF_R_TYPE(rela_text[j].r_info) == format->got_hi_type &&
                            rela_text[j].r_offset == rela_text[i].r_offset - 4) {
                            got_off[i] = got_off[j];
                            break;
                        }
                    }
                }
            }
            total_size += ngot * 8U;
        }
    }
    total_size = (total_size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (total_size == 0 || total_size > DRV_MOD_MAX_IMAGE_SIZE) {
        klog_event(KLOG_ERR, "DRVMOD", "%s: bad total_size %u\n", name, total_size);
        if (veneer_off)
            kfree(veneer_off);
        if (got_off)
            kfree(got_off);
        drvmod_free_pages(buf_pfn, buf_order);
        return -ENOEXEC;
    }
    /* Fill and relocate the final allocation while it is private to the
     * loader and writable. Publish it only after applying permissions below. */
    uint32_t alloc_order = drvmod_order_for_bytes(total_size);
    pfn_t alloc_pfn = PFN_NONE;
    uintptr_t load_base = 0;
    int reserved = arch_drvmod_alloc_reserved(alloc_order, &load_base);
    if (reserved < 0) {
        if (veneer_off)
            kfree(veneer_off);
        if (got_off)
            kfree(got_off);
        drvmod_free_pages(buf_pfn, buf_order);
        return reserved;
    }
    if (!reserved) {
        alloc_pfn = pfa_alloc((int)alloc_order);
        if (alloc_pfn == PFN_NONE) {
            if (veneer_off)
                kfree(veneer_off);
            if (got_off)
                kfree(got_off);
            drvmod_free_pages(buf_pfn, buf_order);
            return -ENOMEM;
        }
        load_base = PAGE_OFFSET + pfn_to_phys(alloc_pfn);
    }

    uint8_t *image = (uint8_t *)load_base;
    memset(image, 0, total_size);
    if (veneer_off) {
        for (uint32_t i = 0; i < nrela_text; i++) {
            if (!veneer_off[i])
                continue;
            for (uint32_t word = 0; word < format->veneer_word_count; word++)
                *(uint32_t *)(image + veneer_off[i] + word * 4) =
                    format->veneer_words[word];
        }
    }
    for (uint32_t i = 0; i < nshdrs; i++) {
        elf_shdr_t *sh = &shdrs[i];
        if (sh->sh_type == SHT_PROGBITS) {
            uint32_t off, sec_size;
            if (drvmod_sec_lookup(secmap, nmap, i, &off, &sec_size) < 0)
                continue;
            if (!drvmod_range_ok32(off, sec_size, total_size)) {
                if (veneer_off)
                    kfree(veneer_off);
                if (got_off)
                    kfree(got_off);
                drvmod_free_image(load_base, alloc_pfn, alloc_order);
                drvmod_free_pages(buf_pfn, buf_order);
                return -ENOEXEC;
            }
            memcpy(image + off, buf + sh->sh_offset, (size_t)sh->sh_size);
        }
    }

    /* RISC-V only: pre-scan PCREL_HI20 targets (LO12 references the HI20
     * instruction).  Other machines are self-contained per relocation. */
    uint32_t nslots = 0;
    uintptr_t *hi_targets = NULL;
    if (format->pcrel_pairs) {
        nslots = total_size / 4 + 1;
        hi_targets = kmalloc(nslots * sizeof(uintptr_t));
        if (!hi_targets) {
            if (veneer_off)
                kfree(veneer_off);
            if (got_off)
                kfree(got_off);
            drvmod_free_image(load_base, alloc_pfn, alloc_order);
            drvmod_free_pages(buf_pfn, buf_order);
            return -ENOMEM;
        }
        memset(hi_targets, 0, nslots * sizeof(uintptr_t));
        for (uint32_t i = 0; i < nrela_sets; i++) {
            uint32_t off, size;
            if (drvmod_sec_lookup(secmap, nmap, rela_sets[i].target_sec,
                                  &off, &size) < 0)
                continue;
            arch_module_prescan_pcrel(rela_sets[i].rela, rela_sets[i].nrela,
                                 syms, nsyms, strtab, strtab_size,
                                 load_base, secmap, nmap, off, size,
                                 hi_targets, nslots,
                                 rela_sets[i].rela == rela_text ? got_off : NULL);
        }
    }

    /* Apply relocations directly, one pass per RELA section. */
    for (uint32_t i = 0; i < nrela_sets; i++) {
        uint32_t off, size;
        if (drvmod_sec_lookup(secmap, nmap, rela_sets[i].target_sec,
                              &off, &size) < 0)
            continue;
        if (arch_module_apply_reloc(machine, image, load_base, secmap, nmap,
                               strtab, strtab_size, syms, nsyms,
                               rela_sets[i].rela, rela_sets[i].nrela,
                               off, size, hi_targets, nslots,
                               rela_sets[i].rela == rela_text ? veneer_off : NULL,
                               rela_sets[i].rela == rela_text ? got_off : NULL) ==
            0xFFFFFFFFU) {
            if (hi_targets)
                kfree(hi_targets);
            if (veneer_off)
                kfree(veneer_off);
            if (got_off)
                kfree(got_off);
            drvmod_free_image(load_base, alloc_pfn, alloc_order);
            drvmod_free_pages(buf_pfn, buf_order);
            return -EINVAL;
        }
    }
    /* Resolve DriverEntry before installing pages: it must be a global
     * symbol inside the placed .text section. */
    uintptr_t entry = 0;
    for (uint32_t i = 0; i < nsyms; i++) {
        elf_sym_t *sym = &syms[i];
        if (sym->st_shndx == 0)
            continue;
        const char *nm = drvmod_sym_name(sym, strtab, strtab_size);
        if (nm && strcmp(nm, "DriverEntry") == 0) {
            uint32_t soff, sec_size;
            if (drvmod_sec_lookup(secmap, nmap, sym->st_shndx,
                                  &soff, &sec_size) < 0 ||
                soff != 0 ||
                sym->st_value >= sec_size) {
                klog_event(KLOG_ERR, "DRVMOD", "%s: DriverEntry not in .text\n", name);
                entry = 0;
                break;
            }
            entry = load_base + soff + sym->st_value;
            break;
        }
    }
    if (!entry) {
        if (hi_targets)
            kfree(hi_targets);
        if (veneer_off)
            kfree(veneer_off);
        if (got_off)
            kfree(got_off);
        drvmod_free_pages(buf_pfn, buf_order);
        drvmod_free_image(load_base, alloc_pfn, alloc_order);
        return -ENOENT;
    }

    drv_module_t *m = kcalloc(1, sizeof(*m));
    if (m)
        memcpy(m->package, descriptor->name, sizeof(m->package));
    if (hi_targets)
        kfree(hi_targets);
    if (veneer_off)
        kfree(veneer_off);
    if (got_off)
        kfree(got_off);
    drvmod_free_pages(buf_pfn, buf_order);
    if (!m) {
        drvmod_free_image(load_base, alloc_pfn, alloc_order);
        return -ENOMEM;
    }

    m->base = load_base;
    m->entry = entry;
    m->total_size = total_size;
    m->alloc_pfn = alloc_pfn;
    m->alloc_order = alloc_order;
    m->unloadable = unloadable;
    strncpy(m->name, name, DRV_MOD_MAX_NAME - 1);

    arch_flush_icache_range((void *)load_base, total_size);

    /* Kernel W^X: the direct map is non-executable, so the module's text
     * region must be marked read-only/executable (and the data region
     * explicitly non-executable) before DriverEntry can run.  The text
     * region holds .text plus loader veneers and is page-aligned apart
     * from data by the layout above.
     *
     * Under NOMMU the arena block is already AP=00 -- privileged and
     * executable from the boot map -- so there is nothing to change and no
     * pfn to translate. */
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
