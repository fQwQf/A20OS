#ifndef _PROC_NSPROXY_H
#define _PROC_NSPROXY_H

#include "core/refcount.h"

struct task_t;
struct mnt_namespace;
struct pid_namespace;
struct user_namespace;

/*
 * Task namespace bundle.
 *
 * A20OS keeps the three namespace objects separate, but a supervisor request
 * that moves a task into a mount+pid+user combination must either install all
 * requested namespaces or leave every field untouched.  nsproxy is that unit:
 * Linux setns(2) updates one member per fd, Native ns_apply installs the whole
 * bundle atomically.  It owns one reference on each non-initial namespace; NULL (or
 * the statically pinned initial object) means the initial namespace.
 *
 * The task proxy is deliberately not shared between tasks: fork starts with a
 * fresh bundle and the namespace fork helpers fill it.  That keeps membership
 * changes local, so no field can be mutated through another task's proxy.
 * A task's own PID namespace (task_t::pid_ns) is not in the proxy because
 * Linux setns(CLONE_NEWPID) changes only where children join; that field and
 * pid_ns_for_children are therefore split on purpose.
 */
typedef struct nsproxy {
    refcount_t refs;
    struct mnt_namespace *mnt_ns;
    struct pid_namespace *pid_ns_for_children;
    struct user_namespace *user_ns;
} nsproxy_t;

nsproxy_t *nsproxy_alloc(void);
nsproxy_t *nsproxy_get(nsproxy_t *p);
void nsproxy_put(nsproxy_t *p);

/* Attach a fresh initial bundle to a task before namespace inheritance runs. */
int nsproxy_task_init(struct task_t *t);
/* Allocate the bundle on demand (unshare/join paths). */
int nsproxy_task_ensure(struct task_t *t);
/* Referenced bundle for the task, or NULL if it has none yet. */
nsproxy_t *nsproxy_task_get(struct task_t *t);
/* Snapshot the task's current mnt/pid-child/user bundle. */
nsproxy_t *nsproxy_capture_task(struct task_t *t);

/*
 * Atomically install every member of @src on @t.  All references are taken
 * before the task lock is acquired; no failure can occur once installation
 * starts.  The task's PID membership (pid_ns) is left unchanged.
 */
int nsproxy_apply(struct task_t *t, nsproxy_t *src);

/* Teardown: drop the task's bundle.  Member releases are idempotent, so this
 * is safe after mntns/pidns/userns_release_task have already nulled fields. */
void nsproxy_task_release(struct task_t *t);

#endif /* _PROC_NSPROXY_H */
