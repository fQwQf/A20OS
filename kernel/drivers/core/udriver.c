/*
 * A20OS user-space driver (udriver) support — kernel side.
 * See kernel/include/drivers/core/udriver.h for the design.
 */
#include "core/types.h"
#include "core/errno.h"
#include "core/bootargs.h"
#include "core/string.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "mm/mm.h"
#include "mm/vm.h"
#include "mm/slab.h"
#include "mm/vmo.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/iommu.h"
#include "drivers/core/udriver.h"
#include "drivers/core/driver_core.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/driver_descriptor.h"
#include "ipc/ipc.h"
#include "ipc/objstats.h"

/* PCI functions that the legacy allocation ABI may claim.  Which IDs are
 * eligible is a platform policy registered by the board (normally a QEMU
 * test device); the generic core has no vendor/device constant of its own.
 * The policy list, device list and claim array all grow from the actual
 * number of matching functions, so neither "how many NICs" nor "how many
 * user drivers" is a compile-time constant. */
struct udriver_pci_policy {
    struct udriver_pci_policy *next;
    uint16_t vendor;
    uint16_t device;
};

static struct udriver_pci_policy *g_pci_policies;
static pci_user_device_info_t *g_pci_devices;
static int g_pci_device_count = -1;    /* -1: not scanned yet */
static unsigned g_pci_claim_capacity;
static struct udriver_pci_claim *g_pci_claims;
static int udriver_claims_alloc(unsigned count);

int udriver_pci_user_policy_add(uint16_t vendor, uint16_t device)
{
    if (!vendor || !device)
        return -1;
    for (struct udriver_pci_policy *policy = g_pci_policies; policy;
         policy = policy->next)
        if (policy->vendor == vendor && policy->device == device)
            return 0;
    struct udriver_pci_policy *policy = kmalloc(sizeof(*policy));
    if (!policy)
        return -1;
    *policy = (struct udriver_pci_policy){
        .next = g_pci_policies, .vendor = vendor, .device = device,
    };
    g_pci_policies = policy;
    __atomic_store_n(&g_pci_device_count, -1, __ATOMIC_RELEASE);
    return 0;
}

static bool udriver_pci_policy_matches(uint32_t vendor, uint32_t device)
{
    for (struct udriver_pci_policy *policy = g_pci_policies; policy;
         policy = policy->next)
        if (policy->vendor == vendor && policy->device == device)
            return true;
    return false;
}

static int udriver_pci_count(void)
{
    return __atomic_load_n(&g_pci_device_count, __ATOMIC_ACQUIRE);
}

static unsigned udriver_pci_matching_count(void)
{
    unsigned count = 0;
    for (struct udriver_pci_policy *policy = g_pci_policies; policy;
         policy = policy->next) {
        for (unsigned index = 0;; index++) {
            pci_user_device_info_t info;
            if (pci_user_device_find_index(policy->vendor, policy->device,
                                           index, &info) < 0)
                break;
            if (count == ~0U)
                return count;
            count++;
        }
    }
    return count;
}

static int udriver_pci_prepare(void)
{
    driver_discovery_begin();
    int count = udriver_pci_count();
    if (count < 0) {
        unsigned total = udriver_pci_matching_count();
        if (total) {
            g_pci_devices = kcalloc(total, sizeof(*g_pci_devices));
            if (!g_pci_devices || udriver_claims_alloc(total) < 0) {
                kfree(g_pci_devices);
                g_pci_devices = NULL;
                driver_discovery_end();
                return 0;
            }
        }
        count = 0;
        for (struct udriver_pci_policy *policy = g_pci_policies; policy;
             policy = policy->next) {
            for (unsigned index = 0; (unsigned)count < total; index++) {
                pci_user_device_info_t info;
                if (pci_user_device_find_index(policy->vendor, policy->device,
                                               index, &info) < 0)
                    break;
                /* Keep DMA disabled until a process owns an IOMMU domain. */
                if (pci_user_device_bus_master(info.devid, 0) < 0)
                    break;
                g_pci_devices[count++] = info;
            }
        }
        __atomic_store_n(&g_pci_device_count, count, __ATOMIC_RELEASE);
    }
    driver_discovery_end();
    return count > 0;
}

static int udriver_device_index(uint64_t phys)
{
    for (int i = 0, count = udriver_pci_count(); i < count; i++)
        if (phys >= g_pci_devices[i].bar0_phys &&
            phys < g_pci_devices[i].bar0_phys + g_pci_devices[i].bar0_size)
            return i;
    return -1;
}

/* A boot profile can return a legacy user window to the kernel. The option
 * names the CPU-physical page in hexadecimal and grants no user access. */
static int udriver_mmio_kernel_override(uint64_t phys, uint64_t size)
{
    const char prefix[] = "a20.driver.mmio.";
    const char *p = bootargs_get();
    while (p && *p) {
        if (*p == ' ' || *p == '\t') {
            p++;
            continue;
        }
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        size_t length = (size_t)(end - p);
        if (length > sizeof(prefix) - 1 + sizeof("=kernel") - 1 &&
            length <= sizeof(prefix) - 1 + 16 + sizeof("=kernel") - 1 &&
            strncmp(p, prefix, sizeof(prefix) - 1) == 0 &&
            strncmp(end - (sizeof("=kernel") - 1), "=kernel",
                    sizeof("=kernel") - 1) == 0) {
            const char *hex = p + sizeof(prefix) - 1;
            const char *suffix = end - (sizeof("=kernel") - 1);
            uint64_t page = 0;
            for (; hex < suffix; hex++) {
                unsigned digit;
                if (*hex >= '0' && *hex <= '9')
                    digit = (unsigned)(*hex - '0');
                else if (*hex >= 'a' && *hex <= 'f')
                    digit = (unsigned)(*hex - 'a' + 10);
                else if (*hex >= 'A' && *hex <= 'F')
                    digit = (unsigned)(*hex - 'A' + 10);
                else
                    break;
                page = (page << 4) | digit;
            }
            if (hex == suffix && !(page & (PAGE_SIZE - 1)) &&
                page <= phys + size - 1 && phys <= page + PAGE_SIZE - 1)
                return 1;
        }
        p = end;
    }
    return 0;
}

static spinlock_t g_udr_lock = SPINLOCK_INIT;

/* Boot-time policy table.  A board (or the user's command line) names the
 * windows available to user-space drivers; the kernel core no longer has to
 * know a particular qemu-virt slot or PCI function ID.
 *
 *   a20.driver.window=<base>,<size>,<user|kernel>[,probe]
 *   a20.driver.override=<base>=<user|kernel>   (legacy per-page form)
 */
#define UDRIVER_POLICY_MAX 32
struct udriver_policy_window {
    uint64_t base;
    uint64_t size;
    uint8_t user_owned;
    uint8_t probe_virtio;
};
static struct udriver_policy_window g_udriver_policy[UDRIVER_POLICY_MAX];
static int g_udriver_policy_count;
static int g_udriver_policy_ready;

static int udriver_policy_hex(const char **text, uint64_t *value)
{
    const char *p = *text;
    uint64_t result = 0;
    int digits = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        p += 2;
    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
           (*p >= 'A' && *p <= 'F')) {
        uint64_t digit = (uint64_t)(*p <= '9' ? *p - '0' :
                         (*p <= 'F' ? *p - 'A' + 10 : *p - 'a' + 10));
        if (result > (~(uint64_t)0 - digit) / 16U)
            return -1;
        result = result * 16U + digit;
        p++;
        digits++;
    }
    if (!digits)
        return -1;
    *value = result;
    *text = p;
    return 0;
}

static void udriver_policy_parse(void)
{
    if (g_udriver_policy_ready)
        return;
    g_udriver_policy_ready = 1;
    const char prefix[] = "a20.driver.window=";
    const char *p = bootargs_get();
    while (p && *p) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        if ((size_t)(end - p) > sizeof(prefix) - 1 &&
            strncmp(p, prefix, sizeof(prefix) - 1) == 0 &&
            g_udriver_policy_count < UDRIVER_POLICY_MAX) {
            const char *q = p + sizeof(prefix) - 1;
            uint64_t base, size;
            if (udriver_policy_hex(&q, &base) == 0 && *q == ',') {
                q++;
                if (udriver_policy_hex(&q, &size) == 0 && *q == ',' &&
                    base + size >= base && size) {
                    q++;
                    struct udriver_policy_window *window =
                        &g_udriver_policy[g_udriver_policy_count];
                    window->base = base;
                    window->size = size;
                    window->user_owned =
                        strncmp(q, "user", 4) == 0;
                    while (q < end && *q != ',')
                        q++;
                    if (q < end && strncmp(q + 1, "probe", 5) == 0)
                        window->probe_virtio = 1;
                    g_udriver_policy_count++;
                }
            }
        }
        p = end;
    }
}

int udriver_policy_add_window(uint64_t base, uint64_t size, uint8_t user_owned,
                              uint8_t probe_virtio)
{
    if (!size || base + size < base)
        return -1;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    udriver_policy_parse();
    if (g_udriver_policy_count >= UDRIVER_POLICY_MAX) {
        spin_unlock_irqrestore(&g_udr_lock, flags);
        return -1;
    }
    struct udriver_policy_window *window =
        &g_udriver_policy[g_udriver_policy_count++];
    *window = (struct udriver_policy_window){
        .base = base, .size = size, .user_owned = user_owned ? 1 : 0,
        .probe_virtio = probe_virtio ? 1 : 0,
    };
    spin_unlock_irqrestore(&g_udr_lock, flags);
    return 0;
}

static struct udriver_policy_window *udriver_policy_find(uint64_t phys,
                                                         uint64_t size)
{
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    udriver_policy_parse();
    struct udriver_policy_window *found = NULL;
    for (int i = 0; i < g_udriver_policy_count; i++) {
        struct udriver_policy_window *window = &g_udriver_policy[i];
        if (phys >= window->base && size <= window->size &&
            phys - window->base <= window->size - size) {
            found = window;
            break;
        }
    }
    spin_unlock_irqrestore(&g_udr_lock, flags);
    return found;
}

/* Hardware presence probe kept generic: a virtio-mmio window is present when
 * its magic and a nonzero device id decode.  Other declared windows count as
 * present. */
static int udriver_policy_present(uint64_t phys)
{
    struct udriver_policy_window *window = udriver_policy_find(phys, 1);
    if (!window || !window->user_owned)
        return 0;
    if (!window->probe_virtio)
        return 1;
    uintptr_t base = PAGE_OFFSET + window->base;
    uint32_t magic = readl((const volatile void *)base);
    uint32_t device = readl((const volatile void *)(base + 0x008));
    return magic == 0x74726976U && device != 0;
}

static int udriver_mmio_allowed(uint64_t phys, uint64_t size)
{
    if (size == 0 || phys + size < phys)
        return 0;
    struct udriver_policy_window *policy = udriver_policy_find(phys, size);
    if (policy)
        return policy->user_owned &&
               !udriver_mmio_kernel_override(phys, size);
    if (current_board && current_board->user_mmio_allowed &&
        current_board->user_mmio_allowed(phys, size) &&
        !udriver_mmio_kernel_override(phys, size))
        return 1;
    for (int i = 0, count = udriver_pci_count(); i < count; i++)
        if (phys >= g_pci_devices[i].bar0_phys &&
            phys + size <= g_pci_devices[i].bar0_phys + g_pci_devices[i].bar0_size)
            return 1;
    return 0;
}

int udriver_mmio_user_owned(uint64_t phys)
{
    struct udriver_policy_window *policy = udriver_policy_find(phys, 1);
    if (policy)
        return policy->user_owned && !udriver_mmio_kernel_override(phys, 1);
    if (current_board && current_board->user_mmio_owned &&
        current_board->user_mmio_owned(phys) &&
        !udriver_mmio_kernel_override(phys, 1))
        return 1;
    return udriver_device_index(phys) >= 0;
}

int udriver_window_present(uint64_t phys)
{
    if (udriver_policy_find(phys, 1))
        return udriver_policy_present(phys) &&
               !udriver_mmio_kernel_override(phys, 1);
    return current_board && current_board->user_mmio_present &&
        !udriver_mmio_kernel_override(phys, 1) &&
        current_board->user_mmio_present(phys);
}

int udriver_match_present(uint32_t bus, uint32_t vendor, uint32_t device)
{
    if (bus == A20_DRIVER_BUS_MMIO)
        return udriver_window_present(vendor);
    if (bus == A20_DRIVER_BUS_PCI &&
        udriver_pci_policy_matches(vendor, device))
        return udriver_pci_prepare();
    return 0;
}

int udriver_map_mmio(mm_struct_t *mm, uint64_t phys, uint64_t size,
                     uint32_t prot, uint64_t *out_va)
{
    if (!mm || !mm->pgdir || !out_va || !size ||
        size > SIZE_MAX - (PAGE_SIZE - 1) || !prot || (prot & ~3U))
        return -1;
    size = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if ((phys & (PAGE_SIZE - 1)) || !udriver_mmio_allowed(phys, size))
        return -1;
    vaddr_t mapped = mm_mmap_physical(mm, 0, (size_t)size, prot, MAP_SHARED,
                                      phys, PTE_DEVICE);
    if (mm_addr_is_error(mapped)) return -1;
    *out_va = mapped;
    return 0;
}

void udriver_revoke_mmio(mm_struct_t *mm, uint64_t phys)
{
#ifndef CONFIG_NOMMU
    if (!mm || !mm->pgdir)
        return;
    for (;;) {
        vaddr_t start = 0;
        size_t length = 0;
        uint64_t flags = spin_lock_irqsave(&mm->lock);
        for (mm_seg_t *vma = mm->mmap; vma; vma = vma->next) {
            if (!(vma->vm_flags & VM_PFNMAP))
                continue;
            int level = 0;
            vaddr_t base = 0;
            size_t leaf_size = 0;
            pte_t *pte = pt_lookup_leaf(mm->pgdir, vma->start, &level,
                                        &base, &leaf_size);
            if (pte && (*pte & PTE_V) && arch_pte_addr(*pte) == phys) {
                start = vma->start;
                length = vma->end - vma->start;
                break;
            }
        }
        spin_unlock_irqrestore(&mm->lock, flags);
        if (!start)
            break;
        if (mm_munmap(mm, start, length) < 0)
            break;
    }
#else
    (void)mm;
    (void)phys;
#endif
}

/* ---- Device ownership claims (docs/zh/hybrid-kernel/04-dual-placement.md) ----
 *
 * A user task may exclusively claim a whitelisted user-owned window.
 * Claims are per-window, idempotent for the owner, and auto-released
 * when the owner dies (udriver_task_cleanup).  Kernel-side read-only
 * probes (e.g. vinput-probe) do not claim; destructive init
 * belongs to the claimant.  The PCI pilot additionally couples ownership to
 * bus mastering, an IOMMU domain and every DMA mapping.
 */
/* User windows are not PCI devices; their ownership is a keyed list rather
 * than a compile-time array. */
struct udriver_window_claim {
    struct udriver_window_claim *next;
    uint64_t base;
    int pid;
};
static struct udriver_window_claim *g_window_claims;
/* PCI claims and their DMA mappings are serialized with requester discovery.
 * The legacy allocation ABI selects the newest claim belonging to its caller. */
struct udriver_dma_entry {
    struct udriver_dma_entry *next;
    struct vmo *vmo;
    uint64_t iova;
    uint32_t npages;
};

struct udriver_pci_claim {
    const struct iommu_ops *ops;
    struct udriver_dma_entry *mappings;
    int owner;
    bool ready;
    uint64_t selected_at;
};

static uint64_t g_claim_sequence;

/* Called after the matching-device count is known.  The claim storage is a
 * boot-lifetime allocation; policies are registered before scanning. */
static int udriver_claims_alloc(unsigned count)
{
    if (!count)
        return 0;
    if (g_pci_claims)
        return count <= g_pci_claim_capacity ? 0 : -ENOSPC;
    g_pci_claims = kcalloc(count, sizeof(*g_pci_claims));
    if (!g_pci_claims)
        return -ENOMEM;
    g_pci_claim_capacity = count;
    return 0;
}

static void udriver_dma_drop_device(struct udriver_pci_claim *claim)
{
    while (claim->mappings) {
        struct udriver_dma_entry *entry = claim->mappings;
        claim->mappings = entry->next;
        vmo_release(entry->vmo);
        kfree(entry);
    }
}

static int udriver_claimed_device(int pid)
{
    int newest = -1;
    for (int i = 0, count = udriver_pci_count(); i < count; i++) {
        struct udriver_pci_claim *claim = &g_pci_claims[i];
        if (claim->owner == pid &&
            (newest < 0 || claim->selected_at > g_pci_claims[newest].selected_at))
            newest = i;
    }
    return newest;
}

static int udriver_claim_device_locked(int di, int pid)
{
    struct udriver_pci_claim *claim = &g_pci_claims[di];
    if (claim->owner && claim->owner != pid)
        return -1;

    uint16_t devid = g_pci_devices[di].devid;
    const struct iommu_ops *ops = claim->ops ? claim->ops : iommu_pci_provider(0, devid);
    if (!ops)
        return -1;
    if (!claim->ready) {
        if (claim->mappings)
            return -1;
        int ret = ops->attach_device(devid, pid);
        if (!ret && pci_user_device_bus_master(devid, 1) < 0)
            ret = ops->detach_device(devid, pid) < 0 ? -EINPROGRESS : -EIO;
        if (ret && ret != -EINPROGRESS) {
            *claim = (struct udriver_pci_claim){0};
            return -1;
        }
        claim->ops = ops;
        claim->owner = pid;
        claim->ready = ret == 0;
    }
    claim->selected_at = ++g_claim_sequence;
    return claim->ready ? 0 : -1;
}

int udriver_claim(uint64_t phys, int pid)
{
    if (pid <= 0)
        return -1;
    int di = udriver_device_index(phys);
    if (di >= 0) {
        driver_discovery_begin();
        int ret = udriver_claim_device_locked(di, pid);
        driver_discovery_end();
        return ret;
    }
    if (!udriver_mmio_user_owned(phys))
        return -2; /* not a user-claimable window */
    struct udriver_window_claim *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return -1;
    entry->base = phys;
    entry->pid = pid;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    for (struct udriver_window_claim *claim = g_window_claims; claim;
         claim = claim->next) {
        if (claim->base != phys)
            continue;
        int ret = claim->pid == pid ? 0 : -1;
        spin_unlock_irqrestore(&g_udr_lock, flags);
        kfree(entry);
        return ret;
    }
    entry->next = g_window_claims;
    g_window_claims = entry;
    spin_unlock_irqrestore(&g_udr_lock, flags);
    return 0;
}

int udriver_release(uint64_t phys, int pid)
{
    int di = udriver_device_index(phys);
    if (di >= 0) {
        driver_discovery_begin();
        struct udriver_pci_claim *claim = &g_pci_claims[di];
        if (pid <= 0 || claim->owner != pid) {
            driver_discovery_end();
            return -1;
        }
        uint16_t devid = g_pci_devices[di].devid;
        claim->ready = false;
        pci_user_device_bus_master(devid, 0);
        if (claim->ops->detach_device(devid, pid) < 0) {
            driver_discovery_end();
            return -1;
        }
        udriver_dma_drop_device(claim);
        *claim = (struct udriver_pci_claim){0};
        driver_discovery_end();
        return 0;
    }
    if (!udriver_mmio_user_owned(phys))
        return -2;
    struct udriver_window_claim *dead = NULL;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    for (struct udriver_window_claim **at = &g_window_claims; *at;
         at = &(*at)->next) {
        if ((*at)->base != phys)
            continue;
        if ((*at)->pid != pid) {
            spin_unlock_irqrestore(&g_udr_lock, flags);
            return -1;
        }
        dead = *at;
        *at = dead->next;
        break;
    }
    spin_unlock_irqrestore(&g_udr_lock, flags);
    if (!dead)
        return 0;
    kfree(dead);
    return 0;
}

/* Owner pid of the window containing @phys, 0 if unclaimed, -1 if not
 * a user-claimable window.  For kernel probes and diagnostics. */
int udriver_claim_owner(uint64_t phys)
{
    int di = udriver_device_index(phys);
    if (di >= 0) {
        driver_discovery_begin();
        const struct udriver_pci_claim *claim = &g_pci_claims[di];
        int owner = claim->ready ? claim->owner : -claim->owner;
        driver_discovery_end();
        return owner;
    }
    if (!udriver_mmio_user_owned(phys))
        return -1;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    int owner = 0;
    for (struct udriver_window_claim *claim = g_window_claims; claim;
         claim = claim->next)
        if (claim->base == phys) {
            owner = claim->pid;
            break;
        }
    spin_unlock_irqrestore(&g_udr_lock, flags);
    return owner;
}

int udriver_device_get_info(uint32_t bus, uint32_t vendor, uint32_t device,
                            uint32_t index, int pid,
                            udriver_device_info_t *out)
{
    if (!out || bus != A20_DRIVER_BUS_PCI ||
        !udriver_pci_policy_matches(vendor, device) ||
        !udriver_pci_prepare() || index >= (uint32_t)udriver_pci_count())
        return -1;
    pci_user_device_info_t *dev = &g_pci_devices[index];
    if (dev->vendor != vendor || dev->device != device)
        return -1;
    memset(out, 0, sizeof(*out));
    out->flags = UDRIVER_DEVICE_F_IOMMU;
    out->devid = dev->devid;
    out->irq = dev->irq;
    out->mmio_base = dev->bar0_phys;
    out->mmio_size = dev->bar0_size;

    driver_discovery_begin();
    struct udriver_pci_claim *claim = &g_pci_claims[index];
    if (pid > 0 && claim->owner == pid) {
        struct iommu_fault fault = {0};
        int ret = claim->ops->fault_poll(dev->devid, pid, &fault);
        if (ret < 0) {
            driver_discovery_end();
            return -1;
        }
        out->fault_count = fault.count;
        out->fault_cause = fault.cause;
        out->fault_iova = fault.iova;
        if (fault.blocked) {
            claim->ready = false;
            out->flags |= UDRIVER_DEVICE_F_BLOCKED;
            pci_user_device_bus_master(dev->devid, 0);
        }
    }
    driver_discovery_end();
    return 0;
}

static struct udriver_dma_entry **udriver_find_dma(int pid, struct vmo *vmo,
                                                    int *device_index)
{
    for (int i = 0, count = udriver_pci_count(); i < count; i++) {
        struct udriver_pci_claim *claim = &g_pci_claims[i];
        if (claim->owner != pid)
            continue;
        for (struct udriver_dma_entry **link = &claim->mappings; *link;
             link = &(*link)->next) {
            if ((*link)->vmo == vmo) {
                *device_index = i;
                return link;
            }
        }
    }
    return NULL;
}

bool udriver_dma_requires_iommu(int pid)
{
    if (pid <= 0)
        return false;
    driver_discovery_begin();
    bool isolated = udriver_claimed_device(pid) >= 0;
    driver_discovery_end();
    return isolated;
}

static int udriver_dma_map_locked(struct vmo *vmo, int pid, uint64_t *out_iova)
{
    int di;
    struct udriver_dma_entry **existing = udriver_find_dma(pid, vmo, &di);
    if (existing) {
        if (!g_pci_claims[di].ready)
            return -1;
        *out_iova = (*existing)->iova;
        return 0;
    }
    di = udriver_claimed_device(pid);
    if (di < 0)
        return vmo->type == VMO_CONTIGUOUS ? 1 : -1;

    struct udriver_pci_claim *claim = &g_pci_claims[di];
    if (!claim->ready || vmo->type != VMO_RESIDENT)
        return -1;
    uint64_t flags = spin_lock_irqsave(&vmo->lock);
    uint32_t count = vmo->page_count;
    spin_unlock_irqrestore(&vmo->lock, flags);
    if (!count || count > VMO_PIN_MAX_PAGES)
        return -1;

    struct udriver_dma_entry *entry = kmalloc(sizeof(*entry));
    pfn_t *pages = kmalloc(count * sizeof(*pages));
    if (!entry || !pages) {
        kfree(entry);
        kfree(pages);
        return -1;
    }
    uint64_t iova = 0;
    int ret = vmo_pin_pages(vmo, 0, count, pages);
    if (!ret) {
        ret = claim->ops->map_pages(g_pci_devices[di].devid, pid, pages, count, &iova);
        frame_put_many(pages, count);
    }
    kfree(pages);
    if (ret) {
        if (ret == -EINPROGRESS) {
            claim->ready = false;
            pci_user_device_bus_master(g_pci_devices[di].devid, 0);
        }
        kfree(entry);
        return -1;
    }
    vmo_ref(vmo);
    *entry = (struct udriver_dma_entry){
        .next = claim->mappings, .vmo = vmo, .iova = iova, .npages = count,
    };
    claim->mappings = entry;
    *out_iova = iova;
    return 0;
}

/* Return 1 for a caller using the legacy physical DMA heap, 0 for IOVA. */
int udriver_dma_map(struct vmo *vmo, int pid, uint64_t *out_iova)
{
    if (!vmo || !out_iova || pid <= 0)
        return -1;
    *out_iova = 0;
    driver_discovery_begin();
    int ret = udriver_dma_map_locked(vmo, pid, out_iova);
    driver_discovery_end();
    return ret;
}

int udriver_dma_address(struct vmo *vmo, int pid, uint32_t page,
                        uint64_t *out_addr)
{
    if (!vmo || !out_addr || pid <= 0)
        return -1;
    driver_discovery_begin();
    int di;
    struct udriver_dma_entry **link = udriver_find_dma(pid, vmo, &di);
    int ret;
    if (link) {
        struct udriver_dma_entry *entry = *link;
        ret = -1;
        if (g_pci_claims[di].ready && page < entry->npages) {
            *out_addr = entry->iova + (uint64_t)page * PAGE_SIZE;
            ret = 0;
        }
    } else {
        ret = vmo->type == VMO_CONTIGUOUS && udriver_claimed_device(pid) < 0 ? 1 : -1;
    }
    driver_discovery_end();
    return ret;
}

int udriver_dma_unmap(struct vmo *vmo, int pid)
{
    if (!vmo || pid <= 0)
        return -1;
    driver_discovery_begin();
    int di;
    struct udriver_dma_entry **link = udriver_find_dma(pid, vmo, &di);
    if (!link) {
        /* A successfully detached claim already removed its translations. */
        driver_discovery_end();
        return 1;
    }
    struct udriver_dma_entry *entry = *link;
    int ret = g_pci_claims[di].ops->unmap_pages(g_pci_devices[di].devid, pid,
                                               entry->iova, entry->npages);
    if (!ret) {
        *link = entry->next;
    } else {
        g_pci_claims[di].ready = false;
        pci_user_device_bus_master(g_pci_devices[di].devid, 0);
    }
    driver_discovery_end();
    if (ret)
        return -1;
    vmo_release(entry->vmo);
    kfree(entry);
    return 0;
}

/* ---- IRQ → event queue delivery ---- */

/* Registrations are allocated on demand.  The old eight-slot array silently
 * failed the ninth line and made the number of user drivers a compile-time
 * constant. */
typedef struct udriver_irq_entry {
    struct udriver_irq_entry *next;
    uint32_t         irq;
    a20_eventq_t    *queue;      /* referenced while registered */
    uint64_t         user_data;
    int              owner_pid;
} udriver_irq_entry_t;

static udriver_irq_entry_t *g_udr_irqs;

static int udriver_irq_thunk(int irq, void *priv)
{
    udriver_irq_entry_t *e = (udriver_irq_entry_t *)priv;
    /* Mask at the irqchip first so a level-triggered line cannot storm
     * while the user handler works; it re-arms via udriver_irq_ack(). */
    irq_disable((uint32_t)irq);
    if (e)
        a20_event_notify((void *)(uintptr_t)e->irq, A20_OBJ_DEVICE,
                         A20_EVENT_SIGNALED, e->user_data, 0);
    return 0;
}

int udriver_irq_listen(uint32_t irq, a20_eventq_t *queue,
                       uint64_t user_data, int owner_pid)
{
    if (!queue || irq == 0 || irq >= 1024)
        return -1;

    udriver_irq_entry_t *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return -1;
    *entry = (udriver_irq_entry_t){
        .irq = irq, .queue = queue, .user_data = user_data,
        .owner_pid = owner_pid,
    };

    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    for (udriver_irq_entry_t *e = g_udr_irqs; e; e = e->next) {
        if (e->irq == irq) {
            spin_unlock_irqrestore(&g_udr_lock, flags);
            kfree(entry);
            return -1; /* already bound */
        }
    }
    entry->next = g_udr_irqs;
    g_udr_irqs = entry;
    a20_objstat_add(&g_a20_objstats.irq_bindings, 1);
    spin_unlock_irqrestore(&g_udr_lock, flags);

    refcount_inc(&queue->refcount);
    /* The syscall installs the event watch before its first ack unmasks the
     * line. A pending interrupt must not be delivered into an unwatched queue.
     * Keep the line masked after dispatch until the user acknowledges it. */
    if (request_irq(irq, udriver_irq_thunk,
                    IRQF_NO_AUTO_ENABLE | IRQF_ONESHOT, entry) < 0) {
        flags = spin_lock_irqsave(&g_udr_lock);
        for (udriver_irq_entry_t **at = &g_udr_irqs; *at; at = &(*at)->next) {
            if (*at == entry) {
                *at = entry->next;
                break;
            }
        }
        a20_objstat_add(&g_a20_objstats.irq_bindings, -1);
        spin_unlock_irqrestore(&g_udr_lock, flags);
        a20_eventq_release(queue);
        kfree(entry);
        return -1;
    }
    return 0;
}

static udriver_irq_entry_t *udriver_find_irq(uint32_t irq)
{
    for (udriver_irq_entry_t *e = g_udr_irqs; e; e = e->next)
        if (e->irq == irq)
            return e;
    return NULL;
}

int udriver_irq_ack(uint32_t irq)
{
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    udriver_irq_entry_t *e = udriver_find_irq(irq);
    spin_unlock_irqrestore(&g_udr_lock, flags);
    if (!e)
        return -1;
    irq_enable(irq);
    return 0;
}

int udriver_irq_unlisten(uint32_t irq)
{
    udriver_irq_entry_t *dead = NULL;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    for (udriver_irq_entry_t **at = &g_udr_irqs; *at; at = &(*at)->next) {
        if ((*at)->irq == irq) {
            dead = *at;
            *at = dead->next;
            a20_objstat_add(&g_a20_objstats.irq_bindings, -1);
            break;
        }
    }
    spin_unlock_irqrestore(&g_udr_lock, flags);
    if (!dead)
        return -1;
    a20_eventq_t *queue = dead->queue;
    free_irq(irq, dead);
    kfree(dead);
    if (queue)
        a20_eventq_release(queue);
    return 0;
}

void udriver_task_cleanup(int pid)
{
    /* Stop DMA and tear down translations before dropping the VMO pins.  A
     * process may own more than one device; each claim is released through its
     * own domain. */
    for (int di = 0, count = udriver_pci_count(); di < count; di++)
        (void)udriver_release(g_pci_devices[di].bar0_phys, pid);

    for (;;) {
        struct udriver_window_claim *dead = NULL;
        uint64_t flags = spin_lock_irqsave(&g_udr_lock);
        for (struct udriver_window_claim **at = &g_window_claims; *at;
             at = &(*at)->next) {
            if ((*at)->pid != pid)
                continue;
            dead = *at;
            *at = dead->next;
            break;
        }
        spin_unlock_irqrestore(&g_udr_lock, flags);
        if (!dead)
            break;
        kfree(dead);
    }

    for (;;) {
        udriver_irq_entry_t *dead = NULL;
        uint64_t flags = spin_lock_irqsave(&g_udr_lock);
        for (udriver_irq_entry_t **at = &g_udr_irqs; *at; at = &(*at)->next) {
            if ((*at)->owner_pid != pid)
                continue;
            dead = *at;
            *at = dead->next;
            a20_objstat_add(&g_a20_objstats.irq_bindings, -1);
            break;
        }
        spin_unlock_irqrestore(&g_udr_lock, flags);
        if (!dead)
            break;
        uint32_t irq = dead->irq;
        a20_eventq_t *queue = dead->queue;
        free_irq(irq, dead);
        kfree(dead);
        if (queue)
            a20_eventq_release(queue);
    }
}
