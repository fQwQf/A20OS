#ifdef CONFIG_X86_64

#include "core/trap.h"
#include "core/cpu.h"
#include "core/smp.h"
#include "core/signal_defs.h"
#include "proc/proc.h"
#include "proc/signal.h"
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
    proc_sched_tick(from_user);
    /* The tick removes expired waits. Program the next live deadline after
     * expiry so the one-shot timer does not immediately fire for an old one. */
    timer_set_interval(proc_next_timer_interval(timer_get_ticks()));
}

static uint64_t gdt[CONFIG_NR_CPUS][X86_64_GDT_ENTRIES];
static uint64_t cpu_ldt_base[CONFIG_NR_CPUS];
static uint32_t cpu_ldt_limit[CONFIG_NR_CPUS];
static uint64_t cpu_ldt_gen[CONFIG_NR_CPUS];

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
    memset(cpu_gdt, 0, sizeof(gdt[cpu]));
    cpu_ldt_base[cpu] = 0;
    cpu_ldt_limit[cpu] = 0;
    cpu_ldt_gen[cpu] = 0;

    /* Linux-aligned GDT slots (see platform.h):
     *   1 (0x08): Kernel CS64
     *   2 (0x10): Kernel DS
     *   4 (0x20, RPL3 0x23): User CS32 (__USER32_CS, WoW64 compat mode)
     *   5 (0x28, RPL3 0x2B): User DS/SS (__USER_DS)
     *   6 (0x30, RPL3 0x33): User CS64 (__USER_CS)
     *   7 (0x38): X86_CPU_ID_SELECTOR
     *   8..9 (0x40): TSS64 (populated by tss_init)
     *  10..11 (0x50): LDT64 (populated on demand per mm)
     *  12..14 (0x63/0x6B/0x73): per-thread GDT TLS slots */
    cpu_gdt[X86_64_GDT_KERNEL_CS] = make_gdt_entry(0, 0xFFFFF, 0x9A, 0xA);
    cpu_gdt[X86_64_GDT_KERNEL_DS] = make_gdt_entry(0, 0xFFFFF, 0x92, 0xC);
    cpu_gdt[X86_64_GDT_USER32_CS] = make_gdt_entry(0, 0xFFFFF, 0xFA, 0xC);
    cpu_gdt[X86_64_GDT_USER_DS]   = make_gdt_entry(0, 0xFFFFF, 0xF2, 0xC);
    cpu_gdt[X86_64_GDT_USER64_CS] = make_gdt_entry(0, 0xFFFFF, 0xFA, 0xA);

    cpu_gdt[X86_CPU_ID_SELECTOR >> 3] =
        make_gdt_entry(0, X86_CPU_ID_LIMIT_TAG | cpu, 0x92, 0);

    gdtr[cpu].limit = sizeof(gdt[cpu]) - 1;
    gdtr[cpu].base = (uint64_t)cpu_gdt;
    __asm__ __volatile__("lgdt %0" :: "m"(gdtr[cpu]));
    __asm__ __volatile__(
        "mov $0x10, %%ax; mov %%ax, %%ss\n\t"
        "xor %%eax, %%eax; mov %%ax, %%ds; mov %%ax, %%es; mov %%ax, %%fs; mov %%ax, %%gs"
        ::: "eax", "cc", "memory");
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
    gdt[cpu][X86_64_GDT_TSS] =
        make_gdt_entry(tss_base & 0xFFFFFFFFU, sizeof(tss[cpu]) - 1, 0x89, 0);
    /* High 32 bits of TSS base (for x86_64) */
    gdt[cpu][X86_64_GDT_TSS + 1] = (tss_base >> 32) & 0xFFFFFFFFU;

    __asm__ __volatile__("ltr %%ax" :: "a"((uint16_t)X86_64_TSS_SEL));
    __asm__ __volatile__("lldt %%ax" :: "a"((uint16_t)0));
}

void x86_64_gdt_set_tls_slot(unsigned cpu, unsigned slot, uint64_t desc) {
    if (cpu < CONFIG_NR_CPUS && slot < X86_64_GDT_TLS_COUNT)
        gdt[cpu][X86_64_GDT_TLS_MIN + slot] = desc;
}

int x86_64_gdt_load_ldt_raw(unsigned cpu, uint64_t base, uint32_t limit,
                            uint64_t gen) {
    if (cpu >= CONFIG_NR_CPUS)
        return 0;
    if (cpu_ldt_base[cpu] == base && cpu_ldt_limit[cpu] == limit &&
        cpu_ldt_gen[cpu] == gen)
        return 0;
    if (base == 0) {
        gdt[cpu][X86_64_GDT_LDT] = 0;
        gdt[cpu][X86_64_GDT_LDT + 1] = 0;
        __asm__ __volatile__("lldt %%ax" :: "a"((uint16_t)0) : "memory");
        cpu_ldt_base[cpu] = 0;
        cpu_ldt_limit[cpu] = 0;
        cpu_ldt_gen[cpu] = 0;
        return 1;
    }
    /* System descriptor type 0x2 = 64-bit LDT, P=1, DPL=0 -> access 0x82. */
    gdt[cpu][X86_64_GDT_LDT] =
        make_gdt_entry((uint32_t)(base & 0xFFFFFFFFU), limit & 0xFFFFFU, 0x82, 0);
    gdt[cpu][X86_64_GDT_LDT + 1] = (uint32_t)(base >> 32);
    __asm__ __volatile__("lldt %%ax" :: "a"((uint16_t)X86_64_LDT_SEL) : "memory");
    cpu_ldt_base[cpu] = base;
    cpu_ldt_limit[cpu] = limit;
    cpu_ldt_gen[cpu] = gen;
    return 1;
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
        idt[3].type_attr    = 0xEE; /* DPL=3 int3 (#BP) gate */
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
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1U), "c"(0U));
    uint64_t base = rdmsr(MSR_IA32_APIC_BASE);
    if (!(base & MSR_IA32_APIC_BASE_ENABLE)) {
        /* Transition through xAPIC before enabling x2APIC. */
        base |= MSR_IA32_APIC_BASE_ENABLE;
        wrmsr(MSR_IA32_APIC_BASE, base);
    }
    if ((ecx & (1U << 21)) && !(base & MSR_IA32_APIC_BASE_X2APIC)) {
        base |= MSR_IA32_APIC_BASE_X2APIC;
        wrmsr(MSR_IA32_APIC_BASE, base);
    }
    x86_64_area_store(__builtin_offsetof(struct x86_64_cpu_area, x2apic),
                      !!(base & MSR_IA32_APIC_BASE_X2APIC));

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
/* IOAPIC_INTX_MASK_LOCK:
 *
 * A level-triggered INTx line is masked by driver_irq_dispatch() on the CPU
 * that took the interrupt and unmasked by the driver's thread once it has
 * cleared the source, possibly on another CPU.  Mask and unmask are a
 * read-modify-write of one redirection entry, so they must not interleave or
 * one of them is lost (a line left masked stops delivering, a line left
 * unmasked storms). PCI MSI-X has a separate mask in its device table. */
static spinlock_t g_pci_intx_mask_lock = SPINLOCK_INIT;

/* A second device may discover an INTx line that is already live. Reuse
 * its route without changing the mask owned by the interrupt handlers. */
static int ioapic_route(uint32_t gsi, uint8_t vector, uint32_t mode, int level)
{
    unsigned idx;
    uint32_t entry;
    if (arch_ioapic_gsi_lookup(gsi, &idx, &entry))
        return -EOPNOTSUPP;
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t reg = 0x10U + entry * 2U;
    uint64_t flags = spin_lock_irqsave(&g_pci_intx_mask_lock);
    int result = vector;
    if (firmware_vector_valid[vector]) {
        uint32_t previous = ioapic_read_at(base, reg);
        if (firmware_vector_gsi[vector] != gsi ||
            (previous & ((1U << 15) | (1U << 13) | 0xffU)) != (mode | vector))
            result = -EINVAL;
    } else {
        ioapic_write_at(base, reg + 1, arch_ioapic_dest_id(idx));
        ioapic_write_at(base, reg, mode | vector | (1U << 16));
        firmware_vector_gsi[vector] = gsi;
        firmware_vector_level[vector] = level;
        firmware_vector_valid[vector] = 1;
    }
    spin_unlock_irqrestore(&g_pci_intx_mask_lock, flags);
    return result;
}

int arch_firmware_irq_map(uint32_t gsi, uint32_t flags) {
    /* 0x58..0xef belongs to MSI-X; never alias that allocator's vectors. */
    if (gsi >= 24) return -EOPNOTSUPP;
    if (flags != 1 && flags != 2 && flags != 4 && flags != 8) return -EINVAL;
    uint8_t vector = (gsi == 1 || gsi == 4 || gsi == 12) ? 0x20 + gsi : 0x40 + gsi;
    int level = flags == 4 || flags == 8;
    uint32_t mode = level ? 1U << 15 : 0;
    if (flags == 2 || flags == 8) mode |= 1U << 13;
    return ioapic_route(gsi, vector, mode, level);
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
    uint64_t flags = spin_lock_irqsave(&g_pci_intx_mask_lock);
    ioapic_write_at(base, low_reg + 1U, arch_ioapic_dest_id(idx));
    ioapic_write_at(base, low_reg, vector | (1U << 16)); /* masked, edge/high */
    firmware_vector_gsi[vector] = gsi;
    firmware_vector_valid[vector] = 1;
    firmware_vector_level[vector] = 0;
    spin_unlock_irqrestore(&g_pci_intx_mask_lock, flags);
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
#define X86_64_MSIX_VECTOR_BASE 0x58
#define X86_64_MSIX_VECTOR_END  IRQ_VECTOR_RESCHEDULE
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

    if (gsi >= X86_64_MSIX_VECTOR_BASE - X86_64_PCI_VECTOR_BASE)
        return -EOPNOTSUPP;
    uint8_t vector = (uint8_t)(X86_64_PCI_VECTOR_BASE + gsi);
    uint32_t mode = (1U << 15) | (from_pirq ? 0 : 1U << 13);
    int rc = ioapic_route(gsi, vector, mode, !from_pirq);
    if (rc < 0)
        return rc;
    klog_event(KLOG_INFO, "PCI", "INTx %02u:%02u.%u pin %c -> gsi %u vector 0x%02x (%s)\n",
               (unsigned)bus, (unsigned)dev, (unsigned)func,
               (char)('A' + pin - 1), gsi, vector,
               from_prt ? "ACPI _PRT" : from_pirq ? "i440fx PIRQ" : "q35 swizzle");
    return (int)vector;
}

static int x86_64_msix_vector_p(uint32_t vector) {
    return vector >= X86_64_MSIX_VECTOR_BASE && vector < X86_64_MSIX_VECTOR_END;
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

static uint32_t x86_64_msix_addr_for_cpu(int cpu)
{
    uint64_t apic_id = 0;
    if (cpu < 0 || (unsigned)cpu >= CONFIG_NR_CPUS)
        return 0;
    if (smp_logical_to_hw((unsigned)cpu, &apic_id) < 0) {
        if (cpu != PCI_MSIX_CPU_BOOT || arch_current_cpu_id() != PCI_MSIX_CPU_BOOT)
            return 0;
        apic_id = arch_smp_boot_hw_id();
    }
    if (apic_id > 0xFFULL)
        return 0;
    return (uint32_t)(LAPIC_PHYS_BASE + (uint32_t)(apic_id << 12));
}

int arch_msix_message_address(uint32_t vector, int cpu, uint32_t *addr_lo,
                             uint32_t *addr_hi)
{
    /* xAPIC physical destination in address bits 19:12, vector in data. */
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
    /* PCI MSI-X is delivered directly to the destination APIC. The mask
     * lives in the device table, and no per-vector LAPIC register exists. */
    (void)masked;
    if (!x86_64_msix_vector_p(vector) || !x86_64_msix_addr_for_cpu(cpu))
        return -EINVAL;
    if (cpu != PCI_MSIX_CPU_BOOT && !smp_cpu_is_online((unsigned)cpu))
        return -ENODEV;
    return 0;
}

void x86_64_pci_irq_set_masked(int vector, int masked) {
    if (x86_64_msix_vector_p((uint32_t)vector)) {
        pci_msix_mask_irq((uint32_t)vector, masked);
        return;
    }
    if (vector < 0 || vector >= 256) return;
    uint64_t lock_flags = spin_lock_irqsave(&g_pci_intx_mask_lock);
    if (!firmware_vector_valid[vector] && vector < X86_64_PCI_VECTOR_BASE)
        goto out;
    uint32_t gsi = firmware_vector_valid[vector] ? firmware_vector_gsi[vector] :
        (uint32_t)(vector - X86_64_PCI_VECTOR_BASE);
    unsigned idx;
    uint32_t entry;
    /* Re-resolve the line rather than assuming GSI N is entry N of controller
     * 0: on a machine with more than one I/O APIC that assumption writes an
     * unrelated controller's entry and leaves this one unmasked. */
    if (arch_ioapic_gsi_lookup(gsi, &idx, &entry) != 0)
        goto out;
    uintptr_t base = arch_ioapic_base(idx);
    uint32_t low_reg = 0x10U + entry * 2U;
    uint32_t low = ioapic_read_at(base, low_reg);
    if (masked)
        low |= (1U << 16);
    else
        low &= ~(1U << 16);
    ioapic_write_at(base, low_reg, low);
out:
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
    x86_64_enable_fsgsbase();
    x86_64_pcid_init_cpu();

    /* STAR: bits 47:32 = syscall CS=0x08 (SS=0x10); bits 63:48 = sysret base
     * 0x23 (32-bit CS=0x23, SS=0x2B, 64-bit CS=0x33).  We return via iretq,
     * and STAR matches the Linux GDT layout exactly. */
    uint64_t star = ((uint64_t)X86_64_USER32_CS_SEL << 48) | ((uint64_t)0x08ULL << 32);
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
uint8_t  x86_64_fsgsbase_enabled = 0;
uint8_t  x86_64_xsave_enabled    = 0;
uint8_t  x86_64_avx_enabled      = 0;
uint32_t x86_64_xsave_size       = 512U;
uint32_t x86_64_mxcsr_mask       = 0xFFBFU;
uint64_t x86_64_xcr0             = 0;

void arch_switch_tls_save(void *prev_ptr) {
    task_t *prev = (task_t *)prev_ptr;
    if (!prev || !prev->mm)
        return;
    uint16_t ds = 0, es = 0, fs = 0, gs = 0;
    __asm__ __volatile__("movw %%ds, %0" : "=r"(ds));
    __asm__ __volatile__("movw %%es, %0" : "=r"(es));
    __asm__ __volatile__("movw %%fs, %0" : "=r"(fs));
    __asm__ __volatile__("movw %%gs, %0" : "=r"(gs));
    prev->arch_ds_sel = ds;
    prev->arch_es_sel = es;
    prev->arch_fs_sel = fs;
    prev->arch_gs_sel = gs;
    /* Always capture live user FS/GS bases: loading a 32-bit LDT/GDT TLS
     * selector changes MSR_FS_BASE even without FSGSBASE, and wrfsbase/
     * wrgsbase may update bases directly. */
    prev->arch_tls_fs_base = arch_read_user_fs_base();
    prev->arch_tls_gs_base = arch_read_user_gs_base();
}

void arch_fork_sync_tls(void *parent_ptr) {
    task_t *parent = (task_t *)parent_ptr;
    if (!parent || !parent->mm)
        return;
    uint16_t ds = 0, es = 0, fs = 0, gs = 0;
    __asm__ __volatile__("movw %%ds, %0" : "=r"(ds));
    __asm__ __volatile__("movw %%es, %0" : "=r"(es));
    __asm__ __volatile__("movw %%fs, %0" : "=r"(fs));
    __asm__ __volatile__("movw %%gs, %0" : "=r"(gs));
    parent->arch_ds_sel = ds;
    parent->arch_es_sel = es;
    parent->arch_fs_sel = fs;
    parent->arch_gs_sel = gs;
    parent->arch_tls_fs_base = arch_read_user_fs_base();
    parent->arch_tls_gs_base = arch_read_user_gs_base();
}

void arch_switch_tls_restore(void) {
    task_t *task = (task_t *)arch_get_task_pointer();
    unsigned cpu = cpu_current_id();
    if (!task || !task->mm) {
        x86_64_ldt_load_mm(NULL);
        return;
    }

    /* 1. Install incoming mm's LDT and task's GDT TLS slots BEFORE reloading
     *    any segment selector that may index them. */
    x86_64_ldt_load_mm(task->mm);
    uint64_t *cpu_gdt = gdt[cpu];
    cpu_gdt[X86_64_GDT_TLS_MIN + 0] = task->arch_gdt_tls[0];
    cpu_gdt[X86_64_GDT_TLS_MIN + 1] = task->arch_gdt_tls[1];
    cpu_gdt[X86_64_GDT_TLS_MIN + 2] = task->arch_gdt_tls[2];

    /* 2. Restore user %ds and %es (validated to CPL3 or 0). */
    uint16_t cur_ds = 0, cur_es = 0;
    __asm__ __volatile__("movw %%ds, %0" : "=r"(cur_ds));
    __asm__ __volatile__("movw %%es, %0" : "=r"(cur_es));
    uint16_t want_ds = x86_64_selector_valid_data(task, task->arch_ds_sel) ? task->arch_ds_sel : 0;
    uint16_t want_es = x86_64_selector_valid_data(task, task->arch_es_sel) ? task->arch_es_sel : 0;
    if (cur_ds != want_ds || want_ds != 0)
        __asm__ __volatile__("movw %0, %%ds" :: "r"(want_ds) : "memory");
    if (cur_es != want_es || want_es != 0)
        __asm__ __volatile__("movw %0, %%es" :: "r"(want_es) : "memory");

    /* 3. Restore %fs and user FS base.  When arch_fs_sel != 0 (32-bit WoW64
     *    TEB via LDT or GDT TLS), reload %fs to refresh the descriptor limit
     *    and attributes, THEN ALWAYS restore arch_tls_fs_base to MSR_FS_BASE:
     *    Wine's __wine_unix_call_dispatcher uses wrfsbase to switch MSR_FS_BASE
     *    to pthread_teb while leaving %fs == 0x63, so a context switch during
     *    a blocking unix call must preserve the wrfsbase value instead of
     *    reverting MSR_FS_BASE to the GDT/LDT descriptor base. */
    uint16_t cur_fs = 0;
    __asm__ __volatile__("movw %%fs, %0" : "=r"(cur_fs));
    uint16_t want_fs = task->arch_fs_sel;
    if (want_fs != 0 && x86_64_selector_valid_data(task, want_fs)) {
        __asm__ __volatile__("movw %0, %%fs" :: "r"(want_fs) : "memory");
    } else {
        if (want_fs != 0)
            task->arch_fs_sel = 0;
        if (cur_fs != 0)
            __asm__ __volatile__("movw %0, %%fs" :: "r"((uint16_t)0) : "memory");
    }
    arch_write_user_fs_base(task->arch_tls_fs_base);

    /* 4. Restore %gs and user GS base (MSR_KERNEL_GS_BASE).  Loading %gs
     *    clobbers active MSR_GS_BASE (our per-CPU area), so restore the
     *    kernel per-CPU GS base immediately while IRQs are disabled, then
     *    publish the authoritative saved user GS base. */
    uint16_t cur_gs = 0;
    __asm__ __volatile__("movw %%gs, %0" : "=r"(cur_gs));
    uint16_t want_gs = task->arch_gs_sel;
    if (want_gs != 0 && x86_64_selector_valid_data(task, want_gs)) {
        uint64_t kgs_base = (uint64_t)(uintptr_t)&x86_64_cpu_areas[cpu];
        __asm__ __volatile__("movw %0, %%gs" :: "r"(want_gs) : "memory");
        wrmsr(0xC0000101U, kgs_base);
    } else {
        if (want_gs != 0)
            task->arch_gs_sel = 0;
        if (cur_gs != 0) {
            uint64_t kgs_base = (uint64_t)(uintptr_t)&x86_64_cpu_areas[cpu];
            __asm__ __volatile__("movw %0, %%gs" :: "r"((uint16_t)0) : "memory");
            wrmsr(0xC0000101U, kgs_base);
        }
    }
    arch_write_user_gs_base(task->arch_tls_gs_base);
}

/* exec(2) rebuilds the task's trap frame in place and returns to user without
 * a context switch, so the new image's TLS must reach MSR_FS_BASE here and
 * the task struct must carry it for later switches.  exec also clears the
 * user GS base, LDT, GDT TLS slots, and 32-bit segment selectors. */
void arch_publish_user_tls(uint64_t base) {
    int irqs = arch_irqs_enabled();
    arch_local_irq_disable();
    task_t *task = (task_t *)arch_get_task_pointer();
    unsigned cpu = cpu_current_id();
    if (task) {
        task->arch_ds_sel = 0;
        task->arch_es_sel = 0;
        task->arch_fs_sel = 0;
        task->arch_gs_sel = 0;
        task->arch_gdt_tls[0] = 0;
        task->arch_gdt_tls[1] = 0;
        task->arch_gdt_tls[2] = 0;
        task->arch_tls_fs_base = base;
        task->arch_tls_gs_base = 0;
        x86_64_ldt_load_mm(task->mm);
    } else {
        x86_64_ldt_load_mm(NULL);
    }
    gdt[cpu][X86_64_GDT_TLS_MIN + 0] = 0;
    gdt[cpu][X86_64_GDT_TLS_MIN + 1] = 0;
    gdt[cpu][X86_64_GDT_TLS_MIN + 2] = 0;
    uint16_t z = 0;
    __asm__ __volatile__("movw %0, %%ds; movw %0, %%es; movw %0, %%fs" :: "r"(z) : "memory");
    uint16_t cur_gs = 0;
    __asm__ __volatile__("movw %%gs, %0" : "=r"(cur_gs));
    if (cur_gs != 0) {
        uint64_t kgs_base = (uint64_t)(uintptr_t)&x86_64_cpu_areas[cpu];
        __asm__ __volatile__("movw %0, %%gs" :: "r"(z) : "memory");
        wrmsr(0xC0000101U, kgs_base);
    }
    arch_write_user_fs_base(base);
    arch_write_user_gs_base(0);
    if (irqs)
        arch_local_irq_enable();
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
        if (irq < 256 && firmware_vector_valid[irq] && firmware_vector_gsi[irq] < 256)
            g_pci_gsi_firq[firmware_vector_gsi[irq]]++;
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

static int x86_64_fpe_code_from_status(uint32_t active)
{
    if (active & 0x01U)
        return FPE_FLTINV;
    if (active & 0x04U)
        return FPE_FLTDIV;
    if (active & 0x08U)
        return FPE_FLTOVF;
    if (active & 0x12U) /* UE (0x10) or DE (0x02) */
        return FPE_FLTUND;
    if (active & 0x20U)
        return FPE_FLTRES;
    return FPE_FLTINV;
}

int arch_handle_user_exception(trap_context_t *ctx, reg_t code,
                               vaddr_t sepc, vaddr_t stval)
{
    (void)stval;
    if (!ctx)
        return 0;

    if ((code == CAUSE_INSN_FAULT && ctx->trapno == 13) ||
        (code == CAUSE_LOAD_FAULT && ctx->trapno == 12)) {
        return trap_deliver_user_sync_signal(ctx, SIGSEGV, 0, SI_KERNEL);
    }

    switch (code) {
    case CAUSE_X86_DIVIDE_ERROR:
        return trap_deliver_user_sync_signal(ctx, SIGFPE, sepc, FPE_INTDIV);
    case CAUSE_X86_DEBUG:
        /* Preserve faulting RFLAGS (including TF) in ucontext; signal_frame.c
         * clears TF upon handler entry so single-step handlers observe the
         * faulting flags without re-trapping inside the handler. */
        return trap_deliver_user_sync_signal(ctx, SIGTRAP, sepc, TRAP_TRACE);
    case CAUSE_X86_X87_FPU: {
        uint16_t sw = 0, cw = 0;
        __asm__ __volatile__("fnstsw %0; fnstcw %1" : "=m"(sw), "=m"(cw));
        uint32_t active = (uint32_t)sw & (~(uint32_t)cw & 0x3FU);
        return trap_deliver_user_sync_signal(ctx, SIGFPE, sepc,
                                             x86_64_fpe_code_from_status(active));
    }
    case CAUSE_X86_SIMD_FPU: {
        uint32_t mxcsr = 0;
        __asm__ __volatile__("stmxcsr %0" : "=m"(mxcsr));
        uint32_t active = (mxcsr & 0x3FU) & ~((mxcsr >> 7) & 0x3FU);
        return trap_deliver_user_sync_signal(ctx, SIGFPE, sepc,
                                             x86_64_fpe_code_from_status(active));
    }
    case CAUSE_X86_ALIGN_CHECK:
        return trap_deliver_user_sync_signal(ctx, SIGBUS, 0, BUS_ADRALN);
    case CAUSE_X86_SEG_NOT_PRESENT:
        return trap_deliver_user_sync_signal(ctx, SIGSEGV, 0, SI_KERNEL);
    default:
        return 0;
    }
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
