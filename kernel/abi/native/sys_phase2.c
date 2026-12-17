/*
 * A20OS Native ABI — Phase 2 syscall implementations.
 *
 * All 90 syscalls have real kernel API backing.
 * Design references (see docs/zh/native-abi/):
 *   03-handle.md §4   — handle operation semantics
 *   04-memory.md §4   — vm_* semantics
 *   06-docs/native-abi/06-security.md §3 — operation-rights mapping
 *   05-ipc.md §2–3    — channel/eventq semantics
 */
#include "core/types.h"
#include "core/klog.h"
#include "core/defs.h"
#include "core/string.h"
#include "core/consts.h"
#include "core/version.h"
#include "core/timekeeping.h"
#include "core/timer.h"
#include "core/random.h"
#include "trap_frame.h"
#include "proc/proc.h"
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

#define A20_ARG(n) (args->arg[(n)])

struct a20_ht_internal;
struct a20_ht_internal *a20_ht_create(void);
void a20_ht_destroy(struct a20_ht_internal *ht);
int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                           uint16_t type, a20_rights_t rights);
int64_t a20_handle_install_temporal(struct a20_ht_internal *ht, void *object,
                                    uint16_t type, a20_rights_t rights,
                                    uint64_t expiry_tick, uint32_t remaining_ops,
                                    uint32_t temporal_flags, uint8_t security_label);
int64_t a20_handle_lookup_internal(struct a20_ht_internal *ht, a20_handle_t h,
                                   uint16_t expected_type, a20_rights_t required_rights,
                                   a20_handle_entry_t *out);
int64_t a20_handle_remove(struct a20_ht_internal *ht, a20_handle_t h);
struct a20_ht_internal *task_get_a20_ht(task_t *t);
uint32_t a20_ht_get_quota(struct a20_ht_internal *ht);
int a20_ht_set_quota(struct a20_ht_internal *ht, uint32_t quota);
uint8_t a20_ht_get_label(struct a20_ht_internal *ht);
void a20_ht_set_label(struct a20_ht_internal *ht, uint8_t label);

extern int64_t sys_a20_path_open(const a20_syscall_args_t *args);
extern int copy_path_from_user(char *dst, const char *uptr, uint32_t len);
extern void resolve_path(const char *in, char *out);

/* NATIVE_DEBUG_LIMITED_CONTRACT: the historical Debug (0x0900) partition
 * was a limited compatibility implementation without stop/resume semantics.
 * It has been replaced by full stop/resume support in
 * kernel/abi/native/sys_native_debug.c, which wraps the ABI-agnostic
 * kernel debugging interface (proc_debug_*, kernel/proc/debug.c).  This
 * contract marker documents the migration; no stub remains. */

/* ABI_CORE_API_CONTRACT: Native Phase 2 syscalls delegate to abi_core_proc_exec
 * and abi_core_proc_mmap where a Linux ABI equivalent exists. */

int copy_path_from_user(char *dst, const char *uptr, uint32_t len)
{
    if (!uptr) return -1;
    if (len > 0 && len < MAX_PATH_LEN) {
        if (copy_from_user(dst, uptr, len) < 0) return -1;
        dst[len] = '\0';
    } else {
        for (int i = 0; i < MAX_PATH_LEN - 1; i++) {
            if (copy_from_user(&dst[i], &uptr[i], 1) < 0) return -1;
            if (dst[i] == '\0') break;
        }
        dst[MAX_PATH_LEN - 1] = '\0';
    }
    return 0;
}

void resolve_path(const char *in, char *out)
{
    task_t *cur = proc_current();
    if (in[0] == '/') {
        strncpy(out, in, MAX_PATH_LEN);
    } else if (cur && cur->fs.cwd[0]) {
        size_t clen = strlen(cur->fs.cwd);
        memcpy(out, cur->fs.cwd, clen);
        out[clen] = '/';
        strncpy(out + clen + 1, in, MAX_PATH_LEN - clen - 1);
    } else {
        strncpy(out, in, MAX_PATH_LEN);
    }
}

/* subsystem syscall implementations moved to sys_native_*.c */

/* ===== Thread create — complex, Phase 2 ===== */

int64_t sys_a20_task_get_limits(const a20_syscall_args_t *args)
{
    a20_handle_t task_h = (a20_handle_t)A20_ARG(0);
    struct a20_resource_limits *out = (struct a20_resource_limits *)(uintptr_t)A20_ARG(1);
    if (!out) return -A20_ERR_FAULT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    task_t *target = NULL;
    int64_t r = a20_handle_task_get(ht, task_h, A20_OBJ_INVALID, A20_RIGHT_STAT,
                                    &target);
    if (r < 0) return r;
    struct a20_resource_limits limits;
    a20_resource_limits_init_default(&limits);
    if (target) {
        struct a20_ht_internal *target_ht = task_get_a20_ht(target);
        if (target_ht)
            limits.max_handles = a20_ht_get_quota(target_ht);
        limits.max_memory_bytes = target->limits.as == UINT64_MAX
                                      ? 0 : target->limits.as;
        task_t *leader = target->tg_leader ? target->tg_leader : target;
        uint64_t threads = __atomic_load_n(&leader->limits.threads,
                                           __ATOMIC_RELAXED);
        limits.max_threads = threads == UINT64_MAX
                                 ? 0
                                 : (threads > UINT32_MAX ? UINT32_MAX
                                                         : (uint32_t)threads);
    }
    proc_put(target);

    if (copy_to_user(out, &limits, sizeof(limits)) < 0) return -A20_ERR_FAULT;
    return A20_OK;
}

int64_t sys_a20_task_set_limits(const a20_syscall_args_t *args)
{
    a20_handle_t task_h = (a20_handle_t)A20_ARG(0);
    struct a20_resource_limits *uargs = (struct a20_resource_limits *)(uintptr_t)A20_ARG(1);
    if (!uargs) return -A20_ERR_FAULT;

    struct a20_resource_limits kargs;
    /* a20_resource_limits_t is a headerless aggregate (no size/version):
     * copy it directly instead of applying the versioned-struct validator
     * to its first two limit fields. */
    if (copy_from_user(&kargs, uargs, sizeof(kargs)) < 0)
        return -A20_ERR_FAULT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    task_t *target = NULL;
    int64_t r = a20_handle_task_get(ht, task_h, A20_OBJ_INVALID,
                                    A20_RIGHT_CONTROL, &target);
    if (r < 0)
        return r;
    if (!target)
        return -A20_ERR_BAD_HANDLE;
    if (kargs.max_handles > A20_LIMIT_HANDLES_ABSOLUTE)
        goto out_access;
    if (kargs.max_channels > A20_LIMIT_CHANNELS_ABSOLUTE)
        goto out_access;
    if (kargs.max_threads > A20_LIMIT_THREADS_ABSOLUTE)
        goto out_access;
    if (kargs.max_memory_bytes > A20_LIMIT_MEMORY_ABSOLUTE)
        goto out_access;

    task_t *leader = target->tg_leader ? target->tg_leader : target;
    uint64_t new_as = kargs.max_memory_bytes == 0
                          ? UINT64_MAX : kargs.max_memory_bytes;
    uint64_t current_as = __atomic_load_n(&target->limits.as, __ATOMIC_RELAXED);
    uint64_t current_as_max = __atomic_load_n(&target->limits.as_max,
                                               __ATOMIC_RELAXED);
    if (new_as != current_as &&
        new_as > current_as_max && !proc_has_cap(cur, CAP_SYS_RESOURCE))
        goto out_access;

    uint64_t new_threads = kargs.max_threads == 0
                               ? UINT64_MAX : kargs.max_threads;
    uint64_t current_threads = __atomic_load_n(&leader->limits.threads,
                                                __ATOMIC_RELAXED);
    if (new_threads != current_threads &&
        new_threads > current_threads && !proc_has_cap(cur, CAP_SYS_RESOURCE))
        goto out_access;

    /* max_handles is the capability-table quota, not RLIMIT_NOFILE.  Linux
     * descriptor limits are changed through rlimit(2) or the explicit spawn
     * rlimit policy; a Native resource-manager call must not silently reduce
     * the target's Linux descriptor space. */
    struct a20_ht_internal *target_ht = task_get_a20_ht(target);
    if (!target_ht || a20_ht_set_quota(target_ht,
                                       (uint32_t)kargs.max_handles) < 0)
        goto out_access;

    /* max_memory_bytes is the Native address-space/VMO budget and
     * max_threads is a per-process thread cap; 0 clears either cap to
     * unlimited.  Apply both only after every permission check succeeds. */
    if (new_as != current_as) {
        __atomic_store_n(&target->limits.as, new_as, __ATOMIC_RELAXED);
        __atomic_store_n(&target->limits.as_max, new_as, __ATOMIC_RELAXED);
    }
    if (new_threads != current_threads)
        __atomic_store_n(&leader->limits.threads, new_threads,
                         __ATOMIC_RELAXED);

    proc_put(target);
    return A20_OK;
out_access:
    proc_put(target);
    return -A20_ERR_ACCESS;
}
