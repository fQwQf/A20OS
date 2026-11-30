/*
 * A20OS Native ABI — Phase 2 syscall implementations.
 *
 * This file is part of the mechanically split Native Phase 2 ABI.
 * See sys_phase2.c for shared helpers and forward declarations.
 */
#include "core/types.h"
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
#include "abi/native/objects.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/syscall_entry.h"
#include "sys_validate.h"
#include "abi/native/startup.h"
#include "abi/native/vmo.h"
#include "abi/native/vmar.h"
#include "abi/native/ipc_internal.h"
#include "abi/native/resource.h"
#include "security/mls.h"
#include "proc/nsproxy.h"
#include "fs/vfs/mntns.h"
#include "proc/pidns.h"
#include "proc/userns.h"
#include "security/audit.h"

#define A20_ARG(n) (args->arg[(n)])

extern struct a20_ht_internal *task_get_a20_ht(task_t *t);
extern int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                                  uint16_t type, a20_rights_t rights);
extern int64_t a20_handle_install_temporal(struct a20_ht_internal *ht, void *object,
                                           uint16_t type, a20_rights_t rights,
                                           uint64_t expiry_tick, uint32_t remaining_ops,
                                           uint32_t temporal_flags, uint8_t security_label);
extern int64_t a20_handle_lookup_internal(struct a20_ht_internal *ht, a20_handle_t h,
                                           uint16_t expected_type, a20_rights_t required_rights,
                                           a20_handle_entry_t *out);
extern int64_t a20_handle_lookup_ref_internal(struct a20_ht_internal *ht,
                                               a20_handle_t h,
                                               uint16_t expected_type,
                                               a20_rights_t required_rights,
                                               a20_handle_entry_t *out);
extern int64_t a20_handle_remove(struct a20_ht_internal *ht, a20_handle_t h);
extern void a20_object_release(void *object, uint16_t type);

extern uint8_t a20_ht_get_label(struct a20_ht_internal *ht);
extern void a20_ht_set_label(struct a20_ht_internal *ht, uint8_t label);

extern int copy_path_from_user(char *dst, const char *uptr, uint32_t len);
extern void resolve_path(const char *in, char *out);
extern int64_t sys_a20_path_open(const a20_syscall_args_t *args);

/* ===== Security (0x0800) ===== */

int64_t sys_a20_ns_create(const a20_syscall_args_t *args)
{
    uint32_t ns_type = (uint32_t)A20_ARG(0);
    uint32_t flags = (uint32_t)A20_ARG(1);
    (void)flags;

    if (ns_type > A20_NS_PROXY) return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    struct a20_namespace *ns = kmalloc(sizeof(struct a20_namespace));
    if (!ns) return -A20_ERR_NO_MEMORY;
    memset(ns, 0, sizeof(*ns));
    refcount_set(&ns->refcount, 1);
    ns->ns_type = ns_type;
    ns->flags = flags;

    switch (ns_type) {
    case A20_NS_PROXY: {
        if (flags & ~A20_NS_PROXY_VALID_FLAGS) {
            kfree(ns);
            return -A20_ERR_INVALID_ARGUMENT;
        }
        nsproxy_t *bundle = nsproxy_capture_task(cur);
        if (!bundle) {
            kfree(ns);
            return -A20_ERR_NO_MEMORY;
        }
        if (flags & A20_NS_PROXY_NEW_MNT) {
            mnt_namespace_t *m = mntns_create_copy(cur);
            if (!m)
                goto proxy_nomem;
            mntns_put(bundle->mnt_ns);
            bundle->mnt_ns = m;
        }
        if (flags & A20_NS_PROXY_NEW_PID) {
            pid_namespace_t *p = pidns_create_child(cur);
            if (!p)
                goto proxy_nomem;
            pidns_put(bundle->pid_ns_for_children);
            bundle->pid_ns_for_children = p;
        }
        if (flags & A20_NS_PROXY_NEW_USER) {
            user_namespace_t *u = userns_create_child(cur);
            if (!u)
                goto proxy_nomem;
            userns_put(bundle->user_ns);
            bundle->user_ns = u;
        }
        ns->isolated_data = bundle;
        break;
proxy_nomem:
        nsproxy_put(bundle);
        kfree(ns);
        return -A20_ERR_NO_MEMORY;
    }
    case A20_NS_FILESYSTEM:
        if (cur->fs.root_path[0]) {
            strncpy(ns->root_path, cur->fs.root_path, sizeof(ns->root_path) - 1);
            ns->root_path[sizeof(ns->root_path) - 1] = '\0';
        } else {
            ns->root_path[0] = '/';
            ns->root_path[1] = '\0';
        }
        break;
    case A20_NS_NETWORK:
        ns->net_ifindex = 0;
        break;
    case A20_NS_PID:
        ns->pid_offset = (uint64_t)cur->pid << 32;
        break;
    case A20_NS_DEVICE:
        ns->dev_access_mask = 0xFFFFFFFF;
        break;
    }

    int64_t h = a20_handle_install(ht, ns, A20_OBJ_NAMESPACE,
                                    A20_RIGHT_CONTROL | A20_RIGHT_DUP |
                                    A20_RIGHT_TRANSFER | A20_RIGHT_STAT |
                                    A20_RIGHT_ADMIN);
    if (h < 0) kfree(ns);
    return h;
}

int64_t sys_a20_ns_apply(const a20_syscall_args_t *args)
{
    a20_handle_t ns_h = (a20_handle_t)A20_ARG(0);
    a20_handle_t task_h = (a20_handle_t)A20_ARG(1);

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    a20_handle_entry_t ns_entry;
    int64_t r = a20_handle_lookup_ref_internal(ht, ns_h, A20_OBJ_NAMESPACE,
                                               A20_RIGHT_ADMIN, &ns_entry);

    if (r < 0) return r;

    /* A20_NS_PROXY installs a complete mnt/pid-for-children/user bundle in one
     * step; A20_NS_FILESYSTEM stays the legacy single-root operation.  PID /
     * NETWORK / DEVICE objects still carry fields no subsystem consumes, so
     * they report A20_ERR_NOT_SUPPORTED instead of claiming isolation that
     * does not exist. */
    struct a20_namespace *ns = (struct a20_namespace *)ns_entry.object;
    if (ns->ns_type == A20_NS_PROXY) {
        if (!proc_has_cap(cur, CAP_SYS_ADMIN)) {
            a20_object_release(ns_entry.object, ns_entry.type);
            return -A20_ERR_ACCESS;
        }
        task_t *target = NULL;
        r = a20_handle_task_get(ht, task_h, A20_OBJ_INVALID,
                                A20_RIGHT_CONTROL, &target);
        if (r < 0) {
            a20_object_release(ns_entry.object, ns_entry.type);
            return r;
        }
        if (!target || !ns->isolated_data) {
            if (target) proc_put(target);
            a20_object_release(ns_entry.object, ns_entry.type);
            return -A20_ERR_BAD_HANDLE;
        }
        int ar = nsproxy_apply(target, (nsproxy_t *)ns->isolated_data);
        proc_put(target);
        a20_object_release(ns_entry.object, ns_entry.type);
        if (ar == 0)
            return A20_OK;
        return ar == -ENOMEM ? -A20_ERR_NO_MEMORY : -A20_ERR_ACCESS;
    }
    if (ns->ns_type != A20_NS_FILESYSTEM) {
        a20_object_release(ns_entry.object, ns_entry.type);
        return -A20_ERR_NOT_SUPPORTED;
    }

    task_t *target = NULL;
    r = a20_handle_task_get(ht, task_h, A20_OBJ_INVALID, A20_RIGHT_CONTROL,
                            &target);
    if (r < 0) {
        a20_object_release(ns_entry.object, ns_entry.type);
        return r;
    }

    if (!target) {
        a20_object_release(ns_entry.object, ns_entry.type);
        return -A20_ERR_BAD_HANDLE;
    }

    /* Resolve the namespace root to the (mount, vnode) pair that every path
     * walker actually uses, exactly like chroot(2).  Updating only root_path
     * left fs.root_vn/root_mnt naming the old tree, and cwd outside the new
     * root; the string and the objects disagreed until some later chroot.
     * Refusing an unresolvable root is deliberate: silently recording a path
     * that no longer exists is how a confinement operation claims success
     * without confining anything. */
    if (!ns->root_path[0] || ns->root_path[0] != '/') {
        proc_put(target);
        a20_object_release(ns_entry.object, ns_entry.type);
        return -A20_ERR_INVALID_ARGUMENT;
    }
    vnode_t *root_vn = vfs_resolve(ns->root_path);
    if (!root_vn) {
        proc_put(target);
        a20_object_release(ns_entry.object, ns_entry.type);
        return -A20_ERR_NOT_FOUND;
    }
    if (root_vn->type != VFS_FT_DIR) {
        vnode_put(root_vn);
        proc_put(target);
        a20_object_release(ns_entry.object, ns_entry.type);
        return -A20_ERR_NOT_DIR;
    }
    vfs_task_root_set(target, root_vn->mnt, root_vn, ns->root_path);
    vnode_put(root_vn);
    strncpy(target->ns_ctx.fs_root, ns->root_path,
            sizeof(target->ns_ctx.fs_root) - 1);
    target->ns_ctx.fs_root[sizeof(target->ns_ctx.fs_root) - 1] = '\0';
    target->ns_ctx.active_ns |= (1U << A20_NS_FILESYSTEM);

    proc_put(target);
    a20_object_release(ns_entry.object, ns_entry.type);
    return A20_OK;
}

int64_t sys_a20_security_get_context(const a20_syscall_args_t *args)
{
    a20_security_context_t *out = (a20_security_context_t *)(uintptr_t)A20_ARG(0);
    if (!out) return -A20_ERR_FAULT;

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);

    a20_security_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.size = sizeof(ctx);
    ctx.version = 1;
    if (cur) {
        ctx.uid = cur->cred.uid;
        ctx.gid = cur->cred.gid;
        ctx.euid = cur->cred.euid;
        ctx.egid = cur->cred.egid;
    }
    /* docs/zh/native-abi/06-security.md §5.1: label from handle table.
     * Publish the packed level+categories form; 0..2 remain the legacy
     * L/M/H values. */
    ctx.label = a20_ht_get_clearance(ht);
    if (copy_to_user(out, &ctx, sizeof(ctx)) < 0) return -A20_ERR_FAULT;
    return A20_OK;
}

/*
 * sys_a20_security_set_context — modify security context.
 * docs/zh/native-abi/06-security.md §5: label can only increase (No Write Down
 * for self). A process can raise its own label but never lower it.
 * This enforces the monotonic label property required by BLP.
 */
int64_t sys_a20_security_set_context(const a20_syscall_args_t *args)
{
    a20_security_context_t *uargs = (a20_security_context_t *)(uintptr_t)A20_ARG(0);
    if (!uargs) return -A20_ERR_FAULT;

    a20_security_context_t ctx;
    A20_VALIDATE_AND_COPY(uargs, ctx);

    task_t *cur = proc_current();
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) return -A20_ERR_BAD_HANDLE;

    /* This syscall owns the label transition only.  The context also carries
     * uid/gid/capability/namespace fields, which were previously accepted and
     * silently ignored -- a caller could believe it had changed credentials or
     * namespace membership when nothing happened.  Reject any request to
     * change what this entry point cannot change. */
    if (ctx.ngroups != 0 || ctx.groups != 0 ||
        ctx.cap_effective != 0 || ctx.namespace_mask != 0 ||
        ctx.effective_rights != 0 || ctx.flags != 0 ||
        (cur && (ctx.uid != cur->cred.uid || ctx.euid != cur->cred.euid ||
                 ctx.gid != cur->cred.gid || ctx.egid != cur->cred.egid)))
        return -A20_ERR_NOT_SUPPORTED;

    /* The legacy `label` word carries the packed MLS label: level in bits
     * 0..2, categories in bits 8..23.  Values 0..2 keep their old meaning. */
    uint8_t level = mls_level(ctx.label);
    uint16_t categories = mls_categories(ctx.label);
    uint32_t old_clearance = a20_ht_get_clearance(ht);
    uint8_t old_label = mls_level(old_clearance);
    uint16_t old_categories = mls_categories(old_clearance);
    if (level > MLS_LEVEL_MAX) return -A20_ERR_INVALID_ARGUMENT;
    /* Raise-only in the dominance order: adding level or categories makes
     * the task more restricted; removing either would declassify state it
     * has already observed. */
    if (!mls_dominates(level, categories, old_label, old_categories))
        return -A20_ERR_ACCESS;

    /* The ceiling is fixed by the creating supervisor.  Raise-only still
     * applies, but a transition that would exceed the ceiling must fail:
     * returning A20_OK after a silently ignored store would tell the caller
     * it now holds a classification it never received. */
    if (a20_ht_set_clearance(ht, level, categories) < 0)
        return -A20_ERR_ACCESS;
    return A20_OK;
}

/* Read the bounded security audit ring.  Requires CAP_AUDIT_READ (or
 * CAP_SYS_ADMIN) in the initial namespace: the queue contains
 * credential-transition and denial metadata that would otherwise become an
 * unprivileged account oracle.  A reader supplies the last sequence it saw;
 * `lost` reports records the ring overwrote before the returned range. */
int64_t sys_a20_security_audit_read(const a20_syscall_args_t *args)
{
    a20_audit_read_args_t *uargs =
        (a20_audit_read_args_t *)(uintptr_t)A20_ARG(0);
    if (!uargs)
        return -A20_ERR_FAULT;
    a20_audit_read_args_t kargs;
    A20_VALIDATE_AND_COPY(uargs, kargs);

    _Static_assert(sizeof(a20_audit_event_t) == sizeof(sec_audit_event_t),
                   "audit event ABI drift");
    if (kargs.flags != 0 || kargs.max_events == 0 || kargs.max_events > 64 ||
        kargs.events == 0)
        return -A20_ERR_INVALID_ARGUMENT;

    task_t *cur = proc_current();
    if (!sec_audit_read_allowed(cur))
        return -A20_ERR_PERM;

    size_t bytes = (size_t)kargs.max_events * sizeof(sec_audit_event_t);
    sec_audit_event_t *events = kmalloc(bytes);
    if (!events)
        return -A20_ERR_NO_MEMORY;
    uint32_t lost = 0;
    uint32_t count = sec_audit_snapshot(events, kargs.max_events,
                                        kargs.after_seq, &lost);
    if (count &&
        copy_to_user((void *)(uintptr_t)kargs.events, events,
                     (size_t)count * sizeof(sec_audit_event_t)) < 0) {
        kfree(events);
        return -A20_ERR_FAULT;
    }
    kfree(events);

    kargs.count = count;
    kargs.lost = lost;
    return a20_copy_struct_to_user(uargs, &kargs, sizeof(kargs)) < 0
               ? -A20_ERR_FAULT : A20_OK;
}
