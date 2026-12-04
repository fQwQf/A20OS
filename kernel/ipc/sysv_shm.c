#include "proc/resource_ns.h"
/*
 * A20OS SysV SHM — shmget(2) / shmat(2) / shmdt(2) / shmctl(2).
 *
 * The shmctl(2) reply is a byte-exact replica of the struct the *caller*
 * declared, because the caller reads it in userspace with no kernel help.  The
 * reference is user/external/musl/arch/generic/bits/{ipc,shm}.h, which is what
 * an unmodified musl program (git, vim, X11) compiles against:
 *
 *   struct ipc_perm { key_t __ipc_perm_key; uid_t uid; gid_t gid; uid_t cuid;
 *                     gid_t cgid; mode_t mode; int __ipc_perm_seq;
 *                     long __pad1; long __pad2; };            = 48 bytes
 *   struct shmid_ds  { struct ipc_perm shm_perm; size_t shm_segsz;
 *                     time_t shm_atime, shm_dtime, shm_ctime;
 *                     pid_t shm_cpid, shm_lpid; unsigned long shm_nattch,
 *                     __pad1, __pad2; };                      = 112 bytes
 *
 * NOTE: this is deliberately NOT Linux's internal `struct shmid64_ds`, which is
 * 96 bytes because the kernel keeps a 32-byte ipc64_perm and widens it on the
 * way out.  A20OS stores the userspace shape directly, which is both smaller
 * and one copy_to_user instead of two.  Do not "fix" this against
 * include/uapi/linux/shm.h -- match musl and glibc, which agree with each
 * other on the 48-byte perm.
 *
 * IPC_64_BIT is load-bearing, not decoration.  musl's src/ipc/ipc.h defines
 *   IPC_TIME64 (IPC_STAT & 0x100)   -> 0 on every 64-bit arch (IPC_STAT == 2)
 *   IPC_CMD(c)  ((c) & ~IPC_TIME64) | IPC_64
 * so IPC_CMD degenerates to `c | 0x100`: musl passes 0x100 on EVERY shmctl and
 * semctl, unconditionally.  Stripping it is mandatory, not optional.
 */
#include "ipc/sysv_shm.h"

#include "core/consts.h"
#include "core/defs.h"
#include "core/lock.h"
#include "core/mman.h"
#include "core/string.h"
#include "mm/frame.h"
#include "mm/mm.h"
#include "mm/vm.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_64_BIT  0x100
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define SHM_STAT_ANY 15
#define SHM_STAT      13
#define SHM_INFO      14

/* shmat(2) attach flag.  The attach transaction (Rust) checks the DAC bits
 * for read-only versus read-write, so the mapping must honour the same
 * choice instead of always installing VM_WRITE. */
#define SHM_RDONLY    010000

#define SYSV_SHM_MAX 32
#define SHM_MAX_PAGES 1024

typedef struct {
    int used;
    uint64_t namespace_ino;
    int marked_delete;
    int key;
    size_t size;
    pfn_t *pages;
    size_t npages;
    int nattach;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} sysv_shm_t;

STATIC_ASSERT(__builtin_offsetof(sysv_shm_t, namespace_ino) == (sizeof(void *) == 8 ? 8 : 8), sysv_shm_rust_namespace);
STATIC_ASSERT(__builtin_offsetof(sysv_shm_t, marked_delete) == (sizeof(void *) == 8 ? 16 : 16), sysv_shm_rust_delete);
STATIC_ASSERT(__builtin_offsetof(sysv_shm_t, size) == (sizeof(void *) == 8 ? 24 : 24), sysv_shm_rust_size);
STATIC_ASSERT(__builtin_offsetof(sysv_shm_t, pages) == (sizeof(void *) == 8 ? 32 : 28), sysv_shm_rust_pages);
STATIC_ASSERT(sizeof(sysv_shm_t) == (sizeof(void *) == 8 ? 64 : 56), sysv_shm_rust_layout);

/* Reply layout for SHM_INFO, matching musl and glibc `struct shm_info`:
 * int __used_ids, then shm_tot/shm_rss/shm_swp/__swap_attempts/
 * __swap_successes as unsigned long.  A20OS tracks none of these counters,
 * so the reply is all zeros, but the size still has to match: a larger reply
 * overruns the caller's buffer, and the check below is what keeps the two
 * layouts from drifting apart silently.  The field widths above are the
 * target's own, so the expected total is 48 on LP64 (4 + 4 pad + 5*8) and 24
 * on ILP32 (4 + 5*4, no padding needed). */
typedef struct {
    int used_ids;
    unsigned long tot, rss, swp, swap_attempts, swap_successes;
} sysv_shminfo_t;

#ifdef CONFIG_64BIT
STATIC_ASSERT(sizeof(sysv_shminfo_t) == 48, shm_info_matches_libc);
#else
STATIC_ASSERT(sizeof(sysv_shminfo_t) == 24, shm_info_matches_libc);
#endif

static sysv_shm_t g_shm[SYSV_SHM_MAX];
static spinlock_t g_shm_lock = SPINLOCK_INIT;
static void sysv_shm_free_pages(pfn_t *pages, size_t npages);
static pfn_t *sysv_shm_alloc_pages(size_t npages);

int a20_sysv_shm_get_txn(void *, void *, int, size_t, int);
int a20_sysv_shm_control_txn(void *, void *, int, int, void *);
int a20_sysv_shm_ref_txn(void *, void *, int, int);
int a20_sysv_shm_attach_txn(void *, void *, int, int);
int a20_sysv_shm_size_txn(void *, void *, int, size_t *);
int a20_sysv_shm_count_txn(void *, void *);
void a20_sysv_shm_namespace_destroy_txn(void *, void *, uint64_t);

uint64_t a20_sysv_shm_lock(void *ctx) { (void)ctx; return spin_lock_irqsave(&g_shm_lock); }
void a20_sysv_shm_unlock(void *ctx, uint64_t flags) { (void)ctx; spin_unlock_irqrestore(&g_shm_lock, flags); }
uint64_t a20_sysv_shm_namespace(void *ctx) { (void)ctx; return resource_ns_ino(PROCNS_IPC); }
pfn_t *a20_sysv_shm_alloc_pages(void *ctx, size_t npages) { (void)ctx; return sysv_shm_alloc_pages(npages); }
void a20_sysv_shm_free_pages(void *ctx, pfn_t *pages, size_t npages) { (void)ctx; sysv_shm_free_pages(pages, npages); }
int a20_sysv_shm_copy_out(void *ctx, void *dst, const void *src, size_t len) { (void)ctx; return copy_to_user(dst, src, len); }
int a20_sysv_shm_copy_in(void *ctx, void *dst, const void *src, size_t len) { (void)ctx; return copy_from_user(dst, src, len); }
int a20_sysv_shm_pid(void *ctx) { (void)ctx; task_t *t = proc_current(); return t ? t->pid : 0; }
void a20_sysv_shm_creds(uint32_t *uid, uint32_t *gid) {
    task_t *t = proc_current();
    sec_cred_t *sc = task_cred_snapshot(t);
    if (uid) *uid = sc ? (uint32_t)sc->v.euid : (uint32_t)-1;
    if (gid) *gid = sc ? (uint32_t)sc->v.egid : (uint32_t)-1;
}
int a20_sysv_shm_cap(int cap) { return proc_has_cap(proc_current(), cap) ? 1 : 0; }

static void sysv_shm_free_pages(pfn_t *pages, size_t npages)
{
    if (!pages)
        return;
    for (size_t p = 0; p < npages; p++)
        frame_put(pages[p]);
    kfree(pages);
}


static pfn_t *sysv_shm_alloc_pages(size_t npages)
{
    pfn_t *pages = kcalloc(npages, sizeof(pfn_t));
    if (!pages)
        return NULL;

    for (size_t p = 0; p < npages; p++) {
        pfn_t pfn = pfa_alloc_page();
        if (pfn == PFN_NONE) {
            for (size_t j = 0; j < p; j++)
                pfa_free_page(pages[j]);
            kfree(pages);
            return NULL;
        }
        pages[p] = pfn;
        memset(pfn_to_virt(pfn), 0, PAGE_SIZE);
    }
    return pages;
}

static void sysv_shm_unmap_attached_pages(mm_struct_t *mm, uint64_t addr, size_t npages)
{
    for (size_t p = 0; p < npages; p++) {
        paddr_t pa = 0;
        vaddr_t base = 0;
        size_t size = 0;
        if (pt_unmap_leaf(mm, addr + p * PAGE_SIZE, &pa, &base, &size, NULL) == 0 && pa)
            frame_put(phys_to_pfn(pa));
    }
}

static int sysv_shm_range_overlaps(mm_struct_t *mm, uint64_t start, size_t len)
{
    uint64_t end = start + len;
    if (end < start || end > USER_VA_LIMIT)
        return 1;
    for (mm_seg_t *v = mm->mmap; v; v = v->next) {
        if (v->start < end && v->end > start)
            return 1;
        if (v->start >= end)
            break;
    }
    return 0;
}

void sysv_shm_unref_attach(int shmid)
{
    (void)a20_sysv_shm_ref_txn(g_shm, NULL, shmid, -1);
}

int sysv_shm_ref_attach(int shmid)
{
    return a20_sysv_shm_ref_txn(g_shm, NULL, shmid, 1);
}

int sysv_shm_get(int key, size_t size, int shmflg)
{
    task_t *cur = proc_current();
    if (cur && !task_cred_snapshot(cur))
        return -EACCES;
    return a20_sysv_shm_get_txn(g_shm, NULL, key, size, shmflg);
}

int sysv_shm_size(int shmid, size_t *size)
{
    return a20_sysv_shm_size_txn(g_shm, NULL, shmid, size);
}

uint64_t sysv_shm_at(int shmid, uint64_t shmaddr, int shmflg)
{
    int readonly = (shmflg & SHM_RDONLY) != 0;

    task_t *t = proc_current();
    if (!t || !t->mm) return (uint64_t)-EINVAL;

    int attach_rc = a20_sysv_shm_attach_txn(g_shm, NULL, shmid, shmflg);
    if (attach_rc < 0)
        return (uint64_t)(int64_t)attach_rc;
    uint64_t lk = spin_lock_irqsave(&g_shm_lock);
    if (shmid < 0 || shmid >= SYSV_SHM_MAX ||
        (!g_shm[shmid].used || g_shm[shmid].namespace_ino != resource_ns_ino(PROCNS_IPC))) {
        spin_unlock_irqrestore(&g_shm_lock, lk);
        sysv_shm_unref_attach(shmid);
        return (uint64_t)-EINVAL;
    }

    pfn_t *pages = g_shm[shmid].pages;
    size_t npages = g_shm[shmid].npages;
    size_t shm_size = g_shm[shmid].size;
    spin_unlock_irqrestore(&g_shm_lock, lk);

    uint64_t vm_flags = VM_SHARED | VM_READ | VM_SYSV_SHM;
    if (!readonly)
        vm_flags |= VM_WRITE;
    uint64_t flags = mm_vm_flags_to_pte_flags(vm_flags);

    uint64_t addr = shmaddr;
    if (addr == 0)
        addr = mm_find_gap(t->mm, t->mm->mmap_base ? t->mm->mmap_base
                                                   : MMAP_BASE_ADDR, shm_size);
    if (addr == 0) {
        sysv_shm_unref_attach(shmid);
        return (uint64_t)-ENOMEM;
    }
    if ((addr & (PAGE_SIZE - 1)) || sysv_shm_range_overlaps(t->mm, addr, shm_size)) {
        sysv_shm_unref_attach(shmid);
        return (uint64_t)-EINVAL;
    }

    mm_seg_t *vma = mm_seg_new();
    if (!vma) {
        sysv_shm_unref_attach(shmid);
        return (uint64_t)-ENOMEM;
    }

    size_t mapped = 0;
    for (size_t p = 0; p < npages; p++) {
        paddr_t pa = pfn_to_phys(pages[p]);
        if (pt_map(t->mm->pgdir, addr + p * PAGE_SIZE, pa, flags) < 0) {
            sysv_shm_unmap_attached_pages(t->mm, addr, mapped);
            kfree(vma);
            sysv_shm_unref_attach(shmid);
            return (uint64_t)-ENOMEM;
        }
        frame_get(pages[p]);
        mapped++;
    }

    vma->start = addr;
    vma->end = addr + shm_size;
    vma->vm_flags = vm_flags;
    /* SHM_RDONLY is an attach-time grant, not a starting point: mprotect must
     * not be able to promote this mapping back to writable.  A read-write
     * attach may still drop and re-add write/read, but this SysV path has no
     * SHM_EXEC, so execute is outside the grant. */
    vma->max_prot = readonly ? PROT_READ : (PROT_READ | PROT_WRITE);
    vma->pte_flags = flags;
    vma->file = NULL;
    vma->sysv_shmid = shmid;
    uint64_t mm_flags = spin_lock_irqsave(&t->mm->lock);
    mm_insert_vma(t->mm, vma);
    t->mm->total_vm += npages;
    spin_unlock_irqrestore(&t->mm->lock, mm_flags);
    mm_vma_flush_deferred(t->mm);

    return addr;
}

int sysv_shm_detach(const void *shmaddr)
{
    if (!shmaddr) return -EINVAL;
    task_t *t = proc_current();
    if (!t || !t->mm)
        return -EINVAL;

    uint64_t addr = (uint64_t)(uintptr_t)shmaddr;
    mm_seg_t *vma = mm_seg_find(t->mm, addr);
    if (!vma || vma->start != addr || !(vma->vm_flags & VM_SYSV_SHM))
        return -EINVAL;
    size_t len = vma->end - vma->start;
    int shmid = vma->sysv_shmid;
    if (shmid < 0)
        return -EINVAL;

    int r = mm_munmap(t->mm, addr, len);
    return r;
}

int sysv_shm_control(int shmid, int cmd, void *buf)
{
    return a20_sysv_shm_control_txn(g_shm, NULL, shmid, cmd, buf);
}

int sysv_shm_count(void)
{
    return a20_sysv_shm_count_txn(g_shm, NULL);
}

void sysv_shm_namespace_destroy(uint64_t ino)
{
    a20_sysv_shm_namespace_destroy_txn(g_shm, NULL, ino);
}
