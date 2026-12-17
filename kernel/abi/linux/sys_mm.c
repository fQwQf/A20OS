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

int64_t sys_mmap(uint64_t addr, size_t len, int prot, int flags, int fd, int64_t off) {
    const int sharing_mask = 0x0f;
    const int shared_validate = 0x03;
    int sharing = flags & sharing_mask;
    if (!(flags & MAP_ANONYMOUS) && (int64_t)(long)off != off) return -EOVERFLOW;
    if (len == 0) return -EINVAL;
    if (sharing == shared_validate) {
        if (flags & MAP_ANONYMOUS)
            return -EINVAL;
        /* A validated request must never mistake a regular file mapping
         * for MAP_SYNC persistent memory. */
        const int supported = sharing_mask | MAP_FIXED | MAP_FIXED_NOREPLACE |
                              MAP_32BIT | MAP_POPULATE | MAP_STACK |
                              MAP_HUGETLB;
        if (flags & ~supported)
            return -EOPNOTSUPP;
        flags = (flags & ~sharing_mask) | MAP_SHARED;
    } else if (sharing != MAP_SHARED && sharing != MAP_PRIVATE) {
        return -EINVAL;
    }

    int gfd = fd;
    if (!(flags & MAP_ANONYMOUS)) {
        if (fd < 0) return -EBADF;
        int64_t r = fdtable_get_current(fd);
        if (r < 0) return -EBADF;
        gfd = (int)r;

        vfile_t *vf = vfs_get_file_ref(gfd);
        if (!vf) return -EBADF;
        if (vf->flags & O_PATH) {
            vfs_put_file_ref(gfd, vf);
            return -EBADF;
        }

        if (devfs_is_zero_vfile(vf)) {
            flags |= MAP_ANONYMOUS;
            vfs_put_file_ref(gfd, vf);
            gfd = -1;
        } else {
            int acc = vf->flags & 3;
            if (acc == 1) { // O_WRONLY
                vfs_put_file_ref(gfd, vf);
                return -EBADF;
            }

            if ((flags & MAP_SHARED) && (prot & PROT_WRITE)) {
                if (acc == 0) { // O_RDONLY
                    vfs_put_file_ref(gfd, vf);
                    return -EBADF;
                }
                if (vfile_get_seals(vf) & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
                    vfs_put_file_ref(gfd, vf);
                    return -EPERM;
                }
            }

            if (!memfd_secret_may_access(vf, proc_current())) {
                vfs_put_file_ref(gfd, vf);
                return -EACCES;
            }

            if (vf->ops && vf->ops->mmap) {
                if (off < 0) { vfs_put_file_ref(gfd, vf); return -EINVAL; }
                int64_t ret = vf->ops->mmap(vf, addr, len, prot, flags,
                                             (uint64_t)off);
                vfs_put_file_ref(gfd, vf);
                return ret;
            }
            /* Anonymous descriptor types without an mmap implementation
             * (eventfd, epoll, the current partial io_uring backend, ...)
             * must reject mmap at the syscall boundary.  Creating a
             * VM_FILE VMA with no vnode used to report success and then
             * fault forever on first access.  In particular, liburing took
             * that false success as a usable shared ring, which could trap
             * QEMU in its SIGSEGV/TCG signal path instead of falling back to
             * the poll backend.  Linux reports ENODEV for such fds. */
            if (!vf->vnode || vf->vnode->type == VFS_FT_SPECIAL ||
                (vf->vnode->mode & S_IFMT) == S_IFIFO) {
                vfs_put_file_ref(gfd, vf);
                return -ENODEV;
            }
            vfs_put_file_ref(gfd, vf);
        }
    }

    vaddr_t mapped = proc_mmap(addr, len, prot, flags, gfd, off);
    int64_t res = mm_addr_is_error(mapped) ? mm_addr_error(mapped)
                                           : (int64_t)mapped;
    if (res >= 0) {
#ifdef CONFIG_NOMMU
        if (!(flags & MAP_ANONYMOUS) && gfd >= 0) {
            int r = vfs_pread(gfd, (char *)(uintptr_t)res, len, off);
            if (r >= 0 && (size_t)r < len) {
                memset((void *)(uintptr_t)(res + r), 0, len - r);
            } else if (r < 0) {
                memset((void *)(uintptr_t)res, 0, len); // Fallback
            }
        } else {
            memset((void *)(uintptr_t)res, 0, len);
        }
#else
        task_t *t = proc_current();
        if (t && t->mm &&
            (__atomic_load_n(&t->mm->def_flags, __ATOMIC_RELAXED) & VM_LOCKED)) {
            int populate_locked = 0;
            uint64_t mm_flags = linux_mm_lock(t);
            mm_seg_t *vma = mm_seg_find(t->mm, res);
            if (vma && (vma->vm_flags & VM_LOCKED))
                populate_locked = 1;
            linux_mm_unlock(t, mm_flags);
            if (populate_locked) {
                uint64_t start = res;
                uint64_t end = ROUND_UP(start + len, PAGE_SIZE);
                for (uint64_t va = start; va < end; va += PAGE_SIZE) {
                    pte_t *pte = pt_lookup_leaf(t->mm->pgdir, va, NULL, NULL, NULL);
                    if (!pte || !(*pte & PTE_V)) {
                        handle_demand_fault(t, va);
                    }
                }
            }
        }
#endif
    }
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

int64_t linux_madvise_mm(task_t *t, mm_struct_t *mm, uint64_t addr, size_t len,
                         int advice) {
    if (!mm) return -EINVAL;
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (len == 0) return 0;
    uint64_t ulen = (uint64_t)len;
    if (ulen > UINT64_MAX - (PAGE_SIZE - 1)) return -EINVAL;
    uint64_t rlen = ROUND_UP(ulen, PAGE_SIZE);
    uint64_t start = addr;
    if (rlen > UINT64_MAX - start) return -EINVAL;
    uint64_t end = start + rlen;
    if (end <= start) return -EINVAL;
    if (advice == MADV_PAGEOUT)
        return mm_madvise_pageout_task(t, mm, addr, len);
    if (start >= USER_VA_LIMIT || end > USER_VA_LIMIT)
        return -ENOMEM;
    /* Fork policy applies to the requested pages, not every page in each
     * overlapping VMA. The shared transaction validates coverage and splits
     * both boundaries before changing flags; mmap may have merged this range
     * with unrelated allocator storage that must survive fork. */
    if (advice == MADV_DONTFORK ||
        advice == MADV_DOFORK || advice == MADV_WIPEONFORK ||
        advice == MADV_KEEPONFORK)
        return mm_madvise(mm, addr, len, advice);

    mm_tlb_invalidate_begin(mm);
    uint64_t mm_flags = spin_lock_irqsave(&mm->lock);
    /* Validate whole mapped intervals before changing any page. A hole
     * between adjacent intervals must still fail the entire request. */
    uint64_t covered = start;
    for (mm_seg_t *seg = mm_seg_find(mm, start);
         covered < end && seg && seg->start <= covered && covered < seg->end;
         seg = seg->next)
        covered = seg->end;
    if (covered < end) {
        spin_unlock_irqrestore(&mm->lock, mm_flags);
        mm_tlb_invalidate_finish(mm);
        return -ENOMEM;
    }

    int64_t ret = 0;
    switch (advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
        break;
    case MADV_COLD:
        /* These are reclaim hints, not permission to discard live data.
         * Keep the pages resident until reclaim can preserve their contents;
         * Linux also permits ignoring these hints.  In particular an anonymous
         * page must not turn into a fresh zero page on its next fault. */
        for (mm_seg_t *vma = mm_seg_find(mm, start);
             vma && vma->start < end; vma = vma->next) {
            if (vma->vm_flags & (VM_LOCKED | VM_PFNMAP)) {
                ret = -EINVAL;
                break;
            }
        }
        break;
#ifndef CONFIG_NOMMU
    case MADV_DONTNEED:
    case MADV_FREE:
    case MADV_REMOVE:
        /* mseal(2): the page-releasing advices are refused on sealed ranges.
         * MADV_COLD and MADV_PAGEOUT are hints and are allowed by Linux even
         * on sealed ranges; the releasing advices are not. */
        if (advice == MADV_DONTNEED || advice == MADV_FREE ||
            advice == MADV_REMOVE) {
            if (mm_mseal_range_is_sealed_locked(mm, start, end - start)) {
                ret = -EPERM;
                goto out;
            }
        }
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
                if (mm_demote_huge_page(mm, va) < 0) {
                    ret = -ENOMEM;
                    goto out;
                }
                continue;
            }
            mm_seg_t *vma = mm_seg_find(mm, va);
            int shared_file = vma &&
                (vma->vm_flags & (VM_FILE | VM_SHARED)) == (VM_FILE | VM_SHARED) &&
                vma->file_vnode;
            page_cache_page_t *held_pcp = NULL;
            if (*pte & PTE_V) {
                if (shared_file) {
                    uint64_t idx = vma->backing_offset + (va - vma->start);
                    idx /= PAGE_SIZE;
                    held_pcp = page_cache_get(vma->file_vnode, idx, 0);
                    if (!held_pcp ||
                        mm_tlb_hold_page(mm, held_pcp) < 0) {
                        if (held_pcp)
                            page_cache_put(held_pcp);
                        ret = -ENOMEM;
                        goto out;
                    }
                } else if (vma && (vma->vm_flags & VM_FILE) && vma->file_vnode &&
                           !(vma->vm_flags & (VM_PFNMAP | VM_VMO))) {
                    /* Private file mappings can hold either the canonical
                     * page-cache frame (still owned by a cache reference) or a
                     * private COW frame (owned by a frame_put reference). Match
                     * the mapped PFN against the cache page so teardown drops
                     * the matching reference class without leaking or freeing a
                     * live cache frame. */
                    uint64_t idx = vma->backing_offset + (va - vma->start);
                    pfn_t leaf_pfn = phys_to_pfn(arch_pte_addr(*pte));
                    if (pfn_valid(leaf_pfn)) {
                        held_pcp = page_cache_get(vma->file_vnode,
                                                  idx / PAGE_SIZE, 0);
                        if (held_pcp && page_cache_pfn(held_pcp) != leaf_pfn) {
                            page_cache_put(held_pcp);
                            held_pcp = NULL;
                        }
                    }
                    if (held_pcp) {
                        if (mm_tlb_hold_page(mm, held_pcp) < 0) {
                            page_cache_put(held_pcp);
                            ret = -ENOMEM;
                            goto out;
                        }
                    } else if (mm_tlb_hold_frame(mm, leaf_pfn) < 0) {
                        ret = -ENOMEM;
                        goto out;
                    }
                } else if (!(vma->vm_flags & (VM_PFNMAP | VM_VMO))) {
                    pfn_t pfn = phys_to_pfn(arch_pte_addr(*pte));
                    if (!pfn_valid(pfn) ||
                        mm_tlb_hold_frame(mm, pfn) < 0) {
                        ret = -ENOMEM;
                        goto out;
                    }
                }
            }
            paddr_t pa = 0;
            if (pt_unmap_leaf(mm, va, &pa, &base, &size, NULL) == 0) {
                mm_tlb_note_change(mm, base, size);
                if (pa) {
                    if (held_pcp) {
                        page_cache_put(held_pcp);
                        page_cache_put(held_pcp);
                    } else if (!(vma->vm_flags & (VM_PFNMAP | VM_VMO))) {
                        frame_put(phys_to_pfn(pa));
                    }
                    size_t pages = size / PAGE_SIZE;
                    mm_rss_sub_clamped(mm, pages);
                }
                va = base + size;
            } else {
                if (held_pcp)
                    page_cache_put(held_pcp);
                va += PAGE_SIZE;
            }
        }
        break;
#endif
    case MADV_MERGEABLE:
    case MADV_UNMERGEABLE:
    case MADV_DONTDUMP:
    case MADV_DODUMP:
        break;
    case MADV_HUGEPAGE: {
        if (t && t->policy.thp_disabled) break;
        for (mm_seg_t *vma = mm_seg_find(mm, start); vma && vma->start < end; vma = vma->next) {
            vma->vm_flags |= VM_HUGEPAGE;
            vma->vm_flags &= ~VM_NOHUGEPAGE;
        }
        break;
    }
    case MADV_NOHUGEPAGE:
        for (mm_seg_t *vma = mm_seg_find(mm, start); vma && vma->start < end; vma = vma->next) {
            vma->vm_flags |= VM_NOHUGEPAGE;
            vma->vm_flags &= ~VM_HUGEPAGE;
        }
        break;
    case MADV_POPULATE_READ:
        break;
    case MADV_POPULATE_WRITE:
        for (mm_seg_t *vma = mm_seg_find(mm, start);
             vma && vma->start < end; vma = vma->next) {
            if (!(vma->vm_flags & VM_WRITE)) {
                ret = -EINVAL;
                break;
            }
        }
        break;
    default:
        ret = -EINVAL;
        break;
    }
#ifndef CONFIG_NOMMU
out:
#endif
    spin_unlock_irqrestore(&mm->lock, mm_flags);
    mm_tlb_invalidate_finish(mm);
    if (ret == 0 && (advice == MADV_POPULATE_READ || advice == MADV_POPULATE_WRITE)) {
        if (!t || t->mm != mm)
            return -EINVAL;
        enum mm_fault_access access = (advice == MADV_POPULATE_WRITE)
            ? MM_FAULT_ACCESS_WRITE : MM_FAULT_ACCESS_READ;
        for (uint64_t va = start; va < end; va += PAGE_SIZE) {
            if (handle_demand_fault_access(t, va, access) < 0)
                return -ENOMEM;
            if (advice == MADV_POPULATE_WRITE) {
#ifndef CONFIG_NOMMU
                uint64_t flags2 = spin_lock_irqsave(&mm->lock);
                pte_t *pte = pt_lookup_leaf(mm->pgdir, va, NULL, NULL, NULL);
                int writable = pte && (*pte & PTE_V) && (*pte & PTE_W);
                int need_cow = pte && (*pte & PTE_V) && !(*pte & PTE_W) &&
                               (*pte & PTE_COW);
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
        }
    }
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

int64_t sys_mincore(uint64_t addr, size_t length, unsigned char *vec) {
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (length == 0) return 0;
    if (!vec) return -EFAULT;

    task_t *t = proc_current();
    if (!t || !t->mm) return -EINVAL;

    uint64_t start = addr;
    uint64_t end = addr + length;
    uint64_t end_aligned = ROUND_UP(end, PAGE_SIZE);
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

    for (size_t i = 0; i < pages; i++) {
        uint64_t va = start + i * PAGE_SIZE;
        unsigned char val = 0;
#ifdef CONFIG_NOMMU
        (void)va;
        val = 1; // On NOMMU, everything mapped is in core
#else
        pte_t *pte = pt_lookup_leaf(t->mm->pgdir, va, NULL, NULL, NULL);
        if (pte && (*pte & PTE_V)) {
            val = 1;
        } else {
            mm_seg_t *seg = mm_seg_find(t->mm, va);
            if (seg && seg->vmo && seg->vmo->type == VMO_SHARED_ANON &&
                (seg->vm_flags & VM_VMO)) {
                /* Residency belongs to the shared object, including after
                 * fork or DONTNEED removed this mapping's borrowed PTE. */
                uint64_t index = (seg->backing_offset + va - seg->start) / PAGE_SIZE;
                if (index < seg->vmo->page_count)
                    val = vmo_peek_page(seg->vmo, (uint32_t)index) != PFN_NONE;
            } else if (seg && (seg->vm_flags & VM_FILE) &&
                !(seg->vm_flags & (VM_VMO | VM_PFNMAP)) &&
                seg->file_vnode) {
                /* A file page may be resident in the page cache before this
                 * process installs a PTE. Query without create or I/O, and
                 * balance the temporary cache pin before dropping mm->lock. */
                uint64_t file_byte = seg->backing_offset + (va - seg->start);
                uint64_t index = file_byte / PAGE_SIZE;
                page_cache_page_t *page =
                    page_cache_get(seg->file_vnode, index, 0);
                if (page) {
                    val = page_cache_is_uptodate(page) != 0;
                    page_cache_put(page);
                }
            }
        }
#endif
        snapshot[i] = val;
    }

    linux_mm_unlock(t, mm_flags);
    return copy_to_user(vec, snapshot, pages) < 0 ? -EFAULT : 0;
}
