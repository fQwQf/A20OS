#ifdef CONFIG_X86_64

#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "abi/linux/syscall_impl.h"
#include "core/cpu.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "mm/slab.h"
#include "mm/vm.h"
#include "platform.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

#define X86_LDT_ENTRIES          8192U
#define X86_LDT_ENTRY_SIZE       8U
#define X86_LDT_MAX_BYTES        ((size_t)X86_LDT_ENTRIES * X86_LDT_ENTRY_SIZE)
#define X86_LDT_DEFAULT_BYTES    128U
#define X86_LDT_GROW_STEP        512U

#define MODIFY_LDT_READ          0
#define MODIFY_LDT_WRITE         1
#define MODIFY_LDT_READ_DEFAULT  2
#define MODIFY_LDT_WRITE2        0x11

struct x86_user_desc {
    uint32_t entry_number;
    uint32_t base_addr;
    uint32_t limit;
    uint32_t seg_32bit       : 1;
    uint32_t contents        : 2;
    uint32_t read_exec_only  : 1;
    uint32_t limit_in_pages  : 1;
    uint32_t seg_not_present : 1;
    uint32_t useable         : 1;
    uint32_t lm              : 1;
    uint32_t _unused         : 24;
};

_Static_assert(sizeof(struct x86_user_desc) == 16,
               "Linux x86 user_desc ABI must be 16 bytes");

typedef struct x86_64_ldt {
    spinlock_t lock;
    uint32_t   nr_entries;
    uint32_t   _pad;
    uint64_t   gen;
    uint64_t   entries[X86_LDT_ENTRIES];
} x86_64_ldt_t;

static spinlock_t g_ldt_attach_lock = SPINLOCK_INIT;
static uint64_t   g_ldt_gen_seq = 0;

static int user_desc_is_empty(const struct x86_user_desc *d) {
    return d->base_addr == 0 &&
           d->limit == 0 &&
           d->contents == 0 &&
           d->read_exec_only == 1 &&
           d->seg_32bit == 0 &&
           d->limit_in_pages == 0 &&
           d->seg_not_present == 1 &&
           d->useable == 0 &&
           d->lm == 0;
}

static int user_desc_is_zero(const struct x86_user_desc *d) {
    return d->base_addr == 0 &&
           d->limit == 0 &&
           d->contents == 0 &&
           d->read_exec_only == 0 &&
           d->seg_32bit == 0 &&
           d->limit_in_pages == 0 &&
           d->seg_not_present == 0 &&
           d->useable == 0 &&
           d->lm == 0;
}

static uint64_t encode_user_desc(const struct x86_user_desc *d, int oldmode) {
    if (user_desc_is_empty(d))
        return 0ULL;
    if (oldmode && user_desc_is_zero(d))
        return 0ULL;

    uint32_t base  = d->base_addr;
    uint32_t limit = d->limit & 0xFFFFFU;
    uint8_t type = (uint8_t)(((d->contents & 3U) << 2) |
                             (((d->read_exec_only ^ 1U) & 1U) << 1) |
                             1U);
    uint8_t present = (uint8_t)((d->seg_not_present ^ 1U) & 1U);
    /* S=1 (bit 4), DPL=3 (bits 6:5), P (bit 7) */
    uint8_t access = (uint8_t)((present << 7) | (3U << 5) | (1U << 4) | type);
    uint8_t avl = oldmode ? 0U : (uint8_t)(d->useable & 1U);
    uint8_t lm  = (oldmode || d->seg_32bit) ? 0U : (uint8_t)(d->lm & 1U);
    uint8_t db  = (uint8_t)(d->seg_32bit & 1U);
    uint8_t g   = (uint8_t)(d->limit_in_pages & 1U);
    uint8_t flags = (uint8_t)((g << 3) | (db << 2) | (lm << 1) | avl);

    return ((uint64_t)(limit & 0xFFFFU)) |
           ((uint64_t)(base & 0xFFFFU) << 16) |
           ((uint64_t)((base >> 16) & 0xFFU) << 32) |
           ((uint64_t)access << 40) |
           ((uint64_t)((limit >> 16) & 0xFU) << 48) |
           ((uint64_t)(flags & 0xFU) << 52) |
           ((uint64_t)((base >> 24) & 0xFFU) << 56);
}

static void decode_user_desc(uint64_t desc, uint32_t entry_number,
                             struct x86_user_desc *out) {
    memset(out, 0, sizeof(*out));
    out->entry_number = entry_number;
    if (desc == 0ULL) {
        out->read_exec_only = 1;
        out->seg_not_present = 1;
        return;
    }
    uint32_t base = (uint32_t)(((desc >> 16) & 0xFFFFFFULL) |
                               (((desc >> 56) & 0xFFULL) << 24));
    uint32_t limit = (uint32_t)((desc & 0xFFFFULL) |
                                (((desc >> 48) & 0xFULL) << 16));
    uint8_t access = (uint8_t)((desc >> 40) & 0xFFU);
    uint8_t flags  = (uint8_t)((desc >> 52) & 0xFU);

    out->base_addr       = base;
    out->limit           = limit;
    out->contents        = (access >> 2) & 3U;
    out->read_exec_only  = ((access >> 1) & 1U) ^ 1U;
    out->seg_not_present = ((access >> 7) & 1U) ^ 1U;
    out->useable         = flags & 1U;
    out->lm              = (flags >> 1) & 1U;
    out->seg_32bit       = (flags >> 2) & 1U;
    out->limit_in_pages  = (flags >> 3) & 1U;
}

static int desc_is_valid_user_data(uint64_t desc) {
    uint8_t access = (uint8_t)((desc >> 40) & 0xFFU);
    if ((access & 0xF0U) != 0xF0U) /* P=1, DPL=3, S=1 */
        return 0;
    if ((access & 0x08U) != 0 && (access & 0x02U) == 0) /* execute-only code */
        return 0;
    return 1;
}

static int desc_is_valid_user_ss(uint64_t desc) {
    uint8_t access = (uint8_t)((desc >> 40) & 0xFFU);
    /* P=1, DPL=3, S=1, Data (bit3=0), Writable (bit1=1) */
    return (access & 0xFAU) == 0xF2U;
}

static int desc_is_valid_user_code(uint64_t desc) {
    uint8_t access = (uint8_t)((desc >> 40) & 0xFFU);
    if ((access & 0xF8U) != 0xF8U) /* P=1, DPL=3, S=1, Code=1 */
        return 0;
    if (((desc >> 53) & 3ULL) == 3ULL) /* L=1 && D=1 is reserved */
        return 0;
    return 1;
}

static uint64_t lookup_ldt_desc(const task_t *t, uint16_t sel) {
    if (!t || !t->mm)
        return 0ULL;
    x86_64_ldt_t *ldt = (x86_64_ldt_t *)__atomic_load_n(&t->mm->arch_ldt,
                                                        __ATOMIC_ACQUIRE);
    if (!ldt)
        return 0ULL;
    uint32_t idx = (uint32_t)(sel >> 3);
    uint32_t nr = __atomic_load_n(&ldt->nr_entries, __ATOMIC_ACQUIRE);
    if (idx >= nr)
        return 0ULL;
    return __atomic_load_n(&ldt->entries[idx], __ATOMIC_ACQUIRE);
}

int x86_64_selector_valid_data(const task_t *t, uint16_t sel) {
    if (sel == 0)
        return 1;
    if ((sel & 3U) != 3U)
        return 0;
    if (sel == X86_64_USER_DS_SEL)
        return 1;
    if ((sel & 4U) == 0) {
        uint32_t idx = (uint32_t)(sel >> 3);
        if (t && idx >= X86_64_GDT_TLS_MIN &&
            idx < X86_64_GDT_TLS_MIN + X86_64_GDT_TLS_COUNT) {
            return desc_is_valid_user_data(
                t->arch_gdt_tls[idx - X86_64_GDT_TLS_MIN]);
        }
        return 0;
    }
    return desc_is_valid_user_data(lookup_ldt_desc(t, sel));
}

int x86_64_selector_valid_ss(const task_t *t, uint16_t sel) {
    if (sel == 0 || (sel & 3U) != 3U)
        return 0;
    if (sel == X86_64_USER_DS_SEL)
        return 1;
    if ((sel & 4U) == 0) {
        uint32_t idx = (uint32_t)(sel >> 3);
        if (t && idx >= X86_64_GDT_TLS_MIN &&
            idx < X86_64_GDT_TLS_MIN + X86_64_GDT_TLS_COUNT) {
            return desc_is_valid_user_ss(
                t->arch_gdt_tls[idx - X86_64_GDT_TLS_MIN]);
        }
        return 0;
    }
    return desc_is_valid_user_ss(lookup_ldt_desc(t, sel));
}

int x86_64_selector_valid_code(const task_t *t, uint16_t sel) {
    if (sel == X86_64_USER64_CS_SEL || sel == X86_64_USER32_CS_SEL)
        return 1;
    if ((sel & 7U) != 7U) /* Must be LDT + RPL3 for custom user code */
        return 0;
    return desc_is_valid_user_code(lookup_ldt_desc(t, sel));
}

static void ldt_reload_user_segments(task_t *cur) {
    if (!cur || !cur->mm)
        return;
    uint16_t sel = 0;
    __asm__ __volatile__("movw %%ds, %0" : "=r"(sel));
    if (sel & 4U) {
        uint16_t next = x86_64_selector_valid_data(cur, sel) ? sel : 0;
        __asm__ __volatile__("movw %0, %%ds" :: "r"(next) : "memory");
        cur->arch_ds_sel = next;
    }
    __asm__ __volatile__("movw %%es, %0" : "=r"(sel));
    if (sel & 4U) {
        uint16_t next = x86_64_selector_valid_data(cur, sel) ? sel : 0;
        __asm__ __volatile__("movw %0, %%es" :: "r"(next) : "memory");
        cur->arch_es_sel = next;
    }
    __asm__ __volatile__("movw %%fs, %0" : "=r"(sel));
    if (sel & 4U) {
        uint64_t prev_fs_base = arch_read_user_fs_base();
        if (x86_64_selector_valid_data(cur, sel)) {
            __asm__ __volatile__("movw %0, %%fs" :: "r"(sel) : "memory");
            if (prev_fs_base > 0xFFFFFFFFULL)
                arch_write_user_fs_base(prev_fs_base);
            cur->arch_tls_fs_base = arch_read_user_fs_base();
        } else {
            __asm__ __volatile__("movw %0, %%fs" :: "r"((uint16_t)0) : "memory");
            cur->arch_fs_sel = 0;
            if (prev_fs_base > 0xFFFFFFFFULL) {
                arch_write_user_fs_base(prev_fs_base);
                cur->arch_tls_fs_base = prev_fs_base;
            } else {
                cur->arch_tls_fs_base = 0;
            }
        }
    }
    __asm__ __volatile__("movw %%gs, %0" : "=r"(sel));
    if (sel & 4U) {
        unsigned cpu = cpu_current_id();
        uint64_t kgs_base = (uint64_t)(uintptr_t)&x86_64_cpu_areas[cpu];
        uint64_t prev_gs_base = arch_read_user_gs_base();
        if (x86_64_selector_valid_data(cur, sel)) {
            __asm__ __volatile__("movw %0, %%gs" :: "r"(sel) : "memory");
            uint64_t desc_base = rdmsr(0xC0000101U);
            wrmsr(0xC0000101U, kgs_base);
            uint64_t next_base = (prev_gs_base > 0xFFFFFFFFULL) ? prev_gs_base : desc_base;
            arch_write_user_gs_base(next_base);
            cur->arch_tls_gs_base = next_base;
        } else {
            __asm__ __volatile__("movw %0, %%gs" :: "r"((uint16_t)0) : "memory");
            wrmsr(0xC0000101U, kgs_base);
            cur->arch_gs_sel = 0;
            uint64_t next_base = (prev_gs_base > 0xFFFFFFFFULL) ? prev_gs_base : 0;
            arch_write_user_gs_base(next_base);
            cur->arch_tls_gs_base = next_base;
        }
    }
}

static int ldt_load_mm_internal(struct mm_struct *mm) {
    unsigned cpu = cpu_current_id();
    if (!mm)
        return x86_64_gdt_load_ldt_raw(cpu, 0, 0, 0);
    x86_64_ldt_t *ldt = (x86_64_ldt_t *)__atomic_load_n(&mm->arch_ldt,
                                                        __ATOMIC_ACQUIRE);
    if (!ldt)
        return x86_64_gdt_load_ldt_raw(cpu, 0, 0, 0);
    uint64_t gen = __atomic_load_n(&ldt->gen, __ATOMIC_ACQUIRE);
    uint32_t nr = __atomic_load_n(&ldt->nr_entries, __ATOMIC_ACQUIRE);
    if (nr == 0)
        return x86_64_gdt_load_ldt_raw(cpu, 0, 0, 0);
    return x86_64_gdt_load_ldt_raw(cpu, (uint64_t)(uintptr_t)ldt->entries,
                                   nr * X86_LDT_ENTRY_SIZE - 1U, gen);
}

void x86_64_ldt_load_mm(struct mm_struct *mm) {
    (void)ldt_load_mm_internal(mm);
}

void x86_64_ldt_sync_current_cpu(void) {
    task_t *cur = (task_t *)arch_get_task_pointer();
    if (ldt_load_mm_internal(cur ? cur->mm : NULL) && cur)
        ldt_reload_user_segments(cur);
}

int x86_64_ldt_clone_mm(struct mm_struct *dst, struct mm_struct *src) {
    if (!dst || !src)
        return 0;
    x86_64_ldt_t *src_ldt = (x86_64_ldt_t *)__atomic_load_n(&src->arch_ldt,
                                                            __ATOMIC_ACQUIRE);
    if (!src_ldt)
        return 0;

    x86_64_ldt_t *copy = (x86_64_ldt_t *)kmalloc(sizeof(*copy));
    if (!copy)
        return -ENOMEM;
    memset(copy, 0, sizeof(*copy));
    spin_init(&copy->lock);

    uint64_t flags = spin_lock_irqsave(&src_ldt->lock);
    uint32_t nr = src_ldt->nr_entries;
    if (nr > X86_LDT_ENTRIES)
        nr = X86_LDT_ENTRIES;
    if (nr > 0)
        memcpy(copy->entries, src_ldt->entries, (size_t)nr * X86_LDT_ENTRY_SIZE);
    copy->nr_entries = nr;
    copy->gen = __atomic_add_fetch(&g_ldt_gen_seq, 1ULL, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&src_ldt->lock, flags);

    __atomic_store_n(&dst->arch_ldt, copy, __ATOMIC_RELEASE);
    return 0;
}

void x86_64_ldt_destroy_mm(struct mm_struct *mm) {
    if (!mm)
        return;
    x86_64_ldt_t *ldt = (x86_64_ldt_t *)__atomic_exchange_n(&mm->arch_ldt, NULL,
                                                            __ATOMIC_ACQ_REL);
    if (ldt)
        kfree(ldt);
}

static x86_64_ldt_t *ldt_get_or_alloc(mm_struct_t *mm) {
    x86_64_ldt_t *ldt = (x86_64_ldt_t *)__atomic_load_n(&mm->arch_ldt,
                                                        __ATOMIC_ACQUIRE);
    if (ldt)
        return ldt;

    x86_64_ldt_t *fresh = (x86_64_ldt_t *)kmalloc(sizeof(*fresh));
    if (!fresh)
        return NULL;
    memset(fresh, 0, sizeof(*fresh));
    spin_init(&fresh->lock);
    fresh->gen = __atomic_add_fetch(&g_ldt_gen_seq, 1ULL, __ATOMIC_ACQ_REL);

    uint64_t flags = spin_lock_irqsave(&g_ldt_attach_lock);
    ldt = (x86_64_ldt_t *)__atomic_load_n(&mm->arch_ldt, __ATOMIC_ACQUIRE);
    if (!ldt) {
        __atomic_store_n(&mm->arch_ldt, fresh, __ATOMIC_RELEASE);
        ldt = fresh;
        fresh = NULL;
    }
    spin_unlock_irqrestore(&g_ldt_attach_lock, flags);

    if (fresh)
        kfree(fresh);
    return ldt;
}

static int ldt_zero_user(void *dst, size_t len) {
    static const uint8_t zeros[256];
    uint8_t *out = (uint8_t *)dst;
    while (len > 0) {
        size_t chunk = len > sizeof(zeros) ? sizeof(zeros) : len;
        if (copy_to_user(out, zeros, chunk) < 0)
            return -EFAULT;
        out += chunk;
        len -= chunk;
    }
    return 0;
}

static int64_t read_ldt(mm_struct_t *mm, void *ptr, unsigned long bytecount) {
    x86_64_ldt_t *ldt = (x86_64_ldt_t *)__atomic_load_n(&mm->arch_ldt,
                                                        __ATOMIC_ACQUIRE);
    if (!ldt)
        return 0;
    uint32_t nr = __atomic_load_n(&ldt->nr_entries, __ATOMIC_ACQUIRE);
    if (nr == 0 || bytecount == 0)
        return 0;
    size_t req = bytecount > X86_LDT_MAX_BYTES ? X86_LDT_MAX_BYTES : (size_t)bytecount;
    if (!ptr || !user_buffer_range_ok(ptr, req))
        return -EFAULT;
    size_t avail = (size_t)nr * X86_LDT_ENTRY_SIZE;
    size_t entries_size = req < avail ? req : avail;
    if (copy_to_user(ptr, ldt->entries, entries_size) < 0)
        return -EFAULT;
    if (entries_size < req &&
        ldt_zero_user((uint8_t *)ptr + entries_size, req - entries_size) < 0)
        return -EFAULT;
    return (int64_t)req;
}

static int64_t read_default_ldt(void *ptr, unsigned long bytecount) {
    if (bytecount == 0)
        return 0;
    size_t req = bytecount > X86_LDT_DEFAULT_BYTES ? X86_LDT_DEFAULT_BYTES : (size_t)bytecount;
    if (!ptr || !user_buffer_range_ok(ptr, req))
        return -EFAULT;
    if (ldt_zero_user(ptr, req) < 0)
        return -EFAULT;
    return (int64_t)req;
}

int64_t sys_modify_ldt(int func, void *ptr, unsigned long bytecount) {
    task_t *t = proc_current();
    if (!t || !t->mm)
        return -ESRCH;
    mm_struct_t *mm = t->mm;

    switch (func) {
    case MODIFY_LDT_READ:
        return read_ldt(mm, ptr, bytecount);

    case MODIFY_LDT_READ_DEFAULT:
        return read_default_ldt(ptr, bytecount);

    case MODIFY_LDT_WRITE:
    case MODIFY_LDT_WRITE2: {
        int oldmode = (func == MODIFY_LDT_WRITE);
        if (bytecount != sizeof(struct x86_user_desc))
            return -EINVAL;
        struct x86_user_desc ud;
        if (!ptr || copy_from_user(&ud, ptr, sizeof(ud)) < 0)
            return -EFAULT;
        if (ud.entry_number >= X86_LDT_ENTRIES)
            return -EINVAL;
        if (ud.contents == 3U && !user_desc_is_empty(&ud) &&
            !(oldmode && user_desc_is_zero(&ud)))
            return -EINVAL;

        uint64_t desc = encode_user_desc(&ud, oldmode);
        x86_64_ldt_t *ldt = ldt_get_or_alloc(mm);
        if (!ldt)
            return -ENOMEM;

        uint32_t need_nr = ((ud.entry_number + 1U) + X86_LDT_GROW_STEP - 1U) &
                           ~(X86_LDT_GROW_STEP - 1U);
        if (need_nr > X86_LDT_ENTRIES)
            need_nr = X86_LDT_ENTRIES;

        uint64_t flags = spin_lock_irqsave(&ldt->lock);
        __atomic_store_n(&ldt->entries[ud.entry_number], desc, __ATOMIC_RELEASE);
        if (need_nr > ldt->nr_entries)
            __atomic_store_n(&ldt->nr_entries, need_nr, __ATOMIC_RELEASE);
        uint64_t next_gen = __atomic_add_fetch(&g_ldt_gen_seq, 1ULL,
                                               __ATOMIC_ACQ_REL);
        __atomic_store_n(&ldt->gen, next_gen, __ATOMIC_RELEASE);
        x86_64_ldt_sync_current_cpu();
        spin_unlock_irqrestore(&ldt->lock, flags);

#if CONFIG_NR_CPUS > 1
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t active = __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE);
        if (active & ~(1U << arch_current_cpu_id()))
            x86_64_smp_remote_tlb_flush(active, 0, 0);
#endif
        return 0;
    }

    default:
        return -ENOSYS;
    }
}

int64_t sys_ia32_set_thread_area(void *u_info) {
    task_t *t = proc_current();
    if (!t || !t->mm)
        return -ESRCH;
    if (!u_info)
        return -EFAULT;

    struct x86_user_desc ud;
    if (copy_from_user(&ud, u_info, sizeof(ud)) < 0)
        return -EFAULT;

    uint32_t idx;
    if (ud.entry_number == 0xFFFFFFFFU) {
        int found = -1;
        for (unsigned i = 0; i < X86_64_GDT_TLS_COUNT; i++) {
            if (t->arch_gdt_tls[i] == 0ULL) {
                found = (int)i;
                break;
            }
        }
        if (found < 0)
            return -ESRCH;
        idx = X86_64_GDT_TLS_MIN + (uint32_t)found;
        ud.entry_number = idx;
        if (copy_to_user(u_info, &ud.entry_number, sizeof(ud.entry_number)) < 0)
            return -EFAULT;
    } else {
        if (ud.entry_number < X86_64_GDT_TLS_MIN ||
            ud.entry_number >= X86_64_GDT_TLS_MIN + X86_64_GDT_TLS_COUNT)
            return -EINVAL;
        idx = ud.entry_number;
    }

    if (ud.contents == 3U && !user_desc_is_empty(&ud))
        return -EINVAL;

    uint64_t desc = encode_user_desc(&ud, 0);
    unsigned slot = idx - X86_64_GDT_TLS_MIN;
    uint16_t slot_sel = (uint16_t)((idx << 3) | 3U);

    int irqs = arch_irqs_enabled();
    arch_local_irq_disable();
    t->arch_gdt_tls[slot] = desc;
    x86_64_gdt_set_tls_slot(cpu_current_id(), slot, desc);

    /* If this thread already has slot_sel loaded in %fs, refresh the hidden
     * descriptor cache so the updated base takes effect immediately. */
    uint16_t cur_fs = 0;
    __asm__ __volatile__("movw %%fs, %0" : "=r"(cur_fs));
    if (cur_fs == slot_sel) {
        if (desc_is_valid_user_data(desc)) {
            __asm__ __volatile__("movw %0, %%fs" :: "r"(slot_sel) : "memory");
            t->arch_tls_fs_base = arch_read_user_fs_base();
        } else {
            __asm__ __volatile__("movw %0, %%fs" :: "r"((uint16_t)0) : "memory");
            t->arch_fs_sel = 0;
            t->arch_tls_fs_base = 0;
        }
    }
    if (irqs)
        arch_local_irq_enable();

    return 0;
}

int64_t sys_ia32_get_thread_area(void *u_info) {
    task_t *t = proc_current();
    if (!t || !t->mm)
        return -ESRCH;
    if (!u_info)
        return -EFAULT;

    struct x86_user_desc ud;
    if (copy_from_user(&ud, u_info, sizeof(ud)) < 0)
        return -EFAULT;

    if (ud.entry_number < X86_64_GDT_TLS_MIN ||
        ud.entry_number >= X86_64_GDT_TLS_MIN + X86_64_GDT_TLS_COUNT)
        return -EINVAL;

    uint64_t desc = t->arch_gdt_tls[ud.entry_number - X86_64_GDT_TLS_MIN];
    decode_user_desc(desc, ud.entry_number, &ud);
    if (copy_to_user(u_info, &ud, sizeof(ud)) < 0)
        return -EFAULT;
    return 0;
}

#endif /* CONFIG_X86_64 */
