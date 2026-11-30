#include "proc/cred.h"
#include "security/cred_state.h"
#include "core/errno.h"
#include "mm/vm.h"
#include "security/dac.h"
#include "security/audit.h"
#include "mm/slab.h"

/*
 * POSIX credential transition rules — ABI-agnostic process subsystem.
 *
 * The transition policy lives in kernel/security/cred_state.rs: the privilege
 * tests, the saved-id writes, the uid-transition capability recalculation and
 * the capset(2) EPERM matrix.  This file only borrows the live credential
 * fields into a cred_view_t, calls Rust, and performs the one MM side effect
 * Rust asks for (clearing mm->dumpable).
 *
 * Moved verbatim from abi/linux/{sys_proc,sys_capability}.c: saved-id
 * semantics for the set*uid/set*gid family, the uid-transition capability
 * recalculation and the capset(2) EPERM matrix.  Privilege is expressed
 * through CAP_SETUID/CAP_SETGID via proc_has_cap().
 */

/* Credential transitions are namespace-scoped: the right to change ids inside
 * a user namespace belongs to the namespace's own root, not to the host.  A
 * host-global proc_has_cap() here would make setuid(2) unusable for a
 * container's root while granting it nothing on the host. */
static int cred_has_cap(const task_t *t, int cap)
{
    return proc_has_cap_in_ns(t, userns_task_own((task_t *)t), cap);
}

static void cred_view_init(cred_view_t *v, proc_cred_t *cred) {
    v->uid = &cred->uid;
    v->euid = &cred->euid;
    v->suid = &cred->suid;
    v->fsuid = &cred->fsuid;
    v->gid = &cred->gid;
    v->egid = &cred->egid;
    v->sgid = &cred->sgid;
    v->fsgid = &cred->fsgid;
    v->cap_effective = &cred->cap_effective;
    v->cap_permitted = &cred->cap_permitted;
    v->cap_inheritable = &cred->cap_inheritable;
    v->cap_bounding = &cred->cap_bounding;
    v->cap_ambient = &cred->cap_ambient;
    v->securebits = &cred->securebits;
}

/*
 * Immutable authorization snapshots.
 *
 * Publishing never mutates a snapshot a reader may already hold: a fresh
 * object is filled from the task's credential projection and swapped in with
 * release semantics.  Old objects stay on the task-local retired chain until
 * task teardown, so a lock-free reader cannot observe a freed snapshot.  The
 * chain is bounded; once a task has produced SEC_CRED_RETIRED_MAX distinct
 * credentials, further publications fail closed: the live snapshot is
 * cleared, no replacement is allocated, capability checks deny, and
 * a20_dac_may_current() refuses the task.  The one snapshot that was live at
 * that point is parked in task_t::sec_cred_orphan for teardown, so memory per
 * task is bounded rather than growing with each transition.
 */
#define SEC_CRED_RETIRED_MAX 256

sec_cred_t *task_cred_snapshot(const task_t *t)
{
    return t ? __atomic_load_n(&((task_t *)t)->sec_cred, __ATOMIC_ACQUIRE)
             : 0;
}

static sec_cred_t *sec_cred_alloc(const proc_cred_t *src)
{
    sec_cred_t *sc = kcalloc_atomic(1, sizeof(*sc));
    if (!sc)
        return 0;
    refcount_set(&sc->refs, 1);
    if (src)
        sc->v = *src;
    return sc;
}

/* Park @sc until task teardown.  Never frees here: a lock-free reader may
 * still be using the pointer it observed before the exchange. */
static void sec_cred_retain(task_t *t, sec_cred_t *sc)
{
    if (!sc)
        return;
    if (t->sec_cred_retired_count < SEC_CRED_RETIRED_MAX) {
        sc->next = t->sec_cred_retired;
        t->sec_cred_retired = sc;
        t->sec_cred_retired_count++;
        return;
    }
    /* The chain is full.  At most one object can reach this point because a
     * task has a single publisher: the snapshot that was live at the bound.
     * Keep it for teardown instead of freeing a pointer a reader may hold. */
    if (!t->sec_cred_orphan)
        t->sec_cred_orphan = sc;
}

void cred_snapshot_init(task_t *t)
{
    if (!t)
        return;
    sec_cred_t *sc = sec_cred_alloc(&t->cred);
    __atomic_store_n(&t->sec_cred, sc, __ATOMIC_RELEASE);
}

void cred_snapshot_publish(task_t *t)
{
    if (!t)
        return;
    if (t->sec_cred_retired_count >= SEC_CRED_RETIRED_MAX) {
        /* Fail closed without allocating.  Allocating here and dropping the
         * previous pointer once per transition was the unbounded leak. */
        sec_cred_t *old =
            __atomic_exchange_n(&t->sec_cred, 0, __ATOMIC_ACQ_REL);
        sec_cred_retain(t, old);
        return;
    }
    sec_cred_t *sc = sec_cred_alloc(&t->cred);
    if (!sc) {
        /* Fail closed: no fresh authority decision can be made from a stale
         * snapshot. */
        sec_cred_t *old =
            __atomic_exchange_n(&t->sec_cred, 0, __ATOMIC_ACQ_REL);
        sec_cred_retain(t, old);
        return;
    }
    sec_cred_t *old = __atomic_exchange_n(&t->sec_cred, sc, __ATOMIC_ACQ_REL);
    sec_cred_retain(t, old);
}

void cred_snapshot_release(task_t *t)
{
    if (!t)
        return;
    sec_cred_t *sc = __atomic_exchange_n(&t->sec_cred, 0, __ATOMIC_ACQ_REL);
    if (sc && refcount_dec_and_test(&sc->refs))
        kfree(sc);
    sc = t->sec_cred_orphan;
    t->sec_cred_orphan = 0;
    if (sc && refcount_dec_and_test(&sc->refs))
        kfree(sc);
    sc = t->sec_cred_retired;
    t->sec_cred_retired = 0;
    t->sec_cred_retired_count = 0;
    while (sc) {
        sec_cred_t *next = sc->next;
        if (refcount_dec_and_test(&sc->refs))
            kfree(sc);
        sc = next;
    }
}

static void cred_apply_dumpable(task_t *t, uint32_t flags) {
    if (flags & CRED_FLAG_CLEAR_DUMPABLE)
        mm_set_dumpable(t->mm, 0);
    cred_snapshot_publish(t);
}

int cred_setuid(task_t *t, int uid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int rc = a20_cred_setuid(&v, uid, cred_has_cap(t, CAP_SETUID), &flags);
    if (rc == 0)
        cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETUID, rc, (uint64_t)(int64_t)uid, 0);
    return rc;
}

int cred_setgid(task_t *t, int gid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int rc = a20_cred_setgid(&v, gid, cred_has_cap(t, CAP_SETGID), &flags);
    if (rc == 0)
        cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETGID, rc, (uint64_t)(int64_t)gid, 0);
    return rc;
}

int cred_setreuid(task_t *t, int ruid, int euid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int rc =
        a20_cred_setreuid(&v, ruid, euid, cred_has_cap(t, CAP_SETUID), &flags);
    if (rc == 0)
        cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETREUID, rc, (uint64_t)(int64_t)ruid,
                  (uint64_t)(int64_t)euid);
    return rc;
}

int cred_setregid(task_t *t, int rgid, int egid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int rc =
        a20_cred_setregid(&v, rgid, egid, cred_has_cap(t, CAP_SETGID), &flags);
    if (rc == 0)
        cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETREGID, rc, (uint64_t)(int64_t)rgid,
                  (uint64_t)(int64_t)egid);
    return rc;
}

int cred_setresuid(task_t *t, int ruid, int euid, int suid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int rc = a20_cred_setresuid(&v, ruid, euid, suid,
                                cred_has_cap(t, CAP_SETUID), &flags);
    if (rc == 0)
        cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETRESUID, rc, (uint64_t)(int64_t)euid,
                  (uint64_t)(int64_t)suid);
    return rc;
}

int cred_setresgid(task_t *t, int rgid, int egid, int sgid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int rc = a20_cred_setresgid(&v, rgid, egid, sgid,
                                cred_has_cap(t, CAP_SETGID), &flags);
    if (rc == 0)
        cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETRESGID, rc, (uint64_t)(int64_t)egid,
                  (uint64_t)(int64_t)sgid);
    return rc;
}

int cred_setfsuid(task_t *t, int uid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int old = a20_cred_setfsuid(&v, uid, cred_has_cap(t, CAP_SETUID), &flags);
    cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETFSUID, old < 0 ? old : 0,
                  (uint64_t)(int64_t)uid, (uint64_t)(int64_t)old);
    return old;
}

int cred_setfsgid(task_t *t, int gid) {
    if (!t)
        return -EINVAL;
    cred_view_t v;
    uint32_t flags = 0;
    cred_view_init(&v, &t->cred);
    int old = a20_cred_setfsgid(&v, gid, cred_has_cap(t, CAP_SETGID), &flags);
    cred_apply_dumpable(t, flags);
    sec_audit_log(SEC_AUDIT_CRED_SETFSGID, old < 0 ? old : 0,
                  (uint64_t)(int64_t)gid, (uint64_t)(int64_t)old);
    return old;
}

int cred_capset_apply(proc_cred_t *cred, uint64_t new_effective,
                      uint64_t new_permitted, uint64_t new_inheritable) {
    if (!cred)
        return -EINVAL;
    cred_view_t v;
    cred_view_init(&v, cred);
    return a20_cred_capset_apply(&v, new_effective, new_permitted,
                                 new_inheritable);
}

/*
 * Snapshot the calling task's effective credential view and run the single
 * DAC algebra from kernel/security/dac.c.  SysV IPC uses euid/egid (Linux's
 * ipcperms() class selection), and the supplementary group list is part of
 * the group class rather than something each IPC family reconstructs.
 *
 * @bypass is the caller's capability decision: CAP_IPC_OWNER or CAP_SYS_ADMIN
 * for IPC objects, and so on.  Keeping it an input means this helper has no
 * object-class policy of its own.
 */
int a20_dac_may_current(uint32_t obj_uid, uint32_t obj_cuid,
                        uint32_t obj_gid, uint32_t obj_cgid,
                        uint32_t mode, uint32_t need, int owner_only,
                        int bypass)
{
    task_t *t = proc_current();
    sec_cred_t *sc = task_cred_snapshot(t);
    if (!sc)
        return 0; /* fail closed: no snapshot means no authority */
    sec_dac_cred_t cred;
    cred.uid = (uint32_t)sc->v.euid;
    cred.gid = (uint32_t)sc->v.egid;
    cred.groups = (const int *)sc->v.groups;
    cred.ngroups = sc->v.ngroups > 0 ? (uint32_t)sc->v.ngroups : 0;
    cred.bypass = bypass ? 1 : 0;
    return sec_dac_may(&cred, obj_uid, obj_cuid, obj_gid, obj_cgid,
                       mode, need, owner_only);
}
