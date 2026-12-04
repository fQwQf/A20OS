#include "core/arch.h"
#include "core/klog.h"
#include "core/panic.h"
#include "core/preempt.h"
#include "core/smp.h"
#include "core/sync.h"

/*
 * x86_64 Hardware PCID + INVPCID allocator.
 *
 * 12-bit PCID space: PCID 0 is reserved for kernel/boot/untagged contexts;
 * PCIDs 1..4095 are allocated dynamically to user mm_struct instances using a
 * lockless rollover quarantine mirroring kernel/arch/riscv64/platform/asid.c.
 */
#define X86_64_PCID_BITS      12U
#define X86_64_PCID_COUNT     (1U << X86_64_PCID_BITS)
#define X86_64_PCID_MAX       (X86_64_PCID_COUNT - 1U)
#define X86_64_PCID_WORD_BITS 64U
#define X86_64_PCID_WORDS     (X86_64_PCID_COUNT / X86_64_PCID_WORD_BITS)

uint8_t x86_64_pcid_enabled = 0;

static mutex_t g_x86_64_pcid_lock = MUTEX_INIT;
static uint64_t g_x86_64_pcid_live[X86_64_PCID_WORDS];
static uint64_t g_x86_64_pcid_eligible[X86_64_PCID_WORDS];
static uint32_t g_x86_64_pcid_cursor = 1;
static uint8_t g_x86_64_pcid_hw_supported = 0;

static int x86_64_cpuid_has_pcid_invpcid(int *has_pcid, int *has_invpcid)
{
    uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ __volatile__("cpuid"
                         : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx)
                         : "a"(0), "c"(0));
    *has_pcid = 0;
    *has_invpcid = 0;
    if (max_leaf >= 1) {
        uint32_t a1 = 0, b1 = 0, c1 = 0, d1 = 0;
        __asm__ __volatile__("cpuid"
                             : "=a"(a1), "=b"(b1), "=c"(c1), "=d"(d1)
                             : "a"(1), "c"(0));
        *has_pcid = (c1 & (1U << 17)) != 0;
    }
    if (max_leaf >= 7) {
        uint32_t a7 = 0, b7 = 0, c7 = 0, d7 = 0;
        __asm__ __volatile__("cpuid"
                             : "=a"(a7), "=b"(b7), "=c"(c7), "=d"(d7)
                             : "a"(7), "c"(0));
        *has_invpcid = (b7 & (1U << 10)) != 0;
    }
    return *has_pcid && *has_invpcid;
}

void x86_64_pcid_init_cpu(void)
{
    if (cpu_current_id() == 0) {
        int has_pcid = 0, has_invpcid = 0;
        if (!x86_64_cpuid_has_pcid_invpcid(&has_pcid, &has_invpcid)) {
            kinfo("[MM] x86_64 PCID disabled (pcid=%d invpcid=%d)\n",
                  has_pcid, has_invpcid);
            return;
        }
        /* CR4.PCIDE may only be set when CR3[11:0] == 0. */
        if ((arch_read_satp() & 0xFFFUL) != 0) {
            kinfo("[MM] x86_64 PCID skipped (non-zero boot CR3 PCID)\n");
            return;
        }
        uint64_t cr4;
        __asm__ __volatile__("mov %%cr4, %0" : "=r"(cr4));
        cr4 |= (1UL << 17);
        __asm__ __volatile__("mov %0, %%cr4" :: "r"(cr4) : "memory");

        for (uint32_t w = 0; w < X86_64_PCID_WORDS; w++) {
            g_x86_64_pcid_live[w] = 0;
            g_x86_64_pcid_eligible[w] = ~0ULL;
        }
        g_x86_64_pcid_eligible[0] &= ~1ULL; /* reserve PCID 0 */
        g_x86_64_pcid_cursor = 1;
        g_x86_64_pcid_hw_supported = 1;
        __atomic_store_n(&x86_64_pcid_enabled, 1, __ATOMIC_RELEASE);
        kinfo("[MM] x86_64 PCID+INVPCID enabled (12-bit, %u contexts)\n",
              X86_64_PCID_MAX);
        return;
    }

    if (__atomic_load_n(&g_x86_64_pcid_hw_supported, __ATOMIC_ACQUIRE) &&
        (arch_read_satp() & 0xFFFUL) == 0) {
        uint64_t cr4;
        __asm__ __volatile__("mov %%cr4, %0" : "=r"(cr4));
        cr4 |= (1UL << 17);
        __asm__ __volatile__("mov %0, %%cr4" :: "r"(cr4) : "memory");
    }
}

static void x86_64_pcid_flush_all_cpus(void)
{
    preempt_disable();
    x86_64_invpcid(3, 0, 0);
    if (smp_remote_tlb_flush_supported()) {
        uint32_t online = smp_online_cpu_mask();
        if (online && smp_remote_tlb_flush_asid(online, 0, 0, 0) < 0)
            panic("x86_64 PCID rollover remote TLB flush failed");
    }
    preempt_enable();
}

uint32_t x86_64_pcid_alloc(void)
{
    if (!__atomic_load_n(&x86_64_pcid_enabled, __ATOMIC_ACQUIRE))
        return 0;

    mutex_lock(&g_x86_64_pcid_lock);
    for (unsigned pass = 0; pass < 2; pass++) {
        for (uint32_t scanned = 0; scanned < X86_64_PCID_MAX; scanned++) {
            uint32_t pcid = g_x86_64_pcid_cursor++;
            if (g_x86_64_pcid_cursor > X86_64_PCID_MAX)
                g_x86_64_pcid_cursor = 1;
            uint64_t bit = 1ULL << (pcid % X86_64_PCID_WORD_BITS);
            uint32_t word = pcid / X86_64_PCID_WORD_BITS;
            if (!(g_x86_64_pcid_eligible[word] & bit))
                continue;
            g_x86_64_pcid_eligible[word] &= ~bit;
            g_x86_64_pcid_live[word] |= bit;
            mutex_unlock(&g_x86_64_pcid_lock);
            return pcid;
        }

        /* Quarantine rollover: flush all PCIDs everywhere before reusing any
         * PCID that had been released since the previous boundary. */
        x86_64_pcid_flush_all_cpus();
        for (uint32_t w = 0; w < X86_64_PCID_WORDS; w++)
            g_x86_64_pcid_eligible[w] = ~g_x86_64_pcid_live[w];
        g_x86_64_pcid_eligible[0] &= ~1ULL;
    }
    mutex_unlock(&g_x86_64_pcid_lock);
    panic("x86_64 PCID space exhausted (%u concurrent address spaces)",
          X86_64_PCID_MAX);
}

void x86_64_pcid_release(uint32_t pcid)
{
    if (!pcid)
        return;
    if (pcid > X86_64_PCID_MAX)
        panic("x86_64 PCID out of range: %u", pcid);
    mutex_lock(&g_x86_64_pcid_lock);
    uint32_t word = pcid / X86_64_PCID_WORD_BITS;
    uint64_t bit = 1ULL << (pcid % X86_64_PCID_WORD_BITS);
    if (!(g_x86_64_pcid_live[word] & bit)) {
        mutex_unlock(&g_x86_64_pcid_lock);
        panic("x86_64 PCID double release: %u", pcid);
    }
    g_x86_64_pcid_live[word] &= ~bit;
    mutex_unlock(&g_x86_64_pcid_lock);
}
