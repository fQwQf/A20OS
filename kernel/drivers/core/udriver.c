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

#define UDRIVER_EDU_VENDOR 0x1234u
#define UDRIVER_EDU_DEVICE 0x11e8u

/* Every matching PCI function the user-driver path can claim.  Each has its
 * own BAR window and (on a RISC-V IOMMU board) its own translation domain, so
 * one process may own several of them at once. */
#define UDRIVER_EDU_MAX 4

static pci_user_device_info_t g_edu[UDRIVER_EDU_MAX];
static int g_edu_count = -1;    /* -1: not scanned yet */

static int udriver_edu_count(void)
{
    return __atomic_load_n(&g_edu_count, __ATOMIC_ACQUIRE);
}

static int udriver_edu_prepare(void)
{
    driver_discovery_begin();
    int count = udriver_edu_count();
    if (count < 0) {
        count = 0;
        for (unsigned i = 0; i < UDRIVER_EDU_MAX; i++) {
            if (pci_user_device_find_index(UDRIVER_EDU_VENDOR,
                                           UDRIVER_EDU_DEVICE, i, &g_edu[i]) < 0)
                break;
            /* Keep DMA disabled until a process owns an IOMMU domain. */
            if (pci_user_device_bus_master(g_edu[i].devid, 0) < 0)
                break;
            count++;
        }
        __atomic_store_n(&g_edu_count, count, __ATOMIC_RELEASE);
    }
    driver_discovery_end();
    return count > 0;
}

static int udriver_device_index(uint64_t phys)
{
    for (int i = 0, count = udriver_edu_count(); i < count; i++)
        if (phys >= g_edu[i].bar0_phys &&
            phys < g_edu[i].bar0_phys + g_edu[i].bar0_size)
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

static int udriver_mmio_allowed(uint64_t phys, uint64_t size)
{
    if (size == 0 || phys + size < phys)
        return 0;
    if (current_board && current_board->user_mmio_allowed &&
        current_board->user_mmio_allowed(phys, size) &&
        !udriver_mmio_kernel_override(phys, size))
        return 1;
    for (int i = 0, count = udriver_edu_count(); i < count; i++)
        if (phys >= g_edu[i].bar0_phys &&
            phys + size <= g_edu[i].bar0_phys + g_edu[i].bar0_size)
            return 1;
    return 0;
}

int udriver_mmio_user_owned(uint64_t phys)
{
    if (current_board && current_board->user_mmio_owned &&
        current_board->user_mmio_owned(phys) &&
        !udriver_mmio_kernel_override(phys, 1))
        return 1;
    return udriver_device_index(phys) >= 0;
}

int udriver_window_present(uint64_t phys)
{
    return current_board && current_board->user_mmio_present &&
        !udriver_mmio_kernel_override(phys, 1) &&
        current_board->user_mmio_present(phys);
}

int udriver_match_present(uint32_t bus, uint32_t vendor, uint32_t device)
{
    if (bus == A20_DRIVER_BUS_MMIO)
        return udriver_window_present(vendor);
    if (bus == A20_DRIVER_BUS_PCI && vendor == UDRIVER_EDU_VENDOR &&
        device == UDRIVER_EDU_DEVICE)
        return udriver_edu_prepare();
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
#define UDRIVER_CLAIM_MAX 8

static spinlock_t g_udr_lock = SPINLOCK_INIT;
/* Board-specific user windows (not PCI devices) keep using this table. */
static int g_window_claim_pid[UDRIVER_CLAIM_MAX]; /* 0 = unclaimed */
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

static struct udriver_pci_claim g_pci_claims[UDRIVER_EDU_MAX];
static uint64_t g_claim_sequence;

static int udriver_window_index(uint64_t phys)
{
    if (current_board && current_board->user_mmio_index &&
        !udriver_mmio_kernel_override(phys, 1)) {
        int index = current_board->user_mmio_index(phys);
        if (index >= 0 && index < UDRIVER_CLAIM_MAX)
            return index;
    }
    return -1;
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
    for (int i = 0, count = udriver_edu_count(); i < count; i++) {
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

    uint16_t devid = g_edu[di].devid;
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
    int idx = udriver_window_index(phys);
    if (idx < 0)
        return -2; /* not a user-claimable window */
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    if (g_window_claim_pid[idx] == pid) {
        spin_unlock_irqrestore(&g_udr_lock, flags);
        return 0;
    }
    if (g_window_claim_pid[idx] != 0) {
        spin_unlock_irqrestore(&g_udr_lock, flags);
        return -1;
    }
    g_window_claim_pid[idx] = pid;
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
        uint16_t devid = g_edu[di].devid;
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
    int idx = udriver_window_index(phys);
    if (idx < 0)
        return -2;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    if (g_window_claim_pid[idx] != pid) {
        spin_unlock_irqrestore(&g_udr_lock, flags);
        return -1;
    }
    g_window_claim_pid[idx] = 0;
    spin_unlock_irqrestore(&g_udr_lock, flags);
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
    int idx = udriver_window_index(phys);
    if (idx < 0)
        return -1;
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    int owner = g_window_claim_pid[idx];
    spin_unlock_irqrestore(&g_udr_lock, flags);
    return owner;
}

int udriver_device_get_info(uint32_t bus, uint32_t vendor, uint32_t device,
                            uint32_t index, int pid,
                            udriver_device_info_t *out)
{
    if (!out || bus != A20_DRIVER_BUS_PCI ||
        vendor != UDRIVER_EDU_VENDOR || device != UDRIVER_EDU_DEVICE ||
        !udriver_edu_prepare() || index >= (uint32_t)udriver_edu_count())
        return -1;
    pci_user_device_info_t *dev = &g_edu[index];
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
    for (int i = 0, count = udriver_edu_count(); i < count; i++) {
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
        ret = claim->ops->map_pages(g_edu[di].devid, pid, pages, count, &iova);
        frame_put_many(pages, count);
    }
    kfree(pages);
    if (ret) {
        if (ret == -EINPROGRESS) {
            claim->ready = false;
            pci_user_device_bus_master(g_edu[di].devid, 0);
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
    int ret = g_pci_claims[di].ops->unmap_pages(g_edu[di].devid, pid,
                                               entry->iova, entry->npages);
    if (!ret) {
        *link = entry->next;
    } else {
        g_pci_claims[di].ready = false;
        pci_user_device_bus_master(g_edu[di].devid, 0);
    }
    driver_discovery_end();
    if (ret)
        return -1;
    vmo_release(entry->vmo);
    kfree(entry);
    return 0;
}

/* ---- IRQ → event queue delivery ---- */

#define UDRIVER_IRQ_MAX 8

typedef struct {
    uint32_t         irq;
    a20_eventq_t    *queue;      /* referenced while registered */
    uint64_t         user_data;
    int              owner_pid;
    uint8_t          active;
} udriver_irq_entry_t;

static udriver_irq_entry_t g_udr_irq[UDRIVER_IRQ_MAX];

static int udriver_irq_thunk(int irq, void *priv)
{
    udriver_irq_entry_t *e = (udriver_irq_entry_t *)priv;
    /* Mask at the irqchip first so a level-triggered line cannot storm
     * while the user handler works; it re-arms via udriver_irq_ack(). */
    irq_disable((uint32_t)irq);
    if (e->active)
        a20_event_notify((void *)(uintptr_t)e->irq, A20_OBJ_DEVICE,
                         A20_EVENT_SIGNALED, e->user_data, 0);
    return 0;
}

int udriver_irq_listen(uint32_t irq, a20_eventq_t *queue,
                       uint64_t user_data, int owner_pid)
{
    if (!queue || irq == 0 || irq >= 1024)
        return -1;

    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    udriver_irq_entry_t *slot = NULL;
    for (unsigned i = 0; i < UDRIVER_IRQ_MAX; i++) {
        if (g_udr_irq[i].active && g_udr_irq[i].irq == irq) {
            spin_unlock_irqrestore(&g_udr_lock, flags);
            return -1; /* already bound */
        }
        if (!g_udr_irq[i].active && !slot)
            slot = &g_udr_irq[i];
    }
    if (!slot) {
        spin_unlock_irqrestore(&g_udr_lock, flags);
        return -1;
    }

    slot->irq = irq;
    slot->queue = queue;
    slot->user_data = user_data;
    slot->owner_pid = owner_pid;
    slot->active = 1;
    a20_objstat_add(&g_a20_objstats.irq_bindings, 1);
    spin_unlock_irqrestore(&g_udr_lock, flags);

    refcount_inc(&queue->refcount);
    /* The syscall installs the event watch before its first ack unmasks the
     * line. A pending interrupt must not be delivered into an unwatched queue.
     * Keep the line masked after dispatch until the user acknowledges it. */
    if (request_irq(irq, udriver_irq_thunk,
                    IRQF_NO_AUTO_ENABLE | IRQF_ONESHOT, slot) < 0) {
        flags = spin_lock_irqsave(&g_udr_lock);
        slot->active = 0;
        a20_objstat_add(&g_a20_objstats.irq_bindings, -1);
        spin_unlock_irqrestore(&g_udr_lock, flags);
        a20_eventq_release(queue);
        return -1;
    }
    return 0;
}

static udriver_irq_entry_t *udriver_find_irq(uint32_t irq)
{
    for (unsigned i = 0; i < UDRIVER_IRQ_MAX; i++)
        if (g_udr_irq[i].active && g_udr_irq[i].irq == irq)
            return &g_udr_irq[i];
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
    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    udriver_irq_entry_t *e = udriver_find_irq(irq);
    a20_eventq_t *queue = NULL;
    if (e) {
        e->active = 0;
        queue = e->queue;
        e->queue = NULL;
        a20_objstat_add(&g_a20_objstats.irq_bindings, -1);
    }
    spin_unlock_irqrestore(&g_udr_lock, flags);
    if (!e)
        return -1;
    free_irq(irq, e);
    if (queue)
        a20_eventq_release(queue);
    return 0;
}

void udriver_task_cleanup(int pid)
{
    a20_eventq_t *dead[UDRIVER_IRQ_MAX];
    uint32_t irqs[UDRIVER_IRQ_MAX];
    void *privs[UDRIVER_IRQ_MAX];
    unsigned n = 0;

    /* Stop DMA and tear down translations before dropping the VMO pins.  A
     * process may own more than one device; each claim is released through its
     * own domain. */
    for (int di = 0, count = udriver_edu_count(); di < count; di++)
        (void)udriver_release(g_edu[di].bar0_phys, pid);

    uint64_t flags = spin_lock_irqsave(&g_udr_lock);
    for (unsigned i = 0; i < UDRIVER_CLAIM_MAX; i++)
        if (g_window_claim_pid[i] == pid)
            g_window_claim_pid[i] = 0;
    for (unsigned i = 0; i < UDRIVER_IRQ_MAX; i++) {
        if (g_udr_irq[i].active && g_udr_irq[i].owner_pid == pid) {
            g_udr_irq[i].active = 0;
            dead[n] = g_udr_irq[i].queue;
            irqs[n] = g_udr_irq[i].irq;
            privs[n] = &g_udr_irq[i];
            g_udr_irq[i].queue = NULL;
            a20_objstat_add(&g_a20_objstats.irq_bindings, -1);
            n++;
        }
    }
    spin_unlock_irqrestore(&g_udr_lock, flags);

    for (unsigned i = 0; i < n; i++) {
        free_irq(irqs[i], privs[i]);
        if (dead[i])
            a20_eventq_release(dead[i]);
    }
}
