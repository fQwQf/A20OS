#define LINUX_SYSCALL_DECLARE_PROTOTYPES
#include "syscall_impl.h"
#include "mm/fault.h"
#include "mm/frame.h"
#include "mm/vm.h"
#include "mm/pt.h"
#include "mm/mm.h"
#include "mm/vmo.h"
#include "fs/devfs.h"
#include "fs/memfd.h"
#include "fs/page_cache.h"

static uint64_t linux_mm_lock(task_t *t)
{
    return spin_lock_irqsave(&t->mm->lock);
}

static void linux_mm_unlock(task_t *t, uint64_t flags)
{
    spin_unlock_irqrestore(&t->mm->lock, flags);
}

int64_t sys_brk(uint64_t addr) {
    return (int64_t)proc_brk(addr);
}

static int64_t linux_mmap_validate_file(uint64_t addr, size_t len, int prot,
                                        int *flags_io, int fd, int64_t off,
                                        int *gfd_out, int *handled_out)
{
    *handled_out = 0;
    if (fd < 0) return -EBADF;
    int64_t r = fdtable_get_current(fd);
    if (r < 0) return -EBADF;
    int gfd = (int)r;

    vfile_t *vf = vfs_get_file_ref(gfd);
    if (!vf) return -EBADF;
    int64_t rc = 0;
    if (vf->flags & O_PATH) {
        rc = -EBADF;
    } else if (devfs_is_zero_vfile(vf)) {
        *flags_io |= MAP_ANONYMOUS;
        *gfd_out = -1;
    } else {
        int acc = vf->flags & 3;
        if (acc == 1 || ((*flags_io & MAP_SHARED) && (prot & PROT_WRITE) && acc == 0)) {
            rc = -EBADF;
        } else if ((*flags_io & MAP_SHARED) && (prot & PROT_WRITE) &&
                   (vfile_get_seals(vf) & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) {
            rc = -EPERM;
        } else if (!memfd_secret_may_access(vf, proc_current())) {
            rc = -EACCES;
        } else if (vf->ops && vf->ops->mmap) {
            *handled_out = 1;
            rc = off < 0 ? -EINVAL
                         : vf->ops->mmap(vf, addr, len, prot, *flags_io, (uint64_t)off);
        } else if (!vf->vnode || vf->vnode->type == VFS_FT_SPECIAL ||
                   (vf->vnode->mode & S_IFMT) == S_IFIFO) {
            rc = -ENODEV;
        } else {
            *gfd_out = gfd;
        }
    }
    vfs_put_file_ref(gfd, vf);
    return rc;
}

static void linux_mmap_post_populate(int64_t res, size_t len, int flags, int gfd, int64_t off)
{
#ifdef CONFIG_NOMMU
    if (!(flags & MAP_ANONYMOUS) && gfd >= 0) {
        int r = vfs_pread(gfd, (char *)(uintptr_t)res, len, off);
        if (r >= 0 && (size_t)r < len)
            memset((void *)(uintptr_t)(res + r), 0, len - r);
        else if (r < 0)
            memset((void *)(uintptr_t)res, 0, len);
    } else {
        memset((void *)(uintptr_t)res, 0, len);
    }
#else
    (void)flags; (void)gfd; (void)off;
    task_t *t = proc_current();
    if (!t || !t->mm ||
        !(__atomic_load_n(&t->mm->def_flags, __ATOMIC_RELAXED) & VM_LOCKED))
        return;
    uint64_t mm_flags = linux_mm_lock(t);
    mm_seg_t *vma = mm_seg_find(t->mm, res);
    int populate_locked = vma && (vma->vm_flags & VM_LOCKED);
    linux_mm_unlock(t, mm_flags);
    if (!populate_locked)
        return;
    uint64_t end = ROUND_UP((uint64_t)res + len, PAGE_SIZE);
    for (uint64_t va = (uint64_t)res; va < end; va += PAGE_SIZE) {
        pte_t *pte = pt_lookup_leaf(t->mm->pgdir, va, NULL, NULL, NULL);
        if (!pte || !(*pte & PTE_V))
            handle_demand_fault(t, va);
    }
#endif
}

int64_t sys_mmap(uint64_t addr, size_t len, int prot, int flags, int fd, int64_t off) {
    const int sharing_mask = 0x0f;
    const int shared_validate = 0x03;
    int sharing = flags & sharing_mask;
    if (!(flags & MAP_ANONYMOUS) && (int64_t)(long)off != off) return -EOVERFLOW;
    if (len == 0) return -EINVAL;
    if (sharing == shared_validate) {
        if (flags & MAP_ANONYMOUS) return -EINVAL;
        const int supported = sharing_mask | MAP_FIXED | MAP_FIXED_NOREPLACE |
                              MAP_32BIT | MAP_POPULATE | MAP_STACK | MAP_HUGETLB;
        if (flags & ~supported) return -EOPNOTSUPP;
        flags = (flags & ~sharing_mask) | MAP_SHARED;
    } else if (sharing != MAP_SHARED && sharing != MAP_PRIVATE) {
        return -EINVAL;
    }

    int gfd = fd;
    if (!(flags & MAP_ANONYMOUS)) {
        int handled = 0;
        int64_t vr = linux_mmap_validate_file(addr, len, prot, &flags, fd, off,
                                              &gfd, &handled);
        if (handled || vr < 0)
            return vr;
    }

    vaddr_t mapped = proc_mmap(addr, len, prot, flags, gfd, off);
    int64_t res = mm_addr_is_error(mapped) ? mm_addr_error(mapped)
                                           : (int64_t)mapped;
    if (res >= 0)
        linux_mmap_post_populate(res, len, flags, gfd, off);
    return res;
}

int64_t sys_munmap(uint64_t addr, size_t len) {
    return proc_munmap(addr, len);
}

int64_t sys_mprotect(uint64_t addr, size_t len, int prot) {
    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;
    /* The public MM wrapper owns mm->lock and the deferred TLB flush. */
    int64_t r = mm_mprotect(t->mm, addr, len, prot);
    if (r < 0)
        ktrace_mm("[MM] mprotect fail pid=%d comm=%s addr=%lx len=%lu "
                  "prot=%d ret=%ld\n", t->pid, t->name,
                  (unsigned long)addr, (unsigned long)len, prot, (long)r);
    return r;
}

int64_t sys_msync(uint64_t addr, size_t len, int flags) {
    const int MS_ASYNC = 1;
    const int MS_INVALIDATE = 2;
    const int MS_SYNC = 4;
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) return -EINVAL;
    if ((flags & MS_ASYNC) && (flags & MS_SYNC)) return -EINVAL;
    if (len == 0) return 0;
    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;
    uint64_t end = ROUND_UP(addr + len, PAGE_SIZE);
    if (end < addr) return -EINVAL;

    uint64_t mm_flags = spin_lock_irqsave(&t->mm->lock);
    uint64_t cursor = addr;
    while (cursor < end) {
        mm_seg_t *vma = mm_seg_find(t->mm, cursor);
        if (!vma || cursor >= vma->end) {
            linux_mm_unlock(t, mm_flags);
            return -ENOMEM;
        }
        vnode_t *vn = NULL;
        if ((vma->vm_flags & (VM_FILE | VM_SHARED)) == (VM_FILE | VM_SHARED) &&
            vma->file_vnode) {
            vn = vma->file_vnode;
            vnode_get(vn);
        }
        uint64_t vma_end = vma->end < end ? vma->end : end;
        cursor = vma_end;
        spin_unlock_irqrestore(&t->mm->lock, mm_flags);

        if (vn) {
            mm_sync_shared_dirty_for_vnode(vn);
            if (flags & (MS_SYNC | MS_ASYNC))
                page_cache_writeback_vnode(vn, NULL, NULL);
            vnode_put(vn);
        }

        mm_flags = spin_lock_irqsave(&t->mm->lock);
    }
    spin_unlock_irqrestore(&t->mm->lock, mm_flags);
    return 0;
}

#ifndef CONFIG_NOMMU
static int linux_madvise_hold_leaf(mm_struct_t *mm, mm_seg_t *vma, uint64_t va,
                                   pte_t pte_val, page_cache_page_t **pcp_out)
{
    *pcp_out = NULL;
    int shared_file = vma && (vma->vm_flags & (VM_FILE | VM_SHARED)) == (VM_FILE | VM_SHARED) &&
                      vma->file_vnode;
    if (shared_file) {
        uint64_t idx = (vma->backing_offset + (va - vma->start)) / PAGE_SIZE;
        page_cache_page_t *pcp = page_cache_get(vma->file_vnode, idx, 0);
        if (!pcp || mm_tlb_hold_page(mm, pcp) < 0) {
            if (pcp) page_cache_put(pcp);
            return -ENOMEM;
        }
        *pcp_out = pcp;
        return 0;
    }
    if (vma && (vma->vm_flags & VM_FILE) && vma->file_vnode &&
        !(vma->vm_flags & (VM_PFNMAP | VM_VMO))) {
        uint64_t idx = (vma->backing_offset + (va - vma->start)) / PAGE_SIZE;
        pfn_t leaf_pfn = phys_to_pfn(arch_pte_addr(pte_val));
        page_cache_page_t *pcp = pfn_valid(leaf_pfn)
                                     ? page_cache_get(vma->file_vnode, idx, 0) : NULL;
        if (pcp && page_cache_pfn(pcp) != leaf_pfn) {
            page_cache_put(pcp);
            pcp = NULL;
        }
        if (pcp) {
            if (mm_tlb_hold_page(mm, pcp) < 0) {
                page_cache_put(pcp);
                return -ENOMEM;
            }
            *pcp_out = pcp;
            return 0;
        }
        return mm_tlb_hold_frame(mm, leaf_pfn) < 0 ? -ENOMEM : 0;
    }
    if (!vma || !(vma->vm_flags & (VM_PFNMAP | VM_VMO))) {
        pfn_t pfn = phys_to_pfn(arch_pte_addr(pte_val));
        if (!pfn_valid(pfn) || mm_tlb_hold_frame(mm, pfn) < 0)
            return -ENOMEM;
    }
    return 0;
}

static int64_t linux_madvise_release_locked(mm_struct_t *mm, uint64_t start,
                                            uint64_t end)
{
    if (mm_mseal_range_is_sealed_locked(mm, start, end - start))
        return -EPERM;
    for (uint64_t va = start; va < end; ) {
        int level = 0;
        vaddr_t base = 0;
        size_t size = 0;
        pte_t *pte = pt_lookup_leaf(mm->pgdir, va, &level, &base, &size);
        if (!pte || !(*pte & PTE_V)) {
            va += PAGE_SIZE;
            continue;
        }
        if (level > 0 && (base < start || base + size > end)) {
            if (mm_demote_huge_page(mm, va) < 0)
                return -ENOMEM;
            continue;
        }
        mm_seg_t *vma = mm_seg_find(mm, va);
        page_cache_page_t *held_pcp = NULL;
        int hr = linux_madvise_hold_leaf(mm, vma, va, *pte, &held_pcp);
        if (hr < 0)
            return hr;
        paddr_t pa = 0;
        if (pt_unmap_leaf(mm, va, &pa, &base, &size, NULL) == 0) {
            mm_tlb_note_change(mm, base, size);
            if (pa) {
                if (held_pcp) {
                    page_cache_put(held_pcp);
                    page_cache_put(held_pcp);
                } else if (!vma || !(vma->vm_flags & (VM_PFNMAP | VM_VMO))) {
                    frame_put(phys_to_pfn(pa));
                }
                mm_rss_sub_clamped(mm, size / PAGE_SIZE);
            }
            va = base + size;
        } else {
            if (held_pcp)
                page_cache_put(held_pcp);
            va += PAGE_SIZE;
        }
    }
    return 0;
}
#endif

static int64_t linux_madvise_populate(task_t *t, mm_struct_t *mm,
                                      uint64_t start, uint64_t end, int advice)
{
    if (!t || t->mm != mm)
        return -EINVAL;
    enum mm_fault_access access = (advice == MADV_POPULATE_WRITE)
                                      ? MM_FAULT_ACCESS_WRITE
                                      : MM_FAULT_ACCESS_READ;
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        if (handle_demand_fault_access(t, va, access) < 0)
            return -ENOMEM;
#ifndef CONFIG_NOMMU
        if (advice != MADV_POPULATE_WRITE)
            continue;
        uint64_t flags2 = spin_lock_irqsave(&mm->lock);
        pte_t *pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
        int writable = pte && (*pte & PTE_V) && (*pte & PTE_W);
        int need_cow = pte && (*pte & PTE_V) && !(*pte & PTE_W) && (*pte & PTE_COW);
        spin_unlock_irqrestore(&mm->lock, flags2);
        if (!writable && need_cow) {
            if (handle_demand_fault_access(t, va, MM_FAULT_ACCESS_WRITE) < 0)
                return -ENOMEM;
            flags2 = spin_lock_irqsave(&mm->lock);
            pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
            writable = pte && (*pte & PTE_V) && (*pte & PTE_W);
            spin_unlock_irqrestore(&mm->lock, flags2);
        }
        if (!writable)
            return -EFAULT;
#endif
    }
    return 0;
}

static int linux_madvise_is_noop(int advice)
{
    switch (advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_MERGEABLE:
    case MADV_UNMERGEABLE:
    case MADV_DONTDUMP:
    case MADV_DODUMP:
    case MADV_POPULATE_READ:
        return 1;
    default:
        return 0;
    }
}

static int64_t linux_madvise_apply_locked(task_t *t, mm_struct_t *mm,
                                          uint64_t start, uint64_t end,
                                          int advice)
{
    if (linux_madvise_is_noop(advice))
        return 0;
    switch (advice) {
    case MADV_COLD:
        for (mm_seg_t *vma = mm_seg_find(mm, start); vma && vma->start < end; vma = vma->next) {
            if (vma->vm_flags & (VM_LOCKED | VM_PFNMAP))
                return -EINVAL;
        }
        return 0;
#ifndef CONFIG_NOMMU
    case MADV_DONTNEED:
    case MADV_FREE:
    case MADV_REMOVE:
        return linux_madvise_release_locked(mm, start, end);
#endif
    case MADV_HUGEPAGE:
        if (!t || !t->policy.thp_disabled) {
            for (mm_seg_t *vma = mm_seg_find(mm, start); vma && vma->start < end; vma = vma->next) {
                vma->vm_flags = (vma->vm_flags | VM_HUGEPAGE) & ~VM_NOHUGEPAGE;
            }
        }
        return 0;
    case MADV_NOHUGEPAGE:
        for (mm_seg_t *vma = mm_seg_find(mm, start); vma && vma->start < end; vma = vma->next) {
            vma->vm_flags = (vma->vm_flags | VM_NOHUGEPAGE) & ~VM_HUGEPAGE;
        }
        return 0;
    case MADV_POPULATE_WRITE:
        for (mm_seg_t *vma = mm_seg_find(mm, start); vma && vma->start < end; vma = vma->next) {
            if (!(vma->vm_flags & VM_WRITE))
                return -EINVAL;
        }
        return 0;
    default:
        return -EINVAL;
    }
}

int64_t linux_madvise_mm(task_t *t, mm_struct_t *mm, uint64_t addr, size_t len,
                         int advice) {
    if (!mm || (addr & (PAGE_SIZE - 1))) return -EINVAL;
    if (len == 0) return 0;
    uint64_t ulen = (uint64_t)len;
    if (ulen > UINT64_MAX - (PAGE_SIZE - 1)) return -EINVAL;
    uint64_t rlen = ROUND_UP(ulen, PAGE_SIZE);
    if (rlen > UINT64_MAX - addr) return -EINVAL;
    uint64_t start = addr, end = start + rlen;
    if (end <= start) return -EINVAL;
    if (advice == MADV_PAGEOUT)
        return mm_madvise_pageout_task(t, mm, addr, len);
    if (start >= USER_VA_LIMIT || end > USER_VA_LIMIT)
        return -ENOMEM;
    if (advice == MADV_DONTFORK || advice == MADV_DOFORK ||
        advice == MADV_WIPEONFORK || advice == MADV_KEEPONFORK)
        return mm_madvise(mm, addr, len, advice);

    mm_tlb_invalidate_begin(mm);
    uint64_t mm_flags = spin_lock_irqsave(&mm->lock);
    uint64_t covered = start;
    for (mm_seg_t *seg = mm_seg_find(mm, start);
         covered < end && seg && seg->start <= covered && covered < seg->end;
         seg = seg->next)
        covered = seg->end;
    int64_t ret = (covered < end)
                      ? -ENOMEM
                      : linux_madvise_apply_locked(t, mm, start, end, advice);
    spin_unlock_irqrestore(&mm->lock, mm_flags);
    mm_tlb_invalidate_finish(mm);
    if (ret == 0 && (advice == MADV_POPULATE_READ || advice == MADV_POPULATE_WRITE))
        return linux_madvise_populate(t, mm, start, end, advice);
    return ret;
}

int64_t sys_madvise(uint64_t addr, size_t len, int advice) {
    task_t *t = proc_current();
    if (!t) return -EINVAL;
    mm_struct_t *mm = proc_task_get_mm(t);
    if (!mm) return -EINVAL;
    int64_t r = linux_madvise_mm(t, mm, addr, len, advice);
    mm_destroy(mm);
    return r;
}

int64_t sys_mremap(uint64_t old_addr, size_t old_size, size_t new_size, int flags, uint64_t new_addr) {
    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;
    vaddr_t out = 0;
    /* The public MM wrapper owns mm->lock and the deferred TLB flush. */
    int r = mm_mremap(t->mm, old_addr, old_size, new_size, flags, new_addr, &out);
    return r < 0 ? r : (int64_t)out;
}

int64_t sys_shm_open(const char *name, int oflag, int mode) {
    (void)mode;
    /* shm_open oflags use O_CLOEXEC; sys_memfd_create takes MFD_* flags. */
    return sys_memfd_create(name, (oflag & O_CLOEXEC) ? MFD_CLOEXEC : 0);
}

int64_t sys_mlock(uint64_t addr, size_t len) {
    if (len == 0) return 0;
    uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t end = ROUND_UP(addr + len, PAGE_SIZE);
    if (end < start) return -EINVAL;

    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;

    uint64_t mm_flags = linux_mm_lock(t);
    int64_t ret = 0;
    for (uint64_t va = start; va < end; ) {
        mm_seg_t *seg = mm_seg_find(t->mm, va);
        if (!seg || va >= seg->end) {
            ret = -ENOMEM;
            goto out;
        }
        va = seg->end;
    }

    int r = mm_split_vma_at(t->mm, start);
    if (r < 0) {
        ret = r;
        goto out;
    }
    r = mm_split_vma_at(t->mm, end);
    if (r < 0) {
        ret = r;
        goto out;
    }

    size_t new_locked = 0;
    for (mm_seg_t *vma = mm_seg_find(t->mm, start); vma && vma->start < end; vma = vma->next) {
        if (!(vma->vm_flags & VM_LOCKED)) {
            new_locked += (vma->end - vma->start);
        }
    }

    if (t->mm->locked_vm + new_locked > t->limits.memlock && !proc_has_cap(t, CAP_SYS_ADMIN)) {
        ret = -ENOMEM;
        goto out;
    }

    for (mm_seg_t *vma = mm_seg_find(t->mm, start); vma && vma->start < end; vma = vma->next) {
        if (!(vma->vm_flags & VM_LOCKED)) {
            vma->vm_flags |= VM_LOCKED;
            t->mm->locked_vm += (vma->end - vma->start);
        }
    }

    linux_mm_unlock(t, mm_flags);
#ifndef CONFIG_NOMMU
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        pte_t *pte = pt_lookup_leaf(t->mm->pgdir, va, NULL, NULL, NULL);
        if (!pte || !(*pte & PTE_V)) {
            handle_demand_fault(t, va);
        }
    }
#endif
    return ret;

out:
    linux_mm_unlock(t, mm_flags);
    return ret;
}

int64_t sys_munlock(uint64_t addr, size_t len) {
    if (len == 0) return 0;
    uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t end = ROUND_UP(addr + len, PAGE_SIZE);
    if (end < start) return -EINVAL;

    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;

    uint64_t mm_flags = linux_mm_lock(t);
    int64_t ret = 0;
    for (uint64_t va = start; va < end; ) {
        mm_seg_t *seg = mm_seg_find(t->mm, va);
        if (!seg || va >= seg->end) {
            ret = -ENOMEM;
            goto out;
        }
        va = seg->end;
    }

    int r = mm_split_vma_at(t->mm, start);
    if (r < 0) {
        ret = r;
        goto out;
    }
    r = mm_split_vma_at(t->mm, end);
    if (r < 0) {
        ret = r;
        goto out;
    }

    for (mm_seg_t *vma = mm_seg_find(t->mm, start); vma && vma->start < end; vma = vma->next) {
        if (vma->vm_flags & VM_LOCKED) {
            vma->vm_flags &= ~VM_LOCKED;
            size_t vma_sz = vma->end - vma->start;
            t->mm->locked_vm = (t->mm->locked_vm >= vma_sz) ? t->mm->locked_vm - vma_sz : 0;
        }
    }

out:
    linux_mm_unlock(t, mm_flags);
    return ret;
}

int64_t sys_mlockall(int flags) {
    if (flags == 0 || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) != 0) {
        return -EINVAL;
    }
    if ((flags & MCL_ONFAULT) && !(flags & (MCL_CURRENT | MCL_FUTURE))) {
        return -EINVAL;
    }

    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;

    uint64_t mm_flags = linux_mm_lock(t);
    int64_t ret = 0;
    if (flags & MCL_FUTURE) {
        t->mm->def_flags |= VM_LOCKED;
    }

    if (flags & MCL_CURRENT) {
        for (mm_seg_t *vma = t->mm->mmap; vma; vma = vma->next) {
            if (!(vma->vm_flags & VM_LOCKED)) {
                size_t vma_sz = vma->end - vma->start;
                if (t->mm->locked_vm + vma_sz > t->limits.memlock && !proc_has_cap(t, CAP_SYS_ADMIN)) {
                    ret = -ENOMEM;
                    goto out;
                }
                vma->vm_flags |= VM_LOCKED;
                t->mm->locked_vm += vma_sz;
            }
            if (!(flags & MCL_ONFAULT)) {
                for (uint64_t va = vma->start; va < vma->end; va += PAGE_SIZE) {
                    (void)va;
                }
            }
        }
    }

out:
    linux_mm_unlock(t, mm_flags);
#ifndef CONFIG_NOMMU
    if (ret == 0 && (flags & MCL_CURRENT) && !(flags & MCL_ONFAULT)) {
        for (mm_seg_t *vma = t->mm->mmap; vma; vma = vma->next) {
            for (uint64_t va = vma->start; va < vma->end; va += PAGE_SIZE) {
                pte_t *pte = pt_lookup_leaf(t->mm->pgdir, va, NULL, NULL, NULL);
                if (!pte || !(*pte & PTE_V))
                    handle_demand_fault(t, va);
            }
        }
    }
#endif
    return ret;
}

int64_t sys_munlockall(void) {
    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;

    uint64_t mm_flags = linux_mm_lock(t);
    t->mm->def_flags &= ~VM_LOCKED;
    for (mm_seg_t *vma = t->mm->mmap; vma; vma = vma->next) {
        vma->vm_flags &= ~VM_LOCKED;
    }
    t->mm->locked_vm = 0;
    linux_mm_unlock(t, mm_flags);
    return 0;
}

static unsigned char linux_mincore_page_resident(mm_struct_t *mm, uint64_t va)
{
#ifdef CONFIG_NOMMU
    (void)mm; (void)va;
    return 1;
#else
    pte_t *pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
    if (pte && (*pte & PTE_V))
        return 1;
    mm_seg_t *seg = mm_seg_find(mm, va);
    if (!seg)
        return 0;
    if (seg->vmo && seg->vmo->type == VMO_SHARED_ANON && (seg->vm_flags & VM_VMO)) {
        uint64_t index = (seg->backing_offset + va - seg->start) / PAGE_SIZE;
        return (index < seg->vmo->page_count &&
                vmo_peek_page(seg->vmo, (uint32_t)index) != PFN_NONE) ? 1 : 0;
    }
    if ((seg->vm_flags & VM_FILE) && !(seg->vm_flags & (VM_VMO | VM_PFNMAP)) &&
        seg->file_vnode) {
        uint64_t index = (seg->backing_offset + (va - seg->start)) / PAGE_SIZE;
        page_cache_page_t *page = page_cache_get(seg->file_vnode, index, 0);
        if (page) {
            unsigned char val = page_cache_is_uptodate(page) != 0;
            page_cache_put(page);
            return val;
        }
    }
    return 0;
#endif
}

int64_t sys_mincore(uint64_t addr, size_t length, unsigned char *vec) {
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (length == 0) return 0;
    if (!vec) return -EFAULT;

    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;

    uint64_t start = addr;
    uint64_t end_aligned = ROUND_UP(addr + length, PAGE_SIZE);
    if (end_aligned < start) return -EINVAL;

    size_t pages = (end_aligned - start) / PAGE_SIZE;
    unsigned char *snapshot = proc_scratch_buffer(pages ? pages : 1);
    if (!snapshot)
        return -ENOMEM;

    uint64_t mm_flags = linux_mm_lock(t);
    for (size_t i = 0; i < pages; i++) {
        uint64_t va = start + i * PAGE_SIZE;
        mm_seg_t *seg = mm_seg_find(t->mm, va);
        if (!seg || va >= seg->end) {
            linux_mm_unlock(t, mm_flags);
            return -ENOMEM;
        }
    }
    for (size_t i = 0; i < pages; i++)
        snapshot[i] = linux_mincore_page_resident(t->mm, start + i * PAGE_SIZE);
    linux_mm_unlock(t, mm_flags);
    return copy_to_user(vec, snapshot, pages) < 0 ? -EFAULT : 0;
}
