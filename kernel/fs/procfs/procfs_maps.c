/*
 * A20OS — /proc/<pid>/{maps,smaps} VMA snapshot and rendering glue.
 */
#include "fs/procfs_internal.h"
#include "fs/procfs_node_state.h"
#include "fs/vfs.h"
#include "proc/proc.h"
#include "proc/proc_internal.h"
#include "mm/mm.h"
#include "mm/pt.h"
#include "mm/slab.h"
#include "mm/vm.h"
#include "core/string.h"

typedef struct a20_procfs_map_stats vma_smaps_stats_t;

static void vma_collect_smaps_stats(mm_struct_t *mm, uint64_t start,
                                    uint64_t end, uint64_t vm_flags,
                                    vma_smaps_stats_t *stats)
{
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
    if (!mm || !mm->pgdir) return;

    for (uint64_t va = start; va < end; ) {
        mm_leaf_info_t leaf;
        uint64_t lock_flags = spin_lock_irqsave(&mm->lock);
        int present = mm_query_leaf(mm->pgdir, va, &leaf);
        spin_unlock_irqrestore(&mm->lock, lock_flags);
        if (present) {
            size_t pages = leaf.size / PAGE_SIZE;
            int shared = (vm_flags & VM_SHARED) != 0;
            int dirty = leaf.dirty;
            int anon = (vm_flags & VM_ANON) != 0;

            stats->rss_pages += pages;
            if (shared) {
                if (dirty) stats->shared_dirty_pages += pages;
                else stats->shared_clean_pages += pages;
            } else {
                if (dirty) stats->private_dirty_pages += pages;
                else stats->private_clean_pages += pages;
            }
            if (anon)
                stats->anonymous_pages += pages;
            if (leaf.level > 0) {
                if (anon && shared)
                    stats->shmem_pmd_pages += pages;
                else if (anon)
                    stats->anon_huge_pages += pages;
                else
                    stats->file_pmd_pages += pages;
            }
            uint64_t next = leaf.base + leaf.size;
            va = next > va ? next : va + PAGE_SIZE;
        } else {
            va += PAGE_SIZE;
        }
    }
}

typedef struct a20_procfs_map_record procfs_vma_snapshot_t;
_Static_assert(sizeof(((procfs_vma_snapshot_t *)0)->name) == MAX_PATH_LEN,
               "procfs map snapshot name ABI");

static int snapshot_pid_maps(int pid, int smaps,
                             procfs_vma_snapshot_t **records_out,
                             size_t *count_out)
{
    task_t *task = proc_find_get(pid);
    if (!task)
        return -ESRCH;
    if (!proc_task_may_access(proc_current(), task)) {
        proc_put(task);
        return -EACCES;
    }
#ifndef ARCH_NO_PMD_LEAF
    int thp_disabled = task->policy.thp_disabled;
#endif
    mm_struct_t *mm = proc_task_get_mm(task);
    proc_put(task);
    if (!mm)
        return -ESRCH;

    procfs_vma_snapshot_t *records = NULL;
    size_t capacity = 0;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&mm->lock);
        size_t needed = 0;
        for (mm_seg_t *v = mm->mmap; v; v = v->next)
            needed++;
        spin_unlock_irqrestore(&mm->lock, flags);

        if (needed > capacity) {
            if (needed > SIZE_MAX / sizeof(*records)) {
                kfree(records);
                mm_destroy(mm);
                return -ENOMEM;
            }
            procfs_vma_snapshot_t *new_records =
                krealloc(records, needed * sizeof(*records));
            if (!new_records && needed) {
                kfree(records);
                mm_destroy(mm);
                return -ENOMEM;
            }
            records = new_records;
            capacity = needed;
        }

        flags = spin_lock_irqsave(&mm->lock);
        size_t count = 0;
        int retry = 0;
        for (mm_seg_t *v = mm->mmap; v; v = v->next) {
            if (count >= capacity) {
                retry = 1;
                break;
            }
            procfs_vma_snapshot_t *rec = &records[count++];
            memset(rec, 0, sizeof(*rec));
            rec->start = v->start;
            rec->end = v->end;
            rec->vm_flags = v->vm_flags;
            rec->file_offset = v->backing_offset;
#ifdef ARCH_NO_PMD_LEAF
            rec->thp_eligible = 0;
#else
            rec->thp_eligible = !thp_disabled &&
                !(v->vm_flags & VM_NOHUGEPAGE) &&
                (v->vm_flags & (VM_HUGEPAGE | VM_ANON)) &&
                (v->end - v->start) >= (2UL * 1024 * 1024);
#endif
            if (v->vm_flags & VM_STACK) {
                strncpy(rec->name, "[stack]", sizeof(rec->name) - 1);
            } else if (v->start >= mm->start_brk && v->start < mm->brk) {
                strncpy(rec->name, "[heap]", sizeof(rec->name) - 1);
            } else if ((v->vm_flags & VM_FILE) && v->file) {
                vfile_t *vf = v->file;
                if (vf->path[0])
                    strncpy(rec->name, vf->path,
                            sizeof(rec->name) - 1);
                if (vf->vnode)
                    rec->ino = (unsigned long)vf->vnode->ino;
            }
        }
        spin_unlock_irqrestore(&mm->lock, flags);
        if (!retry) {
            if (smaps) {
                for (size_t i = 0; i < count; i++) {
                    procfs_vma_snapshot_t *rec = &records[i];
                    vma_collect_smaps_stats(mm, rec->start, rec->end,
                                            rec->vm_flags, &rec->stats);
                }
            }
            mm_destroy(mm);
            *records_out = records;
            *count_out = count;
            return 0;
        }
    }
}

int generate_pid_maps_alloc(int pid, int smaps, char **buf_out,
                            size_t *len_out)
{
    procfs_vma_snapshot_t *records = NULL;
    size_t count = 0;
    int ret = snapshot_pid_maps(pid, smaps, &records, &count);
    if (ret < 0)
        return ret;

    size_t per_record = MAX_PATH_LEN + (smaps ? 1024 : 128);
    if (count > (SIZE_MAX - 1) / per_record) {
        kfree(records);
        return -ENOMEM;
    }
    size_t bufsz = count * per_record + 1;
    char *buf = kmalloc(bufsz);
    if (!buf) {
        kfree(records);
        return -ENOMEM;
    }
    int rendered = a20_procfs_render_maps(records, count, smaps, buf, bufsz);
    kfree(records);
    if (rendered < 0) {
        kfree(buf);
        return rendered;
    }
    *buf_out = buf;
    *len_out = (size_t)rendered;
    return 0;
}
