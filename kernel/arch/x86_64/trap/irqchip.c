#ifdef CONFIG_X86_64

#include "core/trap.h"
#include "core/cpu.h"
#include "core/smp.h"
#include "proc/proc.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "drivers/core/driver_hwapi.h"
#include "drivers/bus/pci_msix.h"
#include "drivers/bus/pci_hal.h"
#include "drivers/bus/platform_bus.h"
#include "core/progress.h"
#include "platform.h"
#include "firmware.h"
#include "core/string.h"
#include "core/errno.h"
#include "core/lock.h"
#include "firmware/irq.h"

#include "trap_frame.h"

void x86_64_kexec_ipi(void);

#define PS2_MOUSE_IRQ_VECTOR 0x2c

/* Trap cause/epc/tval live in the per-CPU GS area (see cpu.h): the syscall
 * entry publishes them with inline stores, so the old per-CPU arrays and the
 * syscall scratch area are gone. */
void x86_64_set_trap_state(uint64_t cause, uint64_t epc, uint64_t tval) {
    x86_64_area_store(X86_64_CPU_AREA_CAUSE_OFFSET, cause);
    x86_64_area_store(X86_64_CPU_AREA_EPC_OFFSET, epc);
    x86_64_area_store(X86_64_CPU_AREA_TVAL_OFFSET, tval);
}

void x86_64_save_trap_state(uint64_t *cause, uint64_t *epc, uint64_t *tval) {
    *cause = x86_64_area_load(X86_64_CPU_AREA_CAUSE_OFFSET);
    *epc = x86_64_area_load(X86_64_CPU_AREA_EPC_OFFSET);
    *tval = x86_64_area_load(X86_64_CPU_AREA_TVAL_OFFSET);
}

void x86_64_restore_trap_state(uint64_t cause, uint64_t epc, uint64_t tval) {
    x86_64_set_trap_state(cause, epc, tval);
}

uint64_t x86_64_get_trap_cause(void) {
    return x86_64_area_load(X86_64_CPU_AREA_CAUSE_OFFSET);
}
uint64_t x86_64_get_trap_epc(void) {
    return x86_64_area_load(X86_64_CPU_AREA_EPC_OFFSET);
}
uint64_t x86_64_get_trap_tval(void) {
    return x86_64_area_load(X86_64_CPU_AREA_TVAL_OFFSET);
}
void x86_64_set_trap_epc(uint64_t value) {
    x86_64_area_store(X86_64_CPU_AREA_EPC_OFFSET, value);
}
static void handle_timer_irq(int from_user) {
    timer_irq_tick();
    kernel_progress_timer_tick();
    timer_set_interval(proc_next_timer_interval(timer_get_ticks()));
    proc_sched_tick(from_user);
}

static uint64_t gdt[CONFIG_NR_CPUS][8];

static struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) gdtr[CONFIG_NR_CPUS];

static struct {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed)) idt[256];

static struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idtr;

static struct {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed)) tss[CONFIG_NR_CPUS];

static uint8_t df_stack[CONFIG_NR_CPUS][4096 * 4] __attribute__((aligned(16)));

extern uint64_t isr_stub_table[256];
extern void syscall_entry(void);
extern void x86_64_syscall_entry(void);

#define MSR_EFER        0xC0000080
#define MSR_STAR        0xC0000081
#define MSR_LSTAR       0xC0000082
#define MSR_SFMASK      0xC0000084
#define MSR_FS_BASE     0xC0000100
#define MSR_IA32_APIC_BASE 0x1B
#define MSR_IA32_APIC_BASE_ENABLE (1ULL << 11)
#define MSR_IA32_APIC_BASE_BSP    (1ULL << 8)
#define MSR_IA32_APIC_BASE_X2APIC (1ULL << 10)
#define EFER_SCE        (1ULL << 0)
#define EFER_NXE        (1ULL << 11)
#define RFLAGS_IF       (1ULL << 9)

/* The per-CPU area the kernel GS base addresses (see cpu.h).  Both GS MSRs
 * point here from per-CPU bringup; the task pointer moves through area.task. */
struct x86_64_cpu_area x86_64_cpu_areas[CONFIG_NR_CPUS];

extern uintptr_t __stack_chk_guard;

static uint64_t make_gdt_entry(uint32_t base, uint32_t limit, uint8_t access, uint8_t flags) {
    return ((uint64_t)(limit & 0xFFFF)) |
           ((uint64_t)(base & 0xFFFF) << 16) |
           ((uint64_t)((base >> 16) & 0xFF) << 32) |
           ((uint64_t)access << 40) |
           ((uint64_t)((limit >> 16) & 0xF) << 48) |
           ((uint64_t)(flags & 0xF) << 52) |
           ((uint64_t)((base >> 24) & 0xFF) << 56);
}

static void gdt_init(void) {
    unsigned cpu = cpu_current_id();
    uint64_t *cpu_gdt = gdt[cpu];
    cpu_gdt[0] = 0;
    cpu_gdt[1] = make_gdt_entry(0, 0xFFFFF, 0x9A, 0xA);
    cpu_gdt[2] = make_gdt_entry(0, 0xFFFFF, 0x92, 0xC);
    cpu_gdt[3] = make_gdt_entry(0, 0xFFFFF, 0xFA, 0xA);
    cpu_gdt[4] = make_gdt_entry(0, 0xFFFFF, 0xF2, 0xC);

    cpu_gdt[X86_CPU_ID_SELECTOR >> 3] =
        make_gdt_entry(0, X86_CPU_ID_LIMIT_TAG | cpu, 0x92, 0);

    gdtr[cpu].limit = sizeof(gdt[cpu]) - 1;
    gdtr[cpu].base = (uint64_t)cpu_gdt;
    __asm__ __volatile__("lgdt %0" :: "m"(gdtr[cpu]));
    __asm__ __volatile__("mov $0x10, %%ax; mov %%ax, %%ds; mov %%ax, %%es; mov %%ax, %%fs; mov %%ax, %%gs; mov %%ax, %%ss" ::: "ax");
    __asm__ __volatile__(
        "pushq $0x08\n\t"
        "movabsq $1f, %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:" ::: "rax", "memory"
    );
}

static void tss_init(void) {
    unsigned cpu = cpu_current_id();
    memset(&tss[cpu], 0, sizeof(tss[cpu]));
    tss[cpu].ist1 = (uint64_t)df_stack[cpu] + sizeof(df_stack[cpu]);
    tss[cpu].iomap_base = sizeof(tss[cpu]);

    uint64_t tss_base = (uint64_t)&tss[cpu];
    gdt[cpu][5] = make_gdt_entry(tss_base & 0xFFFFFFFF, sizeof(tss[cpu]) - 1, 0x89, 0);
    /* High 32 bits of TSS base (for x86_64) */
    gdt[cpu][6] = (tss_base >> 32) & 0xFFFFFFFF;

    __asm__ __volatile__("ltr %%ax" :: "a"((uint16_t)0x28));
}

void x86_64_set_tss_rsp0(uint64_t rsp0) {
    tss[cpu_current_id()].rsp0 = rsp0;
}

static void idt_init(void) {
    if (cpu_current_id() == 0) {
        for (int i = 0; i < 256; i++) {
            uint64_t addr = isr_stub_table[i];
            idt[i].offset_low  = addr & 0xFFFF;
            idt[i].offset_mid  = (addr >> 16) & 0xFFFF;
            idt[i].offset_high = (addr >> 32) & 0xFFFFFFFF;
            idt[i].selector    = 0x08;
            /* Normal traps use task stacks; only double fault uses IST. */
            idt[i].ist         = (i == 8) ? 1 : 0;
            idt[i].type_attr   = 0x8E;
            idt[i].reserved    = 0;
        }
        idt[0x80].type_attr = 0xEE; /* DPL=3 syscall gate */
        idtr.limit = sizeof(idt) - 1;
        idtr.base  = (uint64_t)&idt;
    }
    __asm__ __volatile__("lidt %0" :: "m"(idtr));
}

void x86_64_poll_console_input(void) {
    uart_handle_irq();
}

static void pic_init(void) {
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20);
    outb(0xA1, 0x28);
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);

    outb(0x21, (uint8_t)~((1u << KEYBOARD_IRQ) | (1u << 2) |
                           (1u << UART0_IRQ)));
    outb(0xA1, (uint8_t)~(1u << 4));
}

static void pic_eoi(uint64_t vector) {
    /* A cascade is not a shared interrupt.  The slave controller is wired to
     * master line 2, so an interrupt arriving on a slave line leaves an
     * in-service bit set in *both* chips and both have to be acknowledged --
     * but only for lines that actually came from the slave.  EOIing the slave
     * for every vector at 0x28 and above instead clears the slave's in-service
     * bit on behalf of a master interrupt, which loses an unrelated interrupt
     * whenever a keyboard and a slave line interleave.  The old test also had
     * no upper bound, so a message-signalled vector from 0x30 up EOIed a
     * controller that never raised anything. */
    if (vector >= 0x28 && vector <= 0x2F)
        outb(0xA0, 0x20);
    /* Master always: for its own lines, and for the cascade line that holds the
     * master's in-service bit while a slave interrupt is being acknowledged. */
    outb(0x20, 0x20);
}

static void lapic_enable(void) {
    /* IA32_APIC_BASE decides how a device's interrupt message reaches the core.
     * Firmware normally leaves the APIC in xAPIC mode with the BSP enabled, but
     * a message-signalled device can only post to the memory-mapped register at
     * LAPIC_BASE, so clear x2APIC (bit 10) and make sure the APIC is on.  The
     * BSP bit belongs to the boot processor alone -- setting it on an AP would
     * make two CPUs claim the same logical processor. */
    uint64_t apic_base;
    __asm__ __volatile__("rdmsr" : "=a"(apic_base)
                         : "c"((uint32_t)MSR_IA32_APIC_BASE) : "rdx");
    apic_base &= ~MSR_IA32_APIC_BASE_X2APIC;
    apic_base |= MSR_IA32_APIC_BASE_ENABLE;
    if (cpu_current_id() == 0)
        apic_base |= MSR_IA32_APIC_BASE_BSP;
    __asm__ __volatile__("wrmsr" :: "c"((uint32_t)MSR_IA32_APIC_BASE),
                         "a"((uint32_t)apic_base),
                         "d"((uint32_t)(apic_base >> 32)));

    lapic_write(LAPIC_SVR, 0x1FF);
    lapic_write(LAPIC_LVT_LINT0, cpu_current_id() == 0 ? 0x700 : LAPIC_LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT1, LAPIC_LVT_MASKED);
}

/* X86_64_IOAPIC_MODEL:
 * - A machine may have several I/O APICs, and neither their register base nor
 *   the share of the global interrupt space each one owns is architecturally
 *   fixed.  Both come from the MADT (type 1 entries).  A machine that publishes
 *   none gets the single-controller arrangement QEMU's legacy path uses.
 * - Each controller's redirection entries are numbered from 0, so a GSI names
 *   (controller, entry) rather than an entry directly.  The split is
 *   arch_ioapic_gsi_lookup()'s job and nothing below assumes GSI == entry.
 * - The destination field names the APIC ID the controller forwards to.  It used
 *   to be a literal 0, which is only correct when firmware left every I/O APIC
 *   numbered zero; renumbering them is common, and an entry aimed at an ID no
 *   processor answers to raises nothing at all.
 * - Redirection-entry count is read from the controller's version register,
 *   because a MADT entry says which GSIs a controller *starts* at but not how
 *   many it has, and a GSI past the end belongs to the next controller. */

static struct {
    uintptr_t base;        /* kernel virtual */
    uint32_t  gsibase;
    uint32_t  dest_id;
    uint32_t  entries;
    int       valid;
} g_ioapic[IOAPIC_MAX];

static unsigned g_ioapic_count;

static void ioapic_discover(void) {
    firmware_acpi_ioapic_t listed[IOAPIC_MAX];
    size_t found = firmware_acpi_ioapics(listed, IOAPIC_MAX);
    if (found > IOAPIC_MAX)
        found = IOAPIC_MAX;

    for (size_t i = 0; i < found; i++) {
        /* An entry with no address is a MADT this kernel cannot map; taking it
         * would redirect the fallback controller onto a bogus window.  No upper
         * bound is needed: the field is 32 bits wide and the direct map covers
         * all 4 GiB, so every value that fits is reachable. */
        if (!listed[i].base)
            continue;
        uintptr_t base = listed[i].base + PAGE_OFFSET;
        /* Version register: bits 23:16 hold max_entries minus one.  Reading it
         * now rather than at route time keeps a controller whose window is not
         * actually there from being probed later on an interrupt path. */
        uint32_t version = ioapic_read_at(base, 0x01);
        uint32_t entries = ((version >> 16) & 0xFFU) + 1U;
        if (!entries)
            continue;
        g_ioapic[g_ioapic_count].base     = base;
        g_ioapic[g_ioapic_count].gsibase  = listed[i].gsibase;
        g_ioapic[g_ioapic_count].dest_id  = listed[i].ioapic_id;
        g_ioapic[g_ioapic_count].entries  = entries;
        g_ioapic[g_ioapic_count].valid    = 1;
        g_ioapic_count++;
    }
}

unsigned arch_ioapic_count(void) {
    if (!g_ioapic_count)
        ioapic_discover();
    return g_ioapic_count;
}

uintptr_t arch_ioapic_base(unsigned idx) {
    if (idx < arch_ioapic_count() && g_ioapic[idx].valid)
        return g_ioapic[idx].base;
    return IOAPIC_FALLBACK_BASE + PAGE_OFFSET;
}

uint32_t arch_ioapic_entries(unsigned idx) {
    if (idx < arch_ioapic_count() && g_ioapic[idx].valid)
        return g_ioapic[idx].entries;
    return 0;
}

uint32_t arch_ioapic_dest_id(unsigned idx) {
    if (idx < arch_ioapic_count() && g_ioapic[idx].valid)
        return g_ioapic[idx].dest_id;
    return 0;
}

int arch_ioapic_gsi_lookup(uint32_t gsi, unsigned *idx, uint32_t *entry) {
    unsigned count = arch_ioapic_count();
    if (count) {
        for (unsigned i = 0; i < count; i++) {
            if (gsi >= g_ioapic[i].gsibase &&
                gsi - g_ioapic[i].gsibase < g_ioapic[i].entries) {
                *idx = i;
                *entry = gsi - g_ioapic[i].gsibase;
                return 0;
            }
        }
        /* Inside the GSI space but owned by no published controller: programming
         * a guess here would write some other controller's entry. */
        return -ENODEV;
    }
    *idx = 0;
    *entry = gsi;
    return 0;
}

/* Interrupts delivered through a routed PCI vector, indexed by GSI.  A line that
 * was programmed and never counted is the evidence that a routing guess was
 * wrong -- the device is not idle, its interrupt is going somewhere else. */
static uint64_t g_pci_gsi_firq[256];

uint64_t x86_64_pci_gsi_firq_count(uint32_t gsi) {
    return gsi < 256U ? g_pci_gsi_firq[gsi] : 0;
}

static void ioapic_init(void) {
    unsigned count = arch_ioapic_count();
    for (unsigned i = 0; i < count; i++) {
        /* Mask every redirection entry before any device line is routed; the
         * reset state of unused entries is not guaranteed and an unmasked
         * stale entry would deliver spurious vectors once LAPIC is enabled. */
        uintptr_t base = arch_ioapic_base(i);
        uint32_t entries = arch_ioapic_entries(i);
        for (uint32_t e = 0; e < entries; e++) {
            ioapic_write_at(base, 0x10U + e * 2U + 1U, 0);
            ioapic_write_at(base, 0x10U + e * 2U, 0x10000U);
        }
    }
    if (!count)
        klog_event(KLOG_INFO, "IOAPIC", "no MADT entries; assuming one controller at 0x%lx\n",
                   (unsigned long)IOAPIC_FALLBACK_BASE);
}

static uint32_t firmware_vector_gsi[256];
static uint8_t firmware_vector_valid[256];
/* Trigger model per routed vector: 1 = level, 0 = edge.  Recorded by whoever
 * programmed the redirection entry, because that is the only place that knows
 * (see IRQ_TRIGGER_MODEL in drivers/core/driver_hwapi.h). */
static uint8_t firmware_vector_level[256];
int arch_firmware_irq_map(uint32_t gsi, uint32_t flags) {
    unsigned idx; uint32_t entry;
    /* 0x58..0xef belongs to MSI-X; never alias that allocator's vectors. */
    if (gsi >= 24 || arch_ioapic_gsi_lookup(gsi, &idx, &entry)) return -EOPNOTSUPP;
    if (flags != 1 && flags != 2 && flags != 4 && flags != 8) return -EINVAL;
    uint32_t vector = (gsi == 1 || gsi == 4 || gsi == 12) ? 0x20 + gsi : 0x40 + gsi;
    uint32_t low = vector | (1U << 16);
    if (flags == 2 || flags == 8) low |= 1U << 13;
    if (flags == 4 || flags == 8) low |= 1U << 15;
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t reg = 0x10 + entry * 2;
    if (firmware_vector_valid[vector]) {
        uint32_t previous = ioapic_read_at(base, reg);
        if ((previous & ((1U << 13) | (1U << 15))) !=
            (low & ((1U << 13) | (1U << 15)))) return -EINVAL;
        return (int)vector;
    }
    ioapic_write_at(base, reg + 1, arch_ioapic_dest_id(idx));
    ioapic_write_at(base, reg, low);
    firmware_vector_gsi[vector] = gsi; firmware_vector_valid[vector] = 1;
    firmware_vector_level[vector] = (flags == 4 || flags == 8);
    return (int)vector;
}

void x86_64_route_pci_irq(uint32_t gsi, uint8_t vector) {
    /* PCI INTx is level-triggered and active-low.  Route the GSI to the
     * vector with physical destination mode aimed at the controller's own
     * target APIC.
     * The entry starts MASKED: only request_irq()'s auto-enable (the board
     * irqchip enable hook) unmasks it, so a device whose handler failed to
     * register can never hold a shared level line asserted with nobody
     * clearing its interrupt source. */
    unsigned idx;
    uint32_t entry;
    if (arch_ioapic_gsi_lookup(gsi, &idx, &entry) != 0) {
        klog_event(KLOG_INFO, "IOAPIC", "gsi %u is in no published range; not routed\n", gsi);
        return;
    }
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t low_reg = 0x10U + entry * 2U;
    ioapic_write_at(base, low_reg + 1U, arch_ioapic_dest_id(idx));
    ioapic_write_at(base, low_reg, (uint32_t)vector | (1U << 13) | (1U << 15) |
                                   (1U << 16));
    firmware_vector_level[vector] = 1;
}

/* Route an ISA IRQ that a PIIX3 PIRQ link feeds into the IOAPIC.  Unlike a
 * direct PCI INTx (level, active-low at the IOAPIC), the PIIX3 converts the
 * PCI line to an ISA-style edge/active-high input before the IOAPIC sees it;
 * programming the entry as level/low leaves the interrupt undelivered. */
void x86_64_route_isa_irq(uint32_t gsi, uint8_t vector)
{
    unsigned idx;
    uint32_t entry;
    if (arch_ioapic_gsi_lookup(gsi, &idx, &entry) != 0) {
        klog_event(KLOG_INFO, "IOAPIC", "isa irq %u is in no published range; not routed\n", gsi);
        return;
    }
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t low_reg = 0x10U + entry * 2U;
    ioapic_write_at(base, low_reg + 1U, arch_ioapic_dest_id(idx));
    ioapic_write_at(base, low_reg, (uint32_t)vector | (1U << 15) | (1U << 16));
    firmware_vector_level[vector] = 0;
}

/* Legacy i8042 fallback: ACPI sometimes publishes GSI1/GSI12 with level/low
 * flags while the keyboard controller is edge/active-high.  Rewrite the entry
 * with the ISA semantics, publish the vector in the firmware map so
 * request_irq()'s auto-enable can find and unmask it, and leave the PIC path
 * untouched as a second delivery route. */
int x86_64_route_isa_irq_forced(uint32_t gsi, uint32_t vector)
{
    if (vector >= 256)
        return -EINVAL;
    unsigned idx;
    uint32_t entry;
    if (arch_ioapic_gsi_lookup(gsi, &idx, &entry) != 0)
        return -EOPNOTSUPP;
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t low_reg = 0x10U + entry * 2U;
    ioapic_write_at(base, low_reg + 1U, arch_ioapic_dest_id(idx));
    ioapic_write_at(base, low_reg, vector | (1U << 16)); /* masked, edge/high */
    firmware_vector_gsi[vector] = gsi;
    firmware_vector_valid[vector] = 1;
    firmware_vector_level[vector] = 0;
    return 0;
}

/* X86_64_PCI_INTX_MODEL:
 * - Where a device's INTx line lands is a firmware decision, published in the
 *   ACPI DSDT as a per-bus _PRT routing table and, on i440fx, programmed into
 *   the chipset's PIRQ links.  There is no formula for it.
 * - Two things are known without firmware, and only two.  One is QEMU's q35,
 *   which wires root-bus INTx straight to GSI 20-23 with the swizzle
 *   GSI = 20 + ((dev + pin - 1) & 3), verified empirically against the
 *   emulator.  The other is a DSDT whose _PRT can be evaluated, which
 *   arch_pci_prt_gsi() answers for every other machine.
 * - Anything else returns -1, and the driver keeps its polling fallback.  A
 *   guessed GSI is worse than no GSI: firmware has usually already programmed
 *   that entry for another device, so the guess does not merely fail to help,
 *   it redirects a line somebody else owns.
 * - Only bus 0 takes part in the q35 swizzle, because a device behind a bridge
 *   arrives at the root bus on a pin the bridge chooses (its Interrupt Line
 *   register, offset 0x3D of the bridge header). */
#define X86_64_PCI_VECTOR_BASE 0x40
#define X86_64_PCI_GSI_BASE    20U

/* QEMU's host bridge device and vendor ID.  Used only to recognise the one
 * machine whose INTx wiring is known without asking firmware. */
#define X86_64_Q35_BRIDGE_ID   0x29c08086U

/* i440fx PIRQ links.  The PIIX3 owns PIRQA..PIRQD at config 0x60..0x63 of
 * 00:1f.0; each byte is the ISA IRQ the link is routed to, with 0x80 meaning
 * "not routed".  Firmware normally programs these, and this kernel used to
 * read them without ever writing.  arch_pci_pirq_program() is the write side:
 * it is deliberately explicit (caller names the link and IRQ) because the
 * ACPI _PRT link object (_SRS) is a method call this AML subset does not
 * evaluate.  A machine that is not i440fx refuses instead of touching an
 * unrelated device's config space. */
#define I440FX_HOST_ID 0x12378086U

static int pirq_is_i440fx(void)
{
    return arch_pci_config_read32(0, 0, 0, 0) == I440FX_HOST_ID;
}

int arch_pci_pirq_read(int pirq)
{
    if (pirq < 0 || pirq > 3 || !pirq_is_i440fx())
        return -1;
    uint32_t routes = arch_pci_config_read32(0, 0x01, 0, 0x60);
    uint8_t line = (uint8_t)(routes >> (pirq * 8));
    if (line == 0x80U)
        return -1;                 /* link disabled by firmware */
    return line;
}

int arch_pci_pirq_program(int pirq, int irq)
{
    if (pirq < 0 || pirq > 3 || irq < 0 || irq > 15 ||
        !pirq_is_i440fx())
        return -1;
    uint32_t routes = arch_pci_config_read32(0, 0x01, 0, 0x60);
    uint32_t shift = (uint32_t)pirq * 8U;
    routes = (routes & ~(0xffU << shift)) | ((uint32_t)irq << shift);
    arch_pci_config_write32(0, 0x01, 0, 0x60, routes);
    uint32_t readback = arch_pci_config_read32(0, 0x01, 0, 0x60);
    if (readback != routes) {
        klog_event(KLOG_ERR, "PIRQ", "link %c readback 0x%x != 0x%x\n",
                   (char)('A' + pirq), readback, routes);
        return -EIO;
    }
    klog_event(KLOG_INFO, "PIRQ", "link %c -> irq %d (PIIX3 0x%02x)\n",
               (char)('A' + pirq), irq, 0x60 + pirq);
    return 0;
}

#ifdef CONFIG_PCI_PIRQ_TEST
/* Boot-time proof that the PIIX3 route registers are writable on this
 * machine.  Saves and restores every link, so a PASS leaves firmware's
 * routing exactly as it was. */
void x86_64_pci_pirq_selftest(void)
{
    if (!pirq_is_i440fx()) {
        klog_event(KLOG_INFO, NULL, "PCI_PIRQ_TEST: SKIP (not i440fx)\n");
        return;
    }
    uint32_t saved = arch_pci_config_read32(0, 0x01, 0, 0x60);
    int ok = 1;
    for (int pirq = 0; pirq < 4; pirq++) {
        int original = (saved >> (pirq * 8)) & 0xff;
        int target = 9 + pirq;
        if (arch_pci_pirq_program(pirq, target) != 0 ||
            arch_pci_pirq_read(pirq) != target)
            ok = 0;
        if (arch_pci_pirq_program(pirq, original) != 0)
            ok = 0;
    }
    if (ok) {
        klog_event(KLOG_INFO, NULL, "PCI_PIRQ_TEST: PASS (PIRQA..D written and read back, "
                   "firmware routing restored)\n");
    } else {
        klog_event(KLOG_ERR, NULL, "[ERR] PCI_PIRQ_TEST: FAIL\n");
    }
}
#endif

int arch_pci_intx_irq(int bus, int dev, int func, int pin) {
    (void)func;
    if (pin < 1 || pin > 4)
        return -1;

    /* Firmware first: on any machine with a usable DSDT this is the answer, and
     * it is the only one that holds for a device behind a bridge. */
    uint32_t gsi = arch_pci_prt_gsi_fn(bus, dev, func, pin);
    int from_prt = gsi != PCI_PRT_GSI_NONE;
    int from_pirq = 0;

    if (!from_prt && bus == 0) {
        /* i440fx: the chipset already owns the routing decision.  Reading the
         * PIRQ link is what makes INTx work there without an evaluable _PRT;
         * a disabled or nonsensical link stays on polling. */
        /* QEMU's i440fx map: (pin0 + slot - 1) & 3, with pin0 = pin-1. */
        int pirq = (dev + pin - 2) & 3;
        int line = arch_pci_pirq_read(pirq);
        if (line >= 3 && line <= 15) {
            gsi = (uint32_t)line;
            from_pirq = 1;
        }
    }

    if (!from_prt && !from_pirq) {
        if (bus != 0)
            return -1;
        static int host_bridge_ok = -1;
        if (host_bridge_ok < 0) {
            uint32_t id = readl((const volatile void *)
                                (PCI_ECAM_BASE + 0U));
            host_bridge_ok = (id == X86_64_Q35_BRIDGE_ID) ? 1 : 0;
        }
        if (!host_bridge_ok)
            return -1;
        gsi = X86_64_PCI_GSI_BASE +
              (((uint32_t)dev + (uint32_t)pin - 1U) & 3U);
    }

    uint8_t vector = (uint8_t)(X86_64_PCI_VECTOR_BASE + gsi);
    if (from_pirq)
        x86_64_route_isa_irq(gsi, vector);
    else
        x86_64_route_pci_irq(gsi, vector);
    klog_event(KLOG_INFO, "PCI", "INTx %02u:%02u.%u pin %c -> gsi %u vector 0x%02x (%s)\n",
               (unsigned)bus, (unsigned)dev, (unsigned)func,
               (char)('A' + pin - 1), gsi, vector,
               from_prt ? "ACPI _PRT" : from_pirq ? "i440fx PIRQ" : "q35 swizzle");
    return (int)vector;
}

/* X86_64_MSIX_MODEL:
 * - A message-signalled vector needs no IOAPIC entry: the device posts to the
 *   local APIC's own address register, so the kernel-side programming is one
 *   LVT, not a redirection entry.
 * - The LVT covering vector V sits at LAPIC_LVT_TIMER + (V - 0x10) * 16.  A
 *   processor implements only the first six of those (timer, thermal, perf,
 *   LINT0, LINT1, error), which is why MSI vectors are taken from the top of
 *   the interrupt range: there the delivery mode for the message data the
 *   device sends is fixed rather than derived from an implemented entry.  The
 *   window is 152 vectors, starting just above the IOAPIC-routed PCI window at
 *   0x40-0x57 and ending just below the IPIs at 0xF0-0xF2.  32 was not enough
 *   once more than two devices took the message-signalled path -- virtio alone
 *   wants one vector per queue -- and the allocator hands out a global free
 *   list, so a window another device had already eaten turned into refusals for
 *   requests that ought to have succeeded.
 * - Delivery mode lives in LVT bits 10:8 and 000b already means fixed, so an
 *   entry is just the vector plus the mask bit request_irq() controls.  (The
 *   value 0x10000 a local APIC resets to already decodes as "fixed".) */
#define X86_64_MSIX_VECTOR_BASE 0x58
#define X86_64_MSIX_VECTOR_END  0xF0

static int x86_64_msix_vector_p(uint32_t vector) {
    return vector >= X86_64_MSIX_VECTOR_BASE && vector < X86_64_MSIX_VECTOR_END;
}

void x86_64_msix_lvt_program(uint32_t vector, int masked) {
    uint32_t offset = LAPIC_LVT_TIMER + (((vector - 0x10U) & 0xFFU) * 16U);
    lapic_write(offset, vector | (masked ? (uint32_t)LAPIC_LVT_MASKED : 0U));
}

static void x86_64_msix_lvt(uint32_t vector, int masked) {
    x86_64_msix_lvt_program(vector, masked);
}

int arch_irq_msix_vector_range(int *base, int *end) {
    if (!base || !end)
        return -EINVAL;
    *base = X86_64_MSIX_VECTOR_BASE;
    *end = X86_64_MSIX_VECTOR_END;
    return 0;
}

int arch_irq_msix_cpu_count(void)
{
#if CONFIG_NR_CPUS > 1
    return (int)smp_online_cpu_count();
#else
    return 1;
#endif
}

/* Message address that aims an interrupt at logical CPU @cpu.
 *
 * The kernel clears the x2APIC bit in IA32_APIC_BASE (lapic_enable()), so
 * the device is in physical destination mode: bits 31:12 of the address are
 * the APIC ID and the page it selects is that processor's own LAPIC window.
 * The boot CPU keeps APIC ID zero, which is the bare page base and is exactly
 * what was programmed here before affinity existed -- and the same APIC ID
 * zero x86_64_route_pci_irq() already aims every routed INTx line at, so an
 * MSI-X vector and the INTx line it replaces still agree.  A secondary CPU's
 * APIC ID comes from the SMP topology rather than from its logical number,
 * because the two are only equal on the board where CPU 1 happens to be APIC 1.
 * An APIC ID that does not fit the field cannot be addressed at all, so it is
 * refused rather than truncated into some other CPU's page. */
static uint32_t x86_64_msix_addr_for_cpu(int cpu)
{
    uint64_t apic_id = 0;
    if (cpu < 0 || (unsigned)cpu >= CONFIG_NR_CPUS)
        return 0;
    if (cpu != PCI_MSIX_CPU_BOOT &&
        smp_logical_to_hw((unsigned)cpu, &apic_id) < 0)
        return 0;
    if (apic_id > 0xFFULL)
        return 0;
    return (uint32_t)(LAPIC_PHYS_BASE + (uint32_t)(apic_id << 12));
}

int arch_msix_message_address(uint32_t vector, int cpu, uint32_t *addr_lo,
                             uint32_t *addr_hi)
{
    /* The vector travels in the message data, not in the address: the local
     * APIC takes the low byte of the data word as the interrupt to raise, and
     * the address says which APIC.  That address has to be the base of
     * the APIC's own page.  A device is free to aim its message anywhere
     * inside that page -- real hardware ignores the offset -- but software
     * that goes off and ORs the vector into the address is relying on the
     * offset being ignored, and emulators are not obliged to ignore it: the
     * LAPIC window doubles as a register file, and a write that lands inside
     * the first kilobyte is read as one, silently delivering nothing.  Posting
     * to the page base is the one address that means "an interrupt" in every
     * implementation. */
    (void)vector;
    if (!addr_lo || !addr_hi)
        return -EINVAL;
    uint32_t addr = x86_64_msix_addr_for_cpu(cpu);
    if (!addr)
        return -EINVAL;
    *addr_lo = addr;
    *addr_hi = 0;
    return 0;
}

int arch_msix_vector_setup(uint32_t vector, int cpu, int masked)
{
    if (!x86_64_msix_vector_p(vector))
        return -EINVAL;
    if (cpu < 0 || (unsigned)cpu >= CONFIG_NR_CPUS)
        return -EINVAL;
    if ((unsigned)cpu == arch_current_cpu_id()) {
        x86_64_msix_lvt(vector, masked);
        return 0;
    }
#if CONFIG_NR_CPUS > 1
    return x86_64_smp_msix_vector_setup((unsigned)cpu, vector, masked);
#else
    return -EINVAL;
#endif
}

/* IOAPIC_INTX_MASK_LOCK:
 *
 * A level-triggered INTx line is masked by driver_irq_dispatch() on the CPU
 * that took the interrupt and unmasked by the driver's thread once it has
 * cleared the source, possibly on another CPU.  Mask and unmask are a
 * read-modify-write of one redirection entry, so they must not interleave or
 * one of them is lost (a line left masked stops delivering, a line left
 * unmasked storms).  MSI-X needs no lock: its LVT is per-CPU state. */
static spinlock_t g_pci_intx_mask_lock = SPINLOCK_INIT;

void x86_64_pci_irq_set_masked(int vector, int masked) {
    if (x86_64_msix_vector_p((uint32_t)vector)) {
        x86_64_msix_lvt((uint32_t)vector, masked);
        return;
    }
    if (vector < 0 || vector >= 256) return;
    if (!firmware_vector_valid[vector] && vector < X86_64_PCI_VECTOR_BASE) return;
    uint32_t gsi = firmware_vector_valid[vector] ? firmware_vector_gsi[vector] :
        (uint32_t)(vector - X86_64_PCI_VECTOR_BASE);
    unsigned idx;
    uint32_t entry;
    /* Re-resolve the line rather than assuming GSI N is entry N of controller
     * 0: on a machine with more than one I/O APIC that assumption writes an
     * unrelated controller's entry and leaves this one unmasked. */
    if (arch_ioapic_gsi_lookup(gsi, &idx, &entry) != 0)
        return;
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t low_reg = 0x10U + entry * 2U;
    uint64_t lock_flags = spin_lock_irqsave(&g_pci_intx_mask_lock);
    uint32_t low = ioapic_read_at(base, low_reg);
    if (masked)
        low |= (1U << 16);
    else
        low &= ~(1U << 16);
    ioapic_write_at(base, low_reg, low);
    spin_unlock_irqrestore(&g_pci_intx_mask_lock, lock_flags);
}

/*
 * IRQ_TRIGGER_MODEL (x86_64 answer): report the trigger the routing code
 * actually programmed for this vector.  PCI INTx is level/active-low,
 * a PIIX3 PIRQ conversion is edge, and an ACPI interrupt resource carries its
 * own trigger bits; MSI-X vectors are message-signalled and never appear here.
 * A vector nobody programmed is reported as edge, which is the safe answer.
 */
int arch_irq_line_is_level(uint32_t irq) {
    return irq < 256U && firmware_vector_level[irq] != 0;
}

void trap_init(void) {
    gdt_init();
    idt_init();
    tss_init();

    /* Enable fast system calls via syscall/sysret. */
    uint64_t efer;
    __asm__ __volatile__("rdmsr" : "=a"(efer) : "c"((uint32_t)MSR_EFER) : "rdx");
    efer |= EFER_SCE | EFER_NXE;
    __asm__ __volatile__("wrmsr" :: "c"((uint32_t)MSR_EFER), "a"((uint32_t)efer), "d"((uint32_t)(efer >> 32)));

    /* Point both GS MSRs at this CPU's per-CPU area (see cpu.h).  The kernel
     * task pointer moves through area.task instead of an MSR rewrite, and the
     * stack-protected C reads its canary from the global guard symbol, so no
     * FS-base swap is needed around kernel/user transitions.  trap_init also
     * runs on APs, which reach here with the area already selected by the
     * secondary entry; selecting it again is harmless. */
    x86_64_cpu_gs_init(cpu_current_id());

    /* Supervisor-mode access/execution prevention, per CPU.  No-op on CPU
     * models that do not advertise the features (e.g. QEMU qemu64). */
    x86_64_enable_smep_smap();
    x86_64_pcid_init_cpu();

    /* STAR: bits 47:32 = syscall CS=0x08 (SS=0x10); bits 63:48 = sysret
     * user CS=0x1b (SS=0x23).  We still return through iretq, but the MSR
     * must be programmed correctly so the syscall instruction loads CS=0x08. */
    uint64_t star = ((uint64_t)0x1bULL << 48) | ((uint64_t)0x08ULL << 32);
    __asm__ __volatile__("wrmsr" :: "c"((uint32_t)MSR_STAR), "a"((uint32_t)star), "d"((uint32_t)(star >> 32)));

    uint64_t lstar = (uint64_t)(uintptr_t)x86_64_syscall_entry;
    __asm__ __volatile__("wrmsr" :: "c"((uint32_t)MSR_LSTAR), "a"((uint32_t)lstar), "d"((uint32_t)(lstar >> 32)));

    /* SFMASK: clear IF on syscall entry so the assembly entry can use the
     * kernel stack scratch area without interruption.  iretq restores the
     * original RFLAGS (including IF) on return. */
    uint64_t sfmask = RFLAGS_IF;
    __asm__ __volatile__("wrmsr" :: "c"((uint32_t)MSR_SFMASK), "a"((uint32_t)sfmask), "d"((uint32_t)(sfmask >> 32)));

    if (cpu_current_id() == 0) {
        pic_init();
        ioapic_init();
    }
    lapic_enable();
    if (cpu_current_id() == 0) {
        /* Keyboard/mouse vectors are owned by the PS/2 drvmod module:
         * arch_handle_irq() hands them to driver_irq_dispatch(), and the
         * module registers its ISRs through the framework (request_irq). */
    }
}

/* Restore the incoming task's user FS/GS bases after __switch.
 *
 * Kernel code never rewrites MSR_FS_BASE, so the user TLS base survives every
 * syscall; across a context switch the MSR still holds the OUTGOING task's
 * base, and the incoming task's bases come from its task struct -- the
 * authoritative copy, because trap-frame slots are rebuilt on every trap.
 * arch_prctl, CLONE_SETTLS and exec keep task->arch_tls_*_base in step with
 * the MSRs, so this one restore per switch-in is the only cross-task FS/GS
 * work.  Kernel threads and idle tasks have zero bases and never return to
 * user; leaving the MSRs alone is fine because the next user-returning task
 * restores its own bases first. */
void arch_switch_tls_restore(void) {
    task_t *task = (task_t *)arch_get_task_pointer();
    if (task) {
        arch_write_user_fs_base(task->arch_tls_fs_base);
        arch_write_user_gs_base(task->arch_tls_gs_base);
    }
}

/* exec(2) rebuilds the task's trap frame in place and returns to user without
 * a context switch, so the new image's TLS must reach MSR_FS_BASE here and
 * the task struct must carry it for later switches.  exec also clears the
 * user GS base, exactly like a fresh task: the new image owns its TLS state. */
void arch_publish_user_tls(uint64_t base) {
    task_t *task = (task_t *)arch_get_task_pointer();
    if (task) {
        task->arch_tls_fs_base = base;
        task->arch_tls_gs_base = 0;
    }
    arch_write_user_fs_base(base);
    arch_write_user_gs_base(0);
}

void arch_handle_irq(uint64_t irq, int from_user) {
    (void)from_user;
    if (irq == IRQ_VECTOR_RESCHEDULE) {
        lapic_write(LAPIC_EOI, 0);
        x86_64_kexec_ipi();
        proc_sched_handle_reschedule_ipi();
        return;
    }
#if CONFIG_NR_CPUS > 1
    if (irq == IRQ_VECTOR_TLB_FLUSH) {
        x86_64_ipi_tlb_flush_handler();
        lapic_write(LAPIC_EOI, 0);
        return;
    }
    if (irq == IRQ_VECTOR_MSIX_VECTOR) {
        lapic_write(LAPIC_EOI, 0);
        x86_64_ipi_msix_vector_handler();
        return;
    }
#endif
    if (irq == IRQ_VECTOR_TIMER) {
#ifdef CONFIG_QEMU_SHARED_SMP
        x86_64_shared_qemu_poll();
#endif
        handle_timer_irq(from_user);
    } else if (irq == IRQ_VECTOR_UART || irq == IRQ_VECTOR_KEYBOARD ||
               irq == PS2_MOUSE_IRQ_VECTOR || irq == IRQ_VECTOR_PCI ||
               (irq >= X86_64_PCI_VECTOR_BASE && irq < IRQ_VECTOR_RESCHEDULE)) {
        /* PCI vectors double as driver IRQ line ids (see X86_64_PCI_INTX_MODEL).
         * Count the IOAPIC-routed ones by GSI before dispatch: a line that was
         * programmed and never counted here is a routing that went nowhere,
         * which no per-driver counter can show because the driver's handler
         * simply never ran. */
        if (irq >= X86_64_PCI_VECTOR_BASE &&
            irq < X86_64_PCI_VECTOR_BASE + 256U)
            g_pci_gsi_firq[irq - X86_64_PCI_VECTOR_BASE]++;
        driver_irq_dispatch((uint32_t)irq);
    }
    if (irq == IRQ_VECTOR_KEYBOARD || irq == IRQ_VECTOR_UART ||
        irq == PS2_MOUSE_IRQ_VECTOR)
        pic_eoi(irq);
    lapic_write(LAPIC_EOI, 0);
}

/* x86_64 full-register dump on user traps: core/trap.c prints rdi/rsi/rdx/
 * rcx/r8/r9/rbp/rsp only, never rbx/r12-r15 which hold the faulting base
 * and scratch pointers in most libc/GTK code. */
void arch_dump_trap_extra_context(const trap_context_t *ctx)
{
    if (!ctx)
        return;
    printf("  [x86] rbx=0x%lx r12=0x%lx r13=0x%lx\n",
           (unsigned long)ctx->rbx, (unsigned long)ctx->r12,
           (unsigned long)ctx->r13);
    printf("  [x86] r14=0x%lx r15=0x%lx rflags=0x%lx\n",
           (unsigned long)ctx->r14, (unsigned long)ctx->r15,
           (unsigned long)ctx->rflags);
    printf("  [x86] r10=0x%lx r11=0x%lx\n",
           (unsigned long)ctx->r10, (unsigned long)ctx->r11);
}

void arch_user_breakpoint(trap_context_t *ctx)
{
    ctx->rflags &= ~(1UL << 8); /* Single-step is one-shot. */
}

int firmware_legacy_irq_map(uint32_t hardware, uint32_t preferred)
{
    if (preferred >= PLATFORM_IRQ_MAX_LINES)
        return -EINVAL;
    int routed = arch_firmware_irq_map(hardware, 1);
    if (routed == (int)preferred)
        return routed;
    int forced = x86_64_route_isa_irq_forced(hardware, preferred);
    klog_event(KLOG_INFO, "ISA", "irq=%u route=%d force=%d vector=%u\n",
               hardware, routed, forced, preferred);
    return (int)preferred; /* Existing PIC path when no IOAPIC route exists. */
}

#endif
