/*
 * A20OS Native ABI — Phase 2 syscall implementations.
 *
 * This file is part of the mechanically split Native Phase 2 ABI.
 * See sys_phase2.c for shared helpers and forward declarations.
 */
#include "ipc/ipc.h"
#include "core/types.h"
#include "core/defs.h"
#include "core/string.h"
#include "core/consts.h"
#include "core/version.h"
#include "core/timekeeping.h"
#include "core/timer.h"
#include "core/cpu.h"
#include "core/random.h"
#include "trap_frame.h"
#include "proc/proc.h"
#include "proc/task_object.h"
#include "proc/signal.h"
#include "mm/mm.h"
#include "mm/slab.h"
#include "mm/frame.h"
#include "mm/vm.h"
#include "fs/vfs.h"
#include "fs/fdtable.h"
#include "fs/xattr.h"
#include "net/socket.h"
#include "sys/usercopy.h"

#include "abi/native/types.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/syscall_entry.h"
#include "sys_validate.h"
#include "abi/native/startup.h"
#include "abi/native/vmo.h"
#include "abi/native/vmar.h"
#include "abi/native/ipc_internal.h"
#include "abi/native/resource.h"
#include "sys_native_internal.h"

/* ===== Task (0x0200) continued ===== */

int64_t sys_a20_task_info(const a20_syscall_args_t *args) {
    a20_handle_t task_h = (a20_handle_t)A20_ARG(0);
    a20_task_info_t *out = (a20_task_info_t *)(uintptr_t)A20_ARG(1);
    if (!out)
        return -A20_ERR_FAULT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;

    task_t *target = NULL;
    int64_t r = a20_handle_task_get(ht, task_h, A20_OBJ_INVALID, A20_RIGHT_STAT,
                                    &target);
    if (r < 0)
        return r;
    if (!target)
        return -A20_ERR_BAD_HANDLE;

    a20_task_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.version = 1;
    info.pid = target->pid;
    info.ppid = target->ppid;
    proc_usage_t counters;
    info.thread_count = proc_task_usage(target, proc_task_tgid(target) != target->pid,
                                        &counters, NULL);
    /* Fill VM stats from target's mm_struct */
    mm_struct_t *mm = proc_task_get_mm(target);
    if (mm) {
        info.vm_size = mm->total_vm * PAGE_SIZE;
        info.vm_rss = mm_rss_get(mm) * PAGE_SIZE;
        mm_destroy(mm);
    }
    info.user_time_ns = counters.user * (1000000000ULL / PROC_ACCOUNT_HZ);
    info.sys_time_ns = counters.system * (1000000000ULL / PROC_ACCOUNT_HZ);

    proc_put(target);
    if (copy_to_user(out, &info, sizeof(info)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}

int64_t sys_a20_task_get_usage(const a20_syscall_args_t *args) {
    a20_handle_t task_h = (a20_handle_t)A20_ARG(0);
    a20_rusage_t *out = (a20_rusage_t *)(uintptr_t)A20_ARG(1);
    if (!out)
        return -A20_ERR_FAULT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht)
        return -A20_ERR_BAD_HANDLE;

    task_t *target = NULL;
    int64_t r = a20_handle_task_get(ht, task_h, A20_OBJ_INVALID, A20_RIGHT_STAT,
                                    &target);
    if (r < 0)
        return r;
    a20_rusage_t usage;
    memset(&usage, 0, sizeof(usage));
    if (target) {
        proc_usage_t counters;
        if (proc_task_tgid(target) == target->pid)
            proc_group_usage(target, &counters, NULL);
        else
            proc_thread_usage(target, &counters);
        usage.user_time_ns = counters.user * (1000000000ULL / PROC_ACCOUNT_HZ);
        usage.sys_time_ns = counters.system * (1000000000ULL / PROC_ACCOUNT_HZ);
        usage.page_faults = counters.minor_faults + counters.major_faults;
        usage.io_read = counters.read_bytes;
        usage.io_write = counters.write_bytes;
        usage.max_rss = counters.max_rss_pages * PAGE_SIZE;
    }
    proc_put(target);
    if (copy_to_user(out, &usage, sizeof(usage)) < 0)
        return -A20_ERR_FAULT;
    return A20_OK;
}
