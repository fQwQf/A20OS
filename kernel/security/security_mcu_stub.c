/*
 * MCU security decoupling stubs.
 *
 * The MCU trim carries no user namespaces, no /proc map writers and no
 * namespace membership changes.  Shared scheduler/task files still reference
 * the userns API and immutable credential snapshots, so this file keeps those
 * links satisfied without pulling in userns.c/cred.c and the Rust credential
 * transition policy.
 */
#include "proc/userns.h"
#include "fs/vfs/mntns.h"
#include "proc/proc.h"
#include "mm/slab.h"
#include "core/errno.h"
#include "core/string.h"

static user_namespace_t g_mcu_init_ns = {
    .ino = USERNS_INIT_INO,
    .level = 0,
    .setgroups_allowed = 1,
};

void userns_early_init(void)
{
}

user_namespace_t *userns_init_ns(void)
{
    return &g_mcu_init_ns;
}

user_namespace_t *userns_task_own(struct task_t *t)
{
    (void)t;
    return &g_mcu_init_ns;
}

user_namespace_t *userns_current(void)
{
    return &g_mcu_init_ns;
}

user_namespace_t *userns_task_get(struct task_t *t)
{
    (void)t;
    return &g_mcu_init_ns;
}

user_namespace_t *userns_get(user_namespace_t *ns)
{
    return ns ? ns : &g_mcu_init_ns;
}

void userns_put(user_namespace_t *ns)
{
    (void)ns;
}

uint64_t userns_task_ino(struct task_t *t)
{
    (void)t;
    return USERNS_INIT_INO;
}

int userns_overflow_id(int group)
{
    return group ? USERNS_OVERFLOW_GID : USERNS_OVERFLOW_UID;
}

int userns_set_overflow_id(int group, int value)
{
    (void)group;
    (void)value;
    return -ENOSYS;
}

int userns_to_kuid(user_namespace_t *ns, int ns_uid)
{
    (void)ns;
    return ns_uid;
}

int userns_to_kgid(user_namespace_t *ns, int ns_gid)
{
    (void)ns;
    return ns_gid;
}

int userns_from_kuid(user_namespace_t *ns, int kuid)
{
    (void)ns;
    return kuid;
}

int userns_from_kgid(user_namespace_t *ns, int kgid)
{
    (void)ns;
    return kgid;
}

int userns_kuid_mapped(user_namespace_t *ns, int kuid)
{
    (void)ns;
    (void)kuid;
    return 1;
}

int userns_kgid_mapped(user_namespace_t *ns, int kgid)
{
    (void)ns;
    (void)kgid;
    return 1;
}

int userns_capable(const struct task_t *t, user_namespace_t *ns, int cap)
{
    (void)ns;
    return t && proc_has_cap(t, cap);
}

int userns_write_map(struct task_t *writer, user_namespace_t *ns, int is_gid,
                     const uint32_t *extents, int count)
{
    (void)writer;
    (void)ns;
    (void)is_gid;
    (void)extents;
    (void)count;
    return -ENOSYS;
}

int userns_write_setgroups(struct task_t *writer, user_namespace_t *ns,
                           int deny)
{
    (void)writer;
    (void)ns;
    (void)deny;
    return -ENOSYS;
}

int userns_unshare(struct task_t *t)
{
    (void)t;
    return -ENOSYS;
}

int userns_fork(struct task_t *child, struct task_t *parent,
                uint64_t clone_flags)
{
    (void)child;
    (void)parent;
    (void)clone_flags;
    return 0;
}

int userns_join(struct task_t *t, user_namespace_t *ns)
{
    (void)t;
    (void)ns;
    return -ENOSYS;
}

void userns_release_task(struct task_t *t)
{
    (void)t;
}

/* MCU bundles never carry a private mount namespace; nsproxy's generic
 * release path still needs these symbols. */
mnt_namespace_t *mntns_get(mnt_namespace_t *ns)
{
    return ns;
}

void mntns_put(mnt_namespace_t *ns)
{
    (void)ns;
}

/*
 * MCU credential snapshots.
 *
 * The small profile has no setuid/setgid syscall surface and no credential
 * transitions, so every task in the image shares the initial credential
 * snapshot.  Keeping one immutable snapshot in .bss keeps authorization
 * working without a per-task heap allocation or a larger task_t.
 */
static sec_cred_t g_mcu_sec_cred;
static int g_mcu_sec_cred_ready;

sec_cred_t *task_cred_snapshot(const task_t *t)
{
    if (!t || !g_mcu_sec_cred_ready)
        return (sec_cred_t *)0;
    return &g_mcu_sec_cred;
}

void cred_snapshot_init(task_t *t)
{
    if (!t)
        return;
    if (!g_mcu_sec_cred_ready) {
        memset(&g_mcu_sec_cred, 0, sizeof(g_mcu_sec_cred));
        refcount_set(&g_mcu_sec_cred.refs, 1);
        g_mcu_sec_cred.v = t->cred;
        g_mcu_sec_cred_ready = 1;
    }
    t->sec_cred = &g_mcu_sec_cred;
}

void cred_snapshot_publish(task_t *t)
{
    (void)t; /* no credential transitions on this profile */
}

void cred_snapshot_release(task_t *t)
{
    if (!t)
        return;
    t->sec_cred = (sec_cred_t *)0;
    t->sec_cred_orphan = 0;
    t->sec_cred_retired = 0;
    t->sec_cred_retired_count = 0;
}
