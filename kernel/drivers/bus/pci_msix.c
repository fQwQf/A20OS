/*
 * MSI-X capability handling.
 *
 * The kernel's interrupt model delivers every device interrupt on a numbered
 * line that an irqchip routes; a request_irq() handler sits behind that line.
 * MSI-X replaces the wiring with a memory write the device performs itself, so
 * this file's whole job is to make the device's table describe vectors that the
 * existing dispatch path already understands: address from the platform, data
 * = the IRQ line id, and an entry that stays masked until a handler exists.
 *
 * Everything here is capability-driven.  A function with no MSI-X capability,
 * a platform with no arch_msix_message_address(), or a driver that never asks
 * for vectors leaves the device exactly as it was found, and the caller keeps
 * its INTx or completion-polling path.
 */
#include "drivers/core/driver_core.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/bus/pci_bus.h"
#include "drivers/bus/pci_msix.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"

/* One record per MSI-X function the kernel has programmed.  The table address
 * is resolved once, at enable time: the BARs are already assigned by then and
 * relocating a device with a live table behind it is not something a hot-unplug
 * path does.  Records are keyed by the published device_t, whose address is
 * stable for as long as the function stays enumerated, so no part of the
 * enumeration record's private layout has to be visible here. */
typedef struct pci_msix_state {
    struct pci_msix_state *next;
    device_t *dev;
    uint8_t  table_size;
    uint8_t  table_bir;
    uint32_t table_offset;
    uintptr_t table;          /* kernel address of entry 0 */
    unsigned programed;       /* entries written by pci_msix_program_vector() */
    /* Per-entry destination.  Index and vector are recorded here rather than
     * re-derived because moving an entry needs the vector it carries and the
     * CPU it currently points at, and neither is recoverable from the table
     * once a later entry has been programmed. */
    int16_t  target_cpu[PCI_MSIX_AFFINITY_VECTORS];
    uint16_t vector[PCI_MSIX_AFFINITY_VECTORS];
} pci_msix_state_t;

static pci_msix_state_t *g_msix;
static mutex_t g_msix_lock = MUTEX_INIT;

/* IRQ-vector ownership is separate from the table state: a driver may call
 * pci_msix_disable() before remove returns, and the bus cleanup must still
 * find the range to return. */
struct pci_msix_vectors {
    struct pci_msix_vectors *next;
    device_t *dev;
    int base;
    unsigned count;
};
static struct pci_msix_vectors *g_msix_vectors;
static struct pci_msix_vectors g_msix_last_freed;
static mutex_t g_msix_vectors_lock = MUTEX_INIT;

static pci_msix_state_t *msix_state_locked(device_t *dev, int create);

int __attribute__((weak)) arch_msix_message_address(uint32_t vector, int cpu,
                                                   uint32_t *addr_lo,
                                                   uint32_t *addr_hi)
{
    (void)vector;
    (void)cpu;
    (void)addr_lo;
    (void)addr_hi;
    return -EOPNOTSUPP;
}

int __attribute__((weak)) arch_msix_vector_setup(uint32_t vector, int cpu,
                                                 int masked)
{
    (void)vector;
    (void)cpu;
    (void)masked;
    return -EOPNOTSUPP;
}

int __attribute__((weak)) arch_irq_msix_cpu_count(void)
{
    /* No per-CPU destination: the only legal target is the boot processor,
     * which is also where every vector already sits. */
    return 1;
}

int pci_msix_capability(const device_t *dev, pci_msix_info_t *out)
{
    if (!dev || !out)
        return -EINVAL;

    uint8_t offset = pci_find_capability(dev, PCI_CAP_ID_MSIX);
    if (!offset)
        return -ENODEV;

    uint16_t control = pci_cfg_read16(dev, (uint32_t)offset +
                                      PCI_MSIX_CAP_MESSAGE_CONTROL);
    uint32_t message_addr_lo = pci_cfg_read32(dev, (uint32_t)offset +
                                              PCI_MSIX_CAP_MESSAGE_ADDR_LO);
    uint32_t vector_control = pci_cfg_read32(dev, (uint32_t)offset +
                                             PCI_MSIX_CAP_VECTOR_CONTROL);
    uint32_t pba_control = pci_cfg_read32(dev, (uint32_t)offset +
                                          PCI_MSIX_CAP_PBA_CONTROL);

    out->cap_offset = offset;
    out->table_size = (uint8_t)((control & PCI_MSIX_TABLE_SIZE_MASK) + 1U);
    out->enabled    = (control & PCI_MSIX_ENABLE) ? 1 : 0;

    /*
     * The table's home is named in Vector Control: bits 3:1 the BAR, bits 31:12
     * the offset within it.  That register is firmware-writable, and on a
     * firmwareless boot it reads zero for every device -- which does not mean
     * "the table is at BAR0+0", it means nobody wrote it down.
     *
     * The Message Address Lower field is the other place a device states the
     * same thing, in the same BIR/offset encoding, and it is a device ROM field
     * that no firmware touches.  A device whose firmware did program Vector
     * Control is believed first, since that is the architecturally defined
     * source; when it is silent we fall back to the field the device itself
     * published.  Rejecting the all-zero case is what keeps a device that
     * published neither from having its table programmed over BAR0, which for
     * an I/O window would mean writing over live device registers.
     */
    if (vector_control != 0U) {
        out->table_bir = (uint8_t)((vector_control >> PCI_MSIX_BIR_SHIFT) &
                                   PCI_MSIX_BIR_MASK);
        out->table_offset = (vector_control & PCI_MSIX_VC_OFFSET_MASK) <<
                            PCI_MSIX_OFFSET_SHIFT;
        out->from_vector_ctrl = 1;
    } else {
        out->table_bir = (uint8_t)((message_addr_lo >>
                                    PCI_MSIX_LEGACY_BIR_SHIFT) &
                                   PCI_MSIX_LEGACY_BIR_MASK);
        out->table_offset = message_addr_lo & PCI_MSIX_LEGACY_OFFSET_MASK;
        out->from_vector_ctrl = 0;
    }
    out->pba_bir    = (uint8_t)((pba_control >> PCI_MSIX_BIR_SHIFT) &
                                PCI_MSIX_BIR_MASK);

    /* A table of zero entries cannot exist -- the field is N-1 -- and a table
     * larger than 2048 would run past the PBA the size field implies. */
    if (out->table_size == 0)
        return -EINVAL;
    return 0;
}

static pci_msix_state_t *msix_state_locked(device_t *dev, int create)
{
    if (!dev)
        return NULL;

    for (pci_msix_state_t *st = g_msix; st; st = st->next)
        if (st->dev == dev)
            return st;
    if (!create)
        return NULL;

    pci_msix_state_t *st = kcalloc(1, sizeof(*st));
    if (!st)
        return NULL;
    st->dev = dev;
    st->next = g_msix;
    g_msix = st;
    return st;
}

static void msix_state_remove_locked(device_t *dev)
{
    for (pci_msix_state_t **at = &g_msix; *at; at = &(*at)->next) {
        if ((*at)->dev != dev)
            continue;
        pci_msix_state_t *dead = *at;
        *at = dead->next;
        kfree(dead);
        return;
    }
}

static void msix_control_write(const device_t *dev, uint8_t offset,
                               uint16_t set, uint16_t clear)
{
    uint16_t control = pci_cfg_read16(dev, (uint32_t)offset +
                                      PCI_MSIX_CAP_MESSAGE_CONTROL);
    control = (uint16_t)((control & ~clear) | set);
    pci_cfg_write16(dev, (uint32_t)offset + PCI_MSIX_CAP_MESSAGE_CONTROL,
                    control);
}

int pci_msix_enable(device_t *dev, unsigned vectors)
{
    pci_msix_info_t info;
    int r = pci_msix_capability(dev, &info);
    if (r)
        return r;

    uint32_t addr_lo, addr_hi;
    if (arch_msix_message_address(0, PCI_MSIX_CPU_BOOT, &addr_lo, &addr_hi) < 0) {
        klog_event(KLOG_INFO, "MSI-X", "%s: platform has no message-signalled interrupt path\n",
                   dev->name);
        return -EOPNOTSUPP;
    }
    if (vectors == 0 || vectors > info.table_size) {
        klog_event(KLOG_ERR, "MSI-X", "%s: %u vectors requested, table has %u\n",
                   dev->name, vectors, info.table_size);
        return -EINVAL;
    }

    /* Neither field names a table: there is nothing to program.  Saying so is
     * the honest answer -- guessing BIR 0 here would write entries over
     * whatever BAR0 happens to hold. */
    if (info.table_bir == 0 && info.table_offset == 0) {
        klog_event(KLOG_INFO, "MSI-X", "%s: capability names no table (Vector Control and "
                   "Message Address Low both read zero); keeping the legacy "
                   "interrupt path\n", dev->name);
        return -EOPNOTSUPP;
    }

    resource_t *res = pci_get_bar_resource(dev, info.table_bir);
    if (!res) {
        klog_event(KLOG_ERR, "MSI-X", "%s: table BIR %u is not an assigned memory BAR\n",
                   dev->name, info.table_bir);
        return -EINVAL;
    }

    uintptr_t mapping = (uintptr_t)pci_map_bar(dev, info.table_bir);
    if (!mapping)
        return -EIO;

    mutex_lock(&g_msix_lock);
    pci_msix_state_t *st = msix_state_locked(dev, 1);
    if (!st) {
        mutex_unlock(&g_msix_lock);
        return -ENOMEM;
    }

    /* Quiesce before touching anything: clearing Enable while a change is
     * half-written is exactly how a device ends up posting a message with a
     * stale data value. */
    msix_control_write(dev, info.cap_offset,
                       PCI_MSIX_FUNCTION_MASK, PCI_MSIX_ENABLE);

    st->table_size = info.table_size;
    st->table = mapping + info.table_offset;
    st->programed = 0;
    mutex_unlock(&g_msix_lock);

    klog_event(KLOG_INFO, "MSI-X", "%s: capability at 0x%02x, table %u entries in BAR%u+0x%x "
               "(%s, pba BAR%u), %u requested\n",
               dev->name, info.cap_offset, info.table_size, info.table_bir,
               info.table_offset,
               info.from_vector_ctrl ? "Vector Control"
                                     : "Message Address Low",
               info.pba_bir, vectors);
    return 0;
}

int pci_msix_program_vector(device_t *dev, unsigned index, uint32_t vector)
{
    mutex_lock(&g_msix_lock);
    pci_msix_state_t *st = msix_state_locked(dev, 0);
    if (!st || !st->table || index >= st->table_size) {
        mutex_unlock(&g_msix_lock);
        return -EINVAL;
    }

    uint32_t addr_lo, addr_hi;
    int r = arch_msix_message_address(vector, PCI_MSIX_CPU_BOOT, &addr_lo,
                                      &addr_hi);
    if (r) {
        mutex_unlock(&g_msix_lock);
        return r;
    }

    volatile uint32_t *entry = (volatile uint32_t *)
        (st->table + (uintptr_t)index * 16U);

    /* The local controller entry has to be armed before the device can post a
     * message for this vector, and it starts masked for the same reason the
     * table entry does: request_irq() is what unmasks either. */
    r = arch_msix_vector_setup(vector, PCI_MSIX_CPU_BOOT, 1);
    if (r) {
        mutex_unlock(&g_msix_lock);
        return r;
    }

    writel(addr_lo, (volatile void *)&entry[0]);
    writel(addr_hi, (volatile void *)&entry[1]);
    writel(vector, (volatile void *)&entry[2]);
    writel(PCI_MSIX_ENTRY_MASK, (volatile void *)&entry[3]);

    /* Read the entry back before believing it.  Writing to the wrong window is
     * the failure this whole layer exists to prevent, and it is silent: a
     * device that ignores the write simply never interrupts, while a device
     * whose BAR is a different register file is now corrupt.  The message
     * fields are what decide delivery, so those are the ones checked here. */
    if (entry[0] != addr_lo || entry[1] != addr_hi || entry[2] != vector ||
        (entry[3] & ((uint32_t)PCI_MSIX_BIR_MASK << PCI_MSIX_BIR_SHIFT))) {
        klog_event(KLOG_ERR, "MSI-X", "%s: entry %u read back %08x %08x %08x %08x after "
                   "writing %08x %08x %08x %08x; this window is not an MSI-X "
                   "table\n",
                   dev->name, index, entry[0], entry[1], entry[2], entry[3],
                   addr_lo, addr_hi, vector, PCI_MSIX_ENTRY_MASK);
        mutex_unlock(&g_msix_lock);
        return -EIO;
    }

    if (index >= st->programed)
        st->programed = index + 1U;
    if (index < PCI_MSIX_AFFINITY_VECTORS) {
        st->vector[index] = (uint16_t)vector;
        st->target_cpu[index] = PCI_MSIX_CPU_BOOT;
    }
    mutex_unlock(&g_msix_lock);
    return 0;
}

static void msix_set_vector_mask_state(pci_msix_state_t *st, unsigned index,
                                       int masked)
{
    if (!st || !st->table || index >= st->table_size)
        return;

    volatile uint32_t *ctrl = (volatile uint32_t *)
        (st->table + (uintptr_t)index * 16U + PCI_MSIX_ENTRY_CTRL);
    uint32_t value = *ctrl;
    /* BIR lives in Vector Control when the capability is read through the
     * offset form; a programmed entry uses BIR 0 because the table pointer in
     * the capability already selected the BAR.  Clear it explicitly so a
     * read-modify-write cannot inherit one from a previous owner. */
    value &= ~((uint32_t)PCI_MSIX_BIR_MASK << PCI_MSIX_BIR_SHIFT);
    if (masked)
        value |= PCI_MSIX_ENTRY_MASK;
    else
        value &= ~(uint32_t)PCI_MSIX_ENTRY_MASK;
    *ctrl = value;
}

void pci_msix_set_vector_mask(device_t *dev, unsigned index, int masked)
{
    mutex_lock(&g_msix_lock);
    msix_set_vector_mask_state(msix_state_locked(dev, 0), index, masked);
    mutex_unlock(&g_msix_lock);
}

int pci_msix_commit(device_t *dev)
{
    pci_msix_info_t info;
    int r = pci_msix_capability(dev, &info);
    if (r)
        return r;

    mutex_lock(&g_msix_lock);
    pci_msix_state_t *st = msix_state_locked(dev, 0);
    if (!st || !st->programed) {
        mutex_unlock(&g_msix_lock);
        return -EINVAL;
    }

    msix_control_write(dev, info.cap_offset,
                       PCI_MSIX_ENABLE, PCI_MSIX_FUNCTION_MASK);
    /* Enable is the last thing set, so every entry is already unmasked by the
     * time this runs.  Reading the control words back proves the table is live
     * rather than a window the device ignores -- and a device that reports a
     * mask bit still set is one that would swallow messages the handlers are
     * ready for, which is a failure worth catching before it costs a hang. */
    for (unsigned i = 0; i < st->programed; i++) {
        volatile uint32_t *ctrl = (volatile uint32_t *)
            (st->table + (uintptr_t)i * PCI_MSIX_ENTRY_SIZE + PCI_MSIX_ENTRY_CTRL);
        if (*ctrl & PCI_MSIX_ENTRY_MASK) {
            klog_event(KLOG_ERR, "MSI-X", "%s: entry %u is still masked after unmasking; "
                       "not enabling the function\n", dev->name, i);
            mutex_unlock(&g_msix_lock);
            pci_msix_disable(dev);
            return -EIO;
        }
    }
    klog_event(KLOG_INFO, "MSI-X", "%s: enabled, %u vector(s) armed\n", dev->name,
               st->programed);
    mutex_unlock(&g_msix_lock);
    return 0;
}

void pci_msix_disable(device_t *dev)
{
    /* A function can leave firmware with MSI-X enabled even though no A20OS
     * driver ever called pci_msix_enable(), so the capability must still be
     * cleared when st is NULL.  Mask the whole function first, then clear
     * Enable; a message posted between the two would otherwise land on a
     * vector with no owner. */
    pci_msix_info_t info;
    if (pci_msix_capability(dev, &info) == 0)
        msix_control_write(dev, info.cap_offset,
                           PCI_MSIX_FUNCTION_MASK, PCI_MSIX_ENABLE);
    mutex_lock(&g_msix_lock);
    pci_msix_state_t *st = msix_state_locked(dev, 0);
    if (st) {
        for (unsigned i = 0; i < st->programed && i < st->table_size; i++)
            msix_set_vector_mask_state(st, i, 1);
        msix_state_remove_locked(dev);
    }
    mutex_unlock(&g_msix_lock);
}

static struct pci_msix_vectors **pci_msix_vector_link(device_t *dev)
{
    for (struct pci_msix_vectors **at = &g_msix_vectors; *at; at = &(*at)->next)
        if ((*at)->dev == dev)
            return at;
    return NULL;
}

int pci_msix_alloc_vectors(device_t *dev, unsigned count, int *base_out)
{
    if (!dev || !base_out || !count)
        return -EINVAL;
    mutex_lock(&g_msix_vectors_lock);
    if (pci_msix_vector_link(dev)) {
        mutex_unlock(&g_msix_vectors_lock);
        return -EBUSY;
    }
    struct pci_msix_vectors *slot = kcalloc(1, sizeof(*slot));
    if (!slot) {
        mutex_unlock(&g_msix_vectors_lock);
        return -ENOMEM;
    }
    int base = irq_alloc_vectors(count);
    if (base < 0) {
        mutex_unlock(&g_msix_vectors_lock);
        kfree(slot);
        return base;
    }
    bool reused = g_msix_last_freed.dev == dev &&
                  g_msix_last_freed.base == base &&
                  g_msix_last_freed.count == count;
    if (reused)
        g_msix_last_freed = (struct pci_msix_vectors){0};
    *slot = (struct pci_msix_vectors){
        .next = g_msix_vectors, .dev = dev, .base = base, .count = count,
    };
    g_msix_vectors = slot;
    *base_out = base;
    klog_event(KLOG_INFO, "MSI-X", "%s: vectors %d..%d allocated reused=%d\n",
               dev->name ? dev->name : "?", base,
               base + (int)count - 1, reused ? 1 : 0);
    mutex_unlock(&g_msix_vectors_lock);
    return 0;
}

void pci_msix_free_vectors(device_t *dev)
{
    mutex_lock(&g_msix_vectors_lock);
    struct pci_msix_vectors **link = pci_msix_vector_link(dev);
    if (!link) {
        mutex_unlock(&g_msix_vectors_lock);
        return;
    }
    struct pci_msix_vectors *slot = *link;
    *link = slot->next;
    int base = slot->base;
    unsigned count = slot->count;
    irq_free_vectors((uint32_t)base, count);
    g_msix_last_freed = (struct pci_msix_vectors){
        .dev = dev, .base = base, .count = count,
    };
    kfree(slot);
    klog_event(KLOG_INFO, "MSI-X", "%s: vectors %d..%d freed\n",
               dev && dev->name ? dev->name : "?", base,
               base + (int)count - 1);
    mutex_unlock(&g_msix_vectors_lock);
}

void pci_msix_release(device_t *dev)
{
    if (!dev)
        return;
    /* Even without a driver-owned table, firmware may have left Enable set;
     * clear it before the function can be rebound elsewhere. */
    pci_msix_disable(dev);
    pci_msix_free_vectors(dev);
}

int pci_msix_get_affinity(device_t *dev, unsigned index, int *cpu)
{
    if (!cpu)
        return -EINVAL;
    mutex_lock(&g_msix_lock);
    pci_msix_state_t *st = msix_state_locked(dev, 0);
    if (!st || index >= st->programed) {
        mutex_unlock(&g_msix_lock);
        return -ENOENT;
    }
    if (index >= PCI_MSIX_AFFINITY_VECTORS) {
        mutex_unlock(&g_msix_lock);
        return -ERANGE;
    }
    *cpu = st->target_cpu[index];
    mutex_unlock(&g_msix_lock);
    return 0;
}

static int msix_set_affinity_locked(pci_msix_state_t *st, unsigned index,
                                    int cpu)
{
    if (!st || !st->table || index >= st->programed)
        return -EINVAL;
    if (index >= PCI_MSIX_AFFINITY_VECTORS)
        return -ERANGE;

    device_t *dev = st->dev;
    uint32_t vector = st->vector[index];
    int from_cpu = st->target_cpu[index];
    if (from_cpu == cpu)
        return 0;

    /* Before the platform hook, which is itself side-effecting: it masks the
     * vector's entry on the target CPU.  Validating the index only afterwards
     * would leave that entry masked on a CPU this call then refuses to touch,
     * and the caller has no way to learn the side effect happened.  Same
     * ordering as pci_msix_set_all_affinity(). */
    if (cpu < 0 || cpu >= arch_irq_msix_cpu_count()) {
        kerr("[MSI-X] cpu %d is outside the 0..%d message-signalled window\n",
             cpu, arch_irq_msix_cpu_count() - 1);
        return -EINVAL;
    }

    /* Ask the platform first: on a board with no per-CPU destination these
     * hooks refuse, so the entry is left exactly as it was rather than
     * half-rewritten with an address nothing will deliver to. */
    int r = arch_msix_vector_setup(vector, cpu, 1);
    if (r)
        return r;

    uint32_t addr_lo, addr_hi;
    r = arch_msix_message_address(vector, cpu, &addr_lo, &addr_hi);
    if (r)
        return r;

    volatile uint32_t *entry = (volatile uint32_t *)
        (st->table + (uintptr_t)index * PCI_MSIX_ENTRY_SIZE);
    int was_unmasked = !(entry[3] & PCI_MSIX_ENTRY_MASK);

    /* Mask before the address moves, not after: a message posted between the
     * two writes would be aimed at a CPU whose controller entry is still
     * masked, and a message into a masked vector is lost, not queued. */
    if (was_unmasked)
        msix_set_vector_mask_state(st, index, 1);

    writel(addr_lo, (volatile void *)&entry[0]);
    writel(addr_hi, (volatile void *)&entry[1]);
    /* Message data is unchanged: it carries the vector, not the destination,
     * and the destination is the address just rewritten. */
    if (entry[0] != addr_lo || entry[1] != addr_hi) {
        klog_event(KLOG_ERR, "MSI-X", "%s: entry %u took the new address for cpu %d as %08x "
                   "%08x instead of %08x %08x; the table is not writable\n",
                   dev->name, index, cpu, entry[0], entry[1], addr_lo, addr_hi);
        /* The address never moved, so the entry still points at @from_cpu and
         * the local entry that was masked above has to come back before the
         * device is unmasked -- otherwise the rollback itself drops every
         * message for this vector from now on.  This is the mirror of the
         * success path below: arm the destination, then clear the device mask.
         * Nothing else is touched, so st->target_cpu[index] stays @from_cpu
         * and the caller sees exactly the state it started from. */
        if (was_unmasked) {
            int back = arch_msix_vector_setup(vector, from_cpu, 0);
            if (back) {
                klog_event(KLOG_ERR, "MSI-X", "%s: entry %u (vector %u) was masked for the "
                           "rewrite and the old cpu %d entry could not be re-armed "
                           "(%d); the vector stays masked\n",
                           dev->name, index, vector, from_cpu, back);
            } else {
                msix_set_vector_mask_state(st, index, 0);
            }
        }
        return -EIO;
    }

    if (was_unmasked) {
        r = arch_msix_vector_setup(vector, cpu, 0);
        if (r) {
            /* The device is masked and aimed at a CPU with no armed entry;
             * leaving it that way is the only silent state available. */
            klog_event(KLOG_ERR, "MSI-X", "%s: entry %u (vector %u) moved to cpu %d but the "
                       "controller entry could not be armed (%d); the vector stays "
                       "masked\n", dev->name, index, vector, cpu, r);
            return r;
        }
        msix_set_vector_mask_state(st, index, 0);
    }

    /* The vector may only be left behind on the CPU it used to point at:
     * request_irq() unmasked that CPU's local entry when the handler was
     * registered, and nothing else will ever mask it again. */
    (void)arch_msix_vector_setup(vector, from_cpu, 1);

    st->target_cpu[index] = (int16_t)cpu;
    klog_event(KLOG_INFO, "MSI-X", "%s: entry %u (vector %u) now targets cpu %d\n",
               dev->name, index, vector, cpu);
    return 0;
}

int pci_msix_set_affinity(device_t *dev, unsigned index, int cpu)
{
    mutex_lock(&g_msix_lock);
    int r = msix_set_affinity_locked(msix_state_locked(dev, 0), index, cpu);
    mutex_unlock(&g_msix_lock);
    return r;
}

int pci_msix_set_all_affinity(int cpu)
{
    if (cpu < 0 || cpu >= arch_irq_msix_cpu_count()) {
        kerr("[MSI-X] cpu %d is outside the 0..%d message-signalled window\n",
             cpu, arch_irq_msix_cpu_count() - 1);
        return -EINVAL;
    }

    int first_error = 0;
    unsigned moved = 0;
    mutex_lock(&g_msix_lock);
    for (pci_msix_state_t *st = g_msix; st; st = st->next) {
        for (unsigned index = 0; index < st->programed &&
                                index < PCI_MSIX_AFFINITY_VECTORS; index++) {
            int r = msix_set_affinity_locked(st, index, cpu);
            if (r) {
                if (!first_error)
                    first_error = r;
                klog_event(KLOG_ERR, "MSI-X", "%s: entry %u refused cpu %d (%d)\n",
                           st->dev->name, index, cpu, r);
                continue;
            }
            if (st->target_cpu[index] == cpu)
                moved++;
        }
    }
    mutex_unlock(&g_msix_lock);
    if (first_error)
        return first_error;
    klog_event(KLOG_INFO, "MSI-X", "affinity: %u vector(s) now target cpu %d\n", moved, cpu);
    return 0;
}

unsigned pci_msix_affinity_snapshot(pci_msix_affinity_entry_t *out,
                                    unsigned max)
{
    unsigned total = 0;
    mutex_lock(&g_msix_lock);
    for (pci_msix_state_t *st = g_msix; st; st = st->next) {
        for (unsigned index = 0; index < st->programed &&
                                index < PCI_MSIX_AFFINITY_VECTORS; index++) {
            if (total < max && out) {
                out[total].name   = st->dev->name;
                out[total].index  = index;
                out[total].vector = st->vector[index];
                out[total].cpu    = st->target_cpu[index];
            }
            total++;
        }
    }
    mutex_unlock(&g_msix_lock);
    return total;
}
