/*
 * Host unit test for the nsproxy task bundle.
 *
 * The production kernel/proc/nsproxy.c is compiled directly against the real
 * task/nsproxy headers; only the allocator, spinlock contention hook and the
 * three namespace get/put pairs are stubbed.  The test checks reference
 * balance, capture independence, atomic installation of every member, and
 * that invalid requests leave the task untouched.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs/mntns.h"
#include "proc/nsproxy.h"
#include "proc/proc.h"
#include "proc/pidns.h"
#include "proc/userns.h"

static int g_mnt_get, g_mnt_put;
static int g_pid_get, g_pid_put;
static int g_user_get, g_user_put;

void *kmalloc(size_t size) { return calloc(1, size); }
void kfree(void *p) { free(p); }
uint64_t arch_local_irq_save(void) { return 0; }
void spin_lock_contended(spinlock_t *lock, uintptr_t ra, bool irqs_off,
                         bool contended)
{
    (void)lock; (void)ra; (void)irqs_off; (void)contended;
}
mnt_namespace_t *mntns_get(mnt_namespace_t *ns)
{
    if (ns) g_mnt_get++;
    return ns;
}
void mntns_put(mnt_namespace_t *ns) { if (ns) g_mnt_put++; }
pid_namespace_t *pidns_get(pid_namespace_t *ns)
{
    if (ns) g_pid_get++;
    return ns;
}
void pidns_put(pid_namespace_t *ns) { if (ns) g_pid_put++; }
user_namespace_t *userns_get(user_namespace_t *ns)
{
    if (ns) g_user_get++;
    return ns;
}
void userns_put(user_namespace_t *ns) { if (ns) g_user_put++; }

static mnt_namespace_t g_mnt_a, g_mnt_b;
static pid_namespace_t g_pid_a, g_pid_b;
static user_namespace_t g_user_a, g_user_b;

static void reset_counts(void)
{
    g_mnt_get = g_mnt_put = 0;
    g_pid_get = g_pid_put = 0;
    g_user_get = g_user_put = 0;
}

static nsproxy_t *make_proxy(mnt_namespace_t *m, pid_namespace_t *p,
                             user_namespace_t *u)
{
    nsproxy_t *ns = nsproxy_alloc();
    assert(ns);
    ns->mnt_ns = m;
    ns->pid_ns_for_children = p;
    ns->user_ns = u;
    return ns;
}

static void test_alloc_put_balances_members(void)
{
    reset_counts();
    nsproxy_t *p = make_proxy(&g_mnt_a, &g_pid_a, &g_user_a);
    nsproxy_put(p);
    assert(g_mnt_put == 1);
    assert(g_pid_put == 1);
    assert(g_user_put == 1);
}

static void test_capture_is_independent(void)
{
    task_t task, other;
    memset(&task, 0, sizeof(task));
    memset(&other, 0, sizeof(other));
    assert(nsproxy_task_init(&task) == 0);
    assert(nsproxy_task_init(&other) == 0);
    reset_counts();
    task.nsproxy->mnt_ns = mntns_get(&g_mnt_a);
    task.nsproxy->pid_ns_for_children = pidns_get(&g_pid_a);
    task.nsproxy->user_ns = userns_get(&g_user_a);

    nsproxy_t *copy = nsproxy_capture_task(&task);
    assert(copy);
    assert(copy->mnt_ns == &g_mnt_a);
    assert(copy->pid_ns_for_children == &g_pid_a);
    assert(copy->user_ns == &g_user_a);
    assert(copy != task.nsproxy);

    /* Applying the captured bundle to another task must not alias the source
     * task's bundle. */
    assert(nsproxy_apply(&other, copy) == 0);
    assert(other.nsproxy != task.nsproxy);
    assert(other.nsproxy->mnt_ns == task.nsproxy->mnt_ns);
    nsproxy_put(copy);

    nsproxy_task_release(&task);
    nsproxy_task_release(&other);
}

static void test_apply_switches_all_members_atomically(void)
{
    task_t task;
    memset(&task, 0, sizeof(task));
    assert(nsproxy_task_init(&task) == 0);
    task.nsproxy->mnt_ns = &g_mnt_a;
    task.nsproxy->pid_ns_for_children = &g_pid_a;
    task.nsproxy->user_ns = &g_user_a;
    /* The task's own PID membership is not part of the bundle and must not
     * move when children change namespace. */
    task.pid_ns = &g_pid_a;

    reset_counts();
    nsproxy_t *src = make_proxy(&g_mnt_b, &g_pid_b, &g_user_b);
    assert(nsproxy_apply(&task, src) == 0);
    assert(task.nsproxy->mnt_ns == &g_mnt_b);
    assert(task.nsproxy->pid_ns_for_children == &g_pid_b);
    assert(task.nsproxy->user_ns == &g_user_b);
    assert(task.pid_ns == &g_pid_a);
    /* New references were taken before the swap; old members were released. */
    assert(g_mnt_get == 1 && g_mnt_put == 1);
    assert(g_pid_get == 1 && g_pid_put == 1);
    assert(g_user_get == 1 && g_user_put == 1);
    nsproxy_put(src);
    nsproxy_task_release(&task);
}

static void test_invalid_apply_leaves_task_unchanged(void)
{
    task_t task;
    memset(&task, 0, sizeof(task));
    assert(nsproxy_task_init(&task) == 0);
    task.nsproxy->mnt_ns = &g_mnt_a;
    task.nsproxy->pid_ns_for_children = &g_pid_a;
    task.nsproxy->user_ns = &g_user_a;

    nsproxy_t *src = make_proxy(&g_mnt_b, &g_pid_b, &g_user_b);
    assert(nsproxy_apply(NULL, src) == -EINVAL);
    assert(nsproxy_apply(&task, NULL) == -EINVAL);
    assert(task.nsproxy->mnt_ns == &g_mnt_a);
    assert(task.nsproxy->pid_ns_for_children == &g_pid_a);
    assert(task.nsproxy->user_ns == &g_user_a);
    nsproxy_put(src);
    nsproxy_task_release(&task);
}

int main(void)
{
    test_alloc_put_balances_members();
    test_capture_is_independent();
    test_apply_switches_all_members_atomically();
    test_invalid_apply_leaves_task_unchanged();
    printf("NSPROXY_HOST: PASS\n");
    return 0;
}
