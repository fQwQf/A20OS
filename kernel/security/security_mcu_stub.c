/*
 * MCU security decoupling stubs.
 *
 * The MCU trim carries no user namespaces, no /proc map writers and no
 * namespace membership changes.  Shared scheduler/task files still reference
 * the userns API, so this file keeps those links satisfied without pulling in
 * the full kernel/security/userns.c object (and its registry, locks and
 * sec_cred snapshots).
 */
#include "proc/userns.h"
#include "fs/vfs/mntns.h"
#include "proc/proc.h"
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
