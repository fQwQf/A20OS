#include "proc/nsproxy.h"
#include "proc/proc.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/errno.h"
#include "fs/vfs/mntns.h"
#include "proc/pidns.h"
#include "proc/userns.h"
#include "mm/slab.h"

nsproxy_t *nsproxy_alloc(void)
{
    nsproxy_t *p = (nsproxy_t *)kmalloc(sizeof(*p));
    if (!p)
        return NULL;
    memset(p, 0, sizeof(*p));
    refcount_set(&p->refs, 1);
    return p;
}

nsproxy_t *nsproxy_get(nsproxy_t *p)
{
    if (!p)
        return NULL;
    refcount_inc(&p->refs);
    return p;
}

void nsproxy_put(nsproxy_t *p)
{
    if (!p)
        return;
    if (!refcount_dec_and_test(&p->refs))
        return;
    if (p->mnt_ns)
        mntns_put(p->mnt_ns);
    if (p->pid_ns_for_children)
        pidns_put(p->pid_ns_for_children);
    if (p->user_ns)
        userns_put(p->user_ns);
    kfree(p);
}

int nsproxy_task_init(struct task_t *t)
{
    if (!t)
        return -ESRCH;
    t->nsproxy = nsproxy_alloc();
    return t->nsproxy ? 0 : -ENOMEM;
}

int nsproxy_task_ensure(struct task_t *t)
{
    if (!t)
        return -ESRCH;
    if (t->nsproxy)
        return 0;
    nsproxy_t *p = nsproxy_alloc();
    if (!p)
        return -ENOMEM;
    uint64_t flags = spin_lock_irqsave(&t->nsproxy_lock);
    if (!t->nsproxy) {
        t->nsproxy = p;
        p = NULL;
    }
    spin_unlock_irqrestore(&t->nsproxy_lock, flags);
    nsproxy_put(p);
    return 0;
}

nsproxy_t *nsproxy_task_get(struct task_t *t)
{
    if (!t)
        return NULL;
    uint64_t flags = spin_lock_irqsave(&t->nsproxy_lock);
    nsproxy_t *p = t->nsproxy;
    if (p)
        nsproxy_get(p);
    spin_unlock_irqrestore(&t->nsproxy_lock, flags);
    return p;
}

nsproxy_t *nsproxy_capture_task(struct task_t *t)
{
    if (!t)
        return NULL;
    nsproxy_t *src = nsproxy_task_get(t);
    nsproxy_t *dst = nsproxy_alloc();
    if (!dst) {
        nsproxy_put(src);
        return NULL;
    }
    if (src) {
        dst->mnt_ns = src->mnt_ns ? mntns_get(src->mnt_ns) : NULL;
        dst->pid_ns_for_children = src->pid_ns_for_children
            ? pidns_get(src->pid_ns_for_children) : NULL;
        dst->user_ns = src->user_ns ? userns_get(src->user_ns) : NULL;
        nsproxy_put(src);
    }
    return dst;
}

int nsproxy_apply(struct task_t *t, nsproxy_t *src)
{
    if (!t || !src)
        return -EINVAL;

    /* Pin the source bundle and every member before touching the task.  A
     * failed allocation/ref acquisition here happens before any field is
     * changed, which is what makes the switch all-or-nothing. */
    nsproxy_get(src);
    mnt_namespace_t *mnt = src->mnt_ns ? mntns_get(src->mnt_ns) : NULL;
    pid_namespace_t *pidc = src->pid_ns_for_children
        ? pidns_get(src->pid_ns_for_children) : NULL;
    user_namespace_t *user = src->user_ns ? userns_get(src->user_ns) : NULL;

    if (nsproxy_task_ensure(t) < 0) {
        if (mnt) mntns_put(mnt);
        if (pidc) pidns_put(pidc);
        if (user) userns_put(user);
        nsproxy_put(src);
        return -ENOMEM;
    }

    uint64_t flags = spin_lock_irqsave(&t->nsproxy_lock);
    mnt_namespace_t *old_mnt = t->nsproxy->mnt_ns;
    pid_namespace_t *old_pidc = t->nsproxy->pid_ns_for_children;
    user_namespace_t *old_user = t->nsproxy->user_ns;
    t->nsproxy->mnt_ns = mnt;
    t->nsproxy->pid_ns_for_children = pidc;
    t->nsproxy->user_ns = user;
    spin_unlock_irqrestore(&t->nsproxy_lock, flags);

    if (old_mnt) mntns_put(old_mnt);
    if (old_pidc) pidns_put(old_pidc);
    if (old_user) userns_put(old_user);
    nsproxy_put(src);
    return 0;
}

void nsproxy_task_release(struct task_t *t)
{
    if (!t)
        return;
    uint64_t flags = spin_lock_irqsave(&t->nsproxy_lock);
    nsproxy_t *p = t->nsproxy;
    t->nsproxy = NULL;
    spin_unlock_irqrestore(&t->nsproxy_lock, flags);
    nsproxy_put(p);
}
