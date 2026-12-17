#ifndef _ARCH_X86_64_PLATFORM_H
#define _ARCH_X86_64_PLATFORM_H

#include "core/types.h"
#include "kernel_load.h"

/* Physical memory layout (QEMU q35, 1GB) */
#define PHYS_MEMORY_BASE   0x00000000UL
#define PHYS_MEMORY_END    0x40000000UL
#define KERNEL_ENTRY       ((paddr_t)X86_KERNEL_LOAD_ADDRESS)
#define PAGE_OFFSET        0xFFFF800000000000UL
#define USER_VA_LIMIT      0x0000800000000000UL

/* Reserve the first PDPT slots for RAM. Device aliases use slots above it. */
#define X86_HIGH_RAM_MAP_END  (64ULL << 30)

/* RAM ranges are discovered at boot from the multiboot memory map (see
 * arch/x86_64/platform/firmware.c).  The old inline here returned a hardcoded
 * [0, PHYS_MEMORY_END) that ignored -m and capped the kernel at 1 GiB. */
size_t arch_ram_range_count(void);
int arch_ram_range(size_t idx, paddr_t *base, paddr_t *end);

/* MMIO base addresses (kernel virtual) */
#define LAPIC_PHYS_BASE    0xFEE00000UL
#define LAPIC_BASE         (LAPIC_PHYS_BASE + PAGE_OFFSET)
/* I/O APIC window.  The address is a firmware fact, not an architectural
 * constant: the MADT publishes one entry per controller and real chipsets put
 * them wherever the address map allows.  0xFEC00000 was QEMU's choice and is
 * kept only as the answer for a machine that published no MADT entry. */
#define IOAPIC_FALLBACK_BASE 0xFEC00000UL
#define IOAPIC_MAX          4U
#define PCI_ECAM_BASE      (0xB0000000UL + PAGE_OFFSET)
#define PCI_MMIO_BASE      (0xC0000000UL + PAGE_OFFSET)

/* Bootstrap map limit before the firmware RAM map is processed. */
#define PHYS_MAP_LIMIT     0x100000000ULL

/* UART - COM1 uses I/O ports, not MMIO */
#define UART0_PORT         0x3F8
#define UART0_IRQ          4
#define KEYBOARD_IRQ       1

/* IRQ vectors */
#define IRQ_VECTOR_TIMER   0x20
#define IRQ_VECTOR_UART    0x24
#define IRQ_VECTOR_PCI     0x22
#define IRQ_VECTOR_KEYBOARD 0x21
#define IRQ_VECTOR_RESCHEDULE 0xF0
#define IRQ_VECTOR_TLB_FLUSH 0xF1
#ifdef CONFIG_QEMU_SHARED_SMP
void x86_64_shared_qemu_poll(void);
#endif

/* The I/O APIC windows, as learned from the MADT.  Count is 0 when firmware
 * published none, in which case every accessor falls back to a single
 * controller at IOAPIC_FALLBACK_BASE -- the arrangement QEMU's legacy path uses.
 * Reading the redirection-entry count means touching the controller, so it is
 * done once during trap_init and cached here rather than per access. */
unsigned  arch_ioapic_count(void);
uintptr_t arch_ioapic_base(unsigned idx);
uint32_t  arch_ioapic_entries(unsigned idx);
/* APIC ID the controller forwards to.  Hardcoding 0 delivers an INTx line to a
 * processor that may not exist: firmware routinely renumbers I/O APICs, and a
 * redirection entry aimed at a wrong ID raises nothing at all. */
uint32_t  arch_ioapic_dest_id(unsigned idx);
/* Which controller owns @gsi and which of its entries that is.  -ENODEV when the
 * GSI falls in no published range, which is how a stale routing guess is caught
 * before it is programmed. */
int       arch_ioapic_gsi_lookup(uint32_t gsi, unsigned *idx, uint32_t *entry);
/* Count of fully-handled interrupts seen on an IOAPIC-routed vector.  A routed
 * line that firmware had already claimed to someone else shows up as a vector
 * that was programmed and never fired, which is otherwise indistinguishable from
 * a device that is simply idle. */
uint64_t  x86_64_pci_gsi_firq_count(uint32_t gsi);
/* Sentinel returned by arch_pci_prt_gsi() when no firmware routing table
 * answers for a line: no DSDT, no _PRT for that bus, or an entry in it this
 * kernel refuses to trust.  Distinct from a routing table saying GSI 0. */
#define PCI_PRT_GSI_NONE 0xFFFFFFFFU
/* Where firmware says an INTx line goes, read out of the ACPI DSDT's _PRT.
 * @pin is 1..4 (A..D).  Returns PCI_PRT_GSI_NONE when firmware says nothing
 * usable. */
uint32_t  arch_pci_prt_gsi(int bus, int dev, int pin);
uint32_t arch_pci_prt_gsi_fn(int bus, int dev, int function, int pin);
/* i440fx PIRQ links: PIIX3 config 0x60..0x63 route PIRQA..PIRQD to ISA IRQs.
 * read returns 0..15, or -1 when the machine is not i440fx; program writes
 * @irq and verifies the readback (the chipset latches the byte). */
int  arch_pci_pirq_read(int pirq);
int  arch_pci_pirq_program(int pirq, int irq);
/* Mask/unmask the interrupt source behind a driver IRQ line id: the IOAPIC
 * entry for a routed PCI vector (0x40+gsi), or the device table mask for MSI-X. */
void x86_64_pci_irq_set_masked(int vector, int masked);
/* Force a legacy ISA line onto the IOAPIC with edge/active-high semantics.
 * The PS/2 path uses this when ACPI already mapped GSI1/GSI12 with different
 * trigger flags and arch_firmware_irq_map() refuses to steal the entry. */
int x86_64_route_isa_irq_forced(uint32_t gsi, uint32_t vector);
void x86_64_set_trap_state(uint64_t cause, uint64_t epc, uint64_t tval);
uint64_t x86_64_get_trap_cause(void);
uint64_t x86_64_get_trap_epc(void);
uint64_t x86_64_get_trap_tval(void);
void x86_64_set_trap_epc(uint64_t value);
unsigned x86_64_apic_to_cpu(unsigned apic_id);
int x86_64_smp_start_ap(unsigned apic_id, uintptr_t entry,
                        unsigned logical_id);
/* Returns 0 once the ICR write for the message has been issued, non-zero if
 * the ICR was still busy and no message went out.  Callers that wait for a
 * reply have to be able to tell the two apart. */
int x86_64_smp_send_ipi(unsigned apic_id, uint32_t vector);
/* Remote TLB shootdown (SMP): sends an IPI to each target CPU and waits for
 * its CR3 reload to complete before returning.  Registered as the board's
 * remote_tlb_flush op; without it, x86_64 SMP leaves stale user translations
 * on remote CPUs after COW/mmap/munmap PTE changes. */
int x86_64_smp_remote_tlb_flush(uint32_t logical_mask, uint64_t addr,
                                uint64_t size);
int x86_64_smp_remote_tlb_flush_asid(uint32_t logical_mask, uint64_t addr,
                                     uint64_t size, uint32_t asid);
/* IPI handler run on the target CPU: reloads CR3 (full local TLB flush) and
 * acknowledges the request generation. */
void x86_64_ipi_tlb_flush_handler(void);
void x86_64_smp_secondary_init(void);
void x86_64_timer_quiesce(void);

/* Exception / pseudo-cause codes
 * x86_64 does not have a unified cause register like RISC-V.
 * We map CPU exceptions to pseudo-codes used by the generic trap.c.
 */
#define CAUSE_ECALL_U           0x80   /* syscall instruction */
#define CAUSE_INSN_MISALIGNED   0
#define CAUSE_INSN_FAULT        1      /* #GP or #PF on fetch */
#define CAUSE_ILLEGAL_INSN      2      /* #UD */
#define CAUSE_BREAKPOINT        3      /* #BP */
#define CAUSE_LOAD_MISALIGNED   4
#define CAUSE_LOAD_FAULT        5      /* #PF on read */
#define CAUSE_STORE_MISALIGNED  6
#define CAUSE_STORE_FAULT       7      /* #PF on write */
#define CAUSE_INSN_PAGE_FAULT   12     /* #PF (same as 13/14, code disambiguates) */
#define CAUSE_LOAD_PAGE_FAULT   13     /* #PF on read */
#define CAUSE_STORE_PAGE_FAULT  14     /* #PF on write */
#define CAUSE_PAGE_MODIFICATION 0xFF   /* software placeholder */

/* x86_64-private exception pseudo-causes (0x100 + vector) avoiding
 * numerical collision with CAUSE_* (0..14) and 0x80/0xFF. */
#define CAUSE_X86_EXC_BASE      0x100UL
#define CAUSE_X86_DIVIDE_ERROR  (CAUSE_X86_EXC_BASE + 0)   /* #DE (0)  */
#define CAUSE_X86_DEBUG         (CAUSE_X86_EXC_BASE + 1)   /* #DB (1)  */
#define CAUSE_X86_SEG_NOT_PRESENT (CAUSE_X86_EXC_BASE + 11) /* #NP (11) */
#define CAUSE_X86_X87_FPU       (CAUSE_X86_EXC_BASE + 16)  /* #MF (16) */
#define CAUSE_X86_ALIGN_CHECK   (CAUSE_X86_EXC_BASE + 17)  /* #AC (17) */
#define CAUSE_X86_SIMD_FPU      (CAUSE_X86_EXC_BASE + 19)  /* #XM (19) */

/* Linux-aligned x86_64 GDT layout (16 8-byte slots per CPU):
 *   0  (0x00): NULL
 *   1  (0x08): Kernel CS64
 *   2  (0x10): Kernel DS
 *   3  (0x18): unused
 *   4  (0x20, RPL3 0x23): User CS32 (__USER32_CS, WoW64 compat mode)
 *   5  (0x28, RPL3 0x2B): User DS/SS (__USER_DS)
 *   6  (0x30, RPL3 0x33): User CS64 (__USER_CS)
 *   7  (0x38): X86_CPU_ID_SELECTOR (per-CPU logical ID in limit)
 *   8..9   (0x40): 16-byte TSS64 descriptor
 *   10..11 (0x50): 16-byte LDT64 descriptor
 *   12..14 (0x60..0x70, RPL3 0x63/0x6B/0x73): per-thread GDT TLS slots
 *   15     (0x78): unused */
#define X86_64_GDT_ENTRIES       16U
#define X86_64_GDT_KERNEL_CS     1U
#define X86_64_GDT_KERNEL_DS     2U
#define X86_64_GDT_USER32_CS     4U
#define X86_64_GDT_USER_DS       5U
#define X86_64_GDT_USER64_CS     6U
#define X86_64_GDT_TSS           8U
#define X86_64_GDT_LDT           10U
#define X86_64_GDT_TLS_MIN       12U
#define X86_64_GDT_TLS_COUNT     3U

#define X86_64_USER32_CS_SEL     0x23U
#define X86_64_USER_DS_SEL       0x2BU
#define X86_64_USER64_CS_SEL     0x33U
#define X86_64_TSS_SEL           0x40U
#define X86_64_LDT_SEL           0x50U

struct mm_struct;
struct task_t;
void x86_64_gdt_set_tls_slot(unsigned cpu, unsigned slot, uint64_t desc);
int  x86_64_gdt_load_ldt_raw(unsigned cpu, uint64_t base, uint32_t limit,
                             uint64_t gen);
void x86_64_ldt_load_mm(struct mm_struct *mm);
void x86_64_ldt_sync_current_cpu(void);
int  x86_64_ldt_clone_mm(struct mm_struct *dst, struct mm_struct *src);
void x86_64_ldt_destroy_mm(struct mm_struct *mm);
int  x86_64_selector_valid_data(const struct task_t *t, uint16_t sel);
int  x86_64_selector_valid_ss(const struct task_t *t, uint16_t sel);
int  x86_64_selector_valid_code(const struct task_t *t, uint16_t sel);

#define CAUSE_INTR_MASK         (1UL << 63)
#define CAUSE_CODE_MASK         ((1UL << 63) - 1)

/* LAPIC register offsets */
#define LAPIC_ID        0x020
#define LAPIC_VER       0x030
#define LAPIC_TPR       0x080
#define LAPIC_EOI       0x0B0
#define LAPIC_SVR       0x0F0
#define LAPIC_ESR       0x280
#define LAPIC_ICR_LOW   0x300
#define LAPIC_ICR_HIGH  0x310
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_THERMAL 0x330
#define LAPIC_LVT_PERF  0x340
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERROR 0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR  0x390
#define LAPIC_TIMER_DIV  0x3E0
#define LAPIC_LVT_MASKED (1 << 16)

/* Timer frequency (TSC approx 1GHz on QEMU) */
#define ARCH_TIMER_FREQ    1000000000UL

/* Page table constants (4-level) */
#define ARCH_PT_LEVELS     4
#define ARCH_PT_ROOT_LEVEL 3
#define ARCH_PT_BITS       9
#define ARCH_PT_ENTRIES    512
#define ARCH_PT_USER_START 0
#define ARCH_PT_USER_END   256

/* sstatus bits (RISC-V compat aliases for arch-agnostic code) */
#define SSTATUS_SIE     (1UL << 9)
#define SSTATUS_SPIE    (1UL << 9)
#define SSTATUS_SPP     0
#define SSTATUS_FS_OFF    0
#define SSTATUS_FS_INITIAL 0
#define SSTATUS_FS_CLEAN   0
#define SSTATUS_FS_DIRTY   0
#define SSTATUS_FS_MASK    0

extern uint64_t boot_pgdir[512];
void x86_64_timer_ensure_deadline(uint64_t ticks);

/*
 * Remove the temporary identity mapping in PML4[0].  The boot code needs it to
 * enter long mode, but if it is left in boot_pgdir it will be copied into every
 * user page table by pt_map_kernel() and shadow the user lower half with
 * supervisor-only entries.  Call after the idle page table has been created.
 */
static inline void arch_unmap_boot_identity(void) {
    boot_pgdir[0] = 0;
    __asm__ __volatile__(
        "movq %%cr3, %%rax\n\t"
        "movq %%rax, %%cr3\n\t"
        ::: "rax", "memory");
}

#endif
