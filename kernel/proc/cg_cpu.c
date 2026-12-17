#include "cg/cgroup.h"
#include "cg/cgroup_impl.h"
#include "proc/proc.h"
#include "proc/proc_internal.h"
#include "mm/slab.h"
#include "core/lock.h"
#include "core/timer.h"
#include "core/cpu.h"
#include "core/consts.h"
#include "core/klog.h"
#include "core/types.h"

/* All cgroup nodes participate in the periodic CPU-bandwidth sweep.  The
 * registry also reaps standalone service groups once their last task/VMO pin
 * has been dropped (cg_group_unpin stays lock-free and unchanged). */
static spinlock_t g_cg_cpu_list_lock = SPINLOCK_INIT;
static struct cg_node *g_cg_cpu_nodes;

void cg_cpu_register_node(struct cg_node *cg)
{
    if (!cg)
        return;
    cg_node_t *node = (cg_node_t *)cg;
    uint64_t flags = spin_lock_irqsave(&g_cg_cpu_list_lock);
    node->cpu_next = g_cg_cpu_nodes;
    g_cg_cpu_nodes = cg;
    spin_unlock_irqrestore(&g_cg_cpu_list_lock, flags);
}

void cg_cpu_unregister_node(struct cg_node *cg)
{
    if (!cg)
        return;
    uint64_t flags = spin_lock_irqsave(&g_cg_cpu_list_lock);
    struct cg_node **pp = &g_cg_cpu_nodes;
    while (*pp) {
        if (*pp == cg) {
            *pp = ((cg_node_t *)cg)->cpu_next;
            ((cg_node_t *)cg)->cpu_next = NULL;
            break;
        }
        pp = &((cg_node_t *)*pp)->cpu_next;
    }
    spin_unlock_irqrestore(&g_cg_cpu_list_lock, flags);
}

void cg_cpu_init(cg_cpu_state_t *cpu)
{
    spin_init(&cpu->lock);
    cpu->quota = CG_CPU_QUOTA_MAX;
    cpu->period = 100000000ULL;
    cpu->runtime = 0;
    cpu->period_start = 0;
    cpu->throttled = 0;
    cpu->nr_throttled = 0;
    cpu->throttled_time = 0;
    cpu->total_runtime = 0;
    cpu->shares = 1024;
}

int cg_cpu_account(struct cg_node *cg, uint64_t elapsed_ns, uint64_t now)
{
    if (!cg) return 0;
    cg_node_t *node = (cg_node_t *)cg;

    uint64_t flags = spin_lock_irqsave(&node->lock);
    cg_cpu_state_t *c = &node->res.cpu;

    if (c->quota == CG_CPU_QUOTA_MAX) {
        spin_unlock_irqrestore(&node->lock, flags);
        return 0;
    }

    if (c->period_start == 0)
        c->period_start = now;

    if (now - c->period_start >= c->period) {
        if (c->throttled)
            c->throttled_time += (now - c->period_start) - c->runtime;
        c->runtime = 0;
        c->period_start = now;
        c->throttled = 0;
    }

    c->runtime += elapsed_ns;
    c->total_runtime += elapsed_ns;

    if (c->runtime >= c->quota) {
        int newly_throttled = !c->throttled;
        c->throttled = 1;
        if (newly_throttled)
            c->nr_throttled++;
        spin_unlock_irqrestore(&node->lock, flags);
        return newly_throttled ? 2 : 1;
    }

    spin_unlock_irqrestore(&node->lock, flags);
    return 0;
}

/* Mark every task in the throttled group and detach READY tasks from their
 * runqueue so the picker never has to drop a throttled queue reference. */
void cg_cpu_throttle_tasks(struct cg_node *cg)
{
    if (!cg) return;
    uint64_t tf = spin_lock_irqsave(&tasklist_lock);
    for (task_t *t = proc_first_task_locked(); t;
         t = proc_next_task_locked(t)) {
        if (t->cgroup != cg)
            continue;
        uint64_t pf = spin_lock_irqsave(&t->park_lock);
        t->cg_throttled = 1;
        if (t->state == PROC_READY && __atomic_load_n(&t->on_rq,
                                                       __ATOMIC_RELAXED))
            proc_runq_remove_locked(t);
        spin_unlock_irqrestore(&t->park_lock, pf);
    }
    spin_unlock_irqrestore(&tasklist_lock, tf);
}

static void cg_cpu_wake_group(cg_node_t *node)
{
    uint64_t tf = spin_lock_irqsave(&tasklist_lock);
    for (task_t *t = proc_first_task_locked(); t;
         t = proc_next_task_locked(t)) {
        if (t->cgroup != (struct cg_node *)node)
            continue;
        t->cg_throttled = 0;
        if (t->state == PROC_READY)
            proc_make_ready(t);
    }
    spin_unlock_irqrestore(&tasklist_lock, tf);
}

void cg_cpu_check_unthrottle(struct cg_node *cg, uint64_t now_ns)
{
    if (!cg) return;
    cg_node_t *node = (cg_node_t *)cg;

    uint64_t flags = spin_lock_irqsave(&node->lock);
    cg_cpu_state_t *c = &node->res.cpu;

    if (!c->throttled) {
        spin_unlock_irqrestore(&node->lock, flags);
        return;
    }

    if (now_ns - c->period_start >= c->period) {
        if (now_ns - c->period_start > c->runtime)
            c->throttled_time += (now_ns - c->period_start) - c->runtime;
        c->runtime = 0;
        c->period_start = now_ns;
        c->throttled = 0;
        spin_unlock_irqrestore(&node->lock, flags);
        cg_cpu_wake_group(node);
        return;
    }

    spin_unlock_irqrestore(&node->lock, flags);
}

void cg_cpu_tick(uint64_t now_ns)
{
    uint64_t flags = spin_lock_irqsave(&g_cg_cpu_list_lock);
    cg_node_t *prev = NULL;
    cg_node_t *node = (cg_node_t *)g_cg_cpu_nodes;
    cg_node_t *reap = NULL;
    while (node) {
        cg_node_t *next = (cg_node_t *)node->cpu_next;
        if (node->standalone &&
            __atomic_load_n(&node->namespace_refs, __ATOMIC_ACQUIRE) == 0) {
            if (prev)
                prev->cpu_next = (struct cg_node *)next;
            else
                g_cg_cpu_nodes = (struct cg_node *)next;
            node->cpu_next = (struct cg_node *)reap;
            reap = node;
            node = next;
            continue;
        }
        if (__atomic_load_n(&node->res.cpu.throttled, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&node->res.cpu.quota, __ATOMIC_RELAXED) !=
                CG_CPU_QUOTA_MAX)
            cg_cpu_check_unthrottle((struct cg_node *)node, now_ns);
        prev = node;
        node = next;
    }
    spin_unlock_irqrestore(&g_cg_cpu_list_lock, flags);
    while (reap) {
        cg_node_t *next = (cg_node_t *)reap->cpu_next;
        kfree(reap);
        reap = next;
    }
}

void cg_cpuset_init(cg_cpuset_state_t *cs, unsigned nr_cpus)
{
    spin_init(&cs->lock);
    cs->cpus_allowed = (1U << nr_cpus) - 1;
    cs->mems_allowed = 1;
    cs->effective_cpus = cs->cpus_allowed;
}

unsigned cg_cpuset_select_cpu(struct cg_node *cg)
{
    if (!cg) return cpu_current_id();
    cg_node_t *node = (cg_node_t *)cg;

    uint64_t flags = spin_lock_irqsave(&node->lock);
    uint32_t mask = node->res.cpuset.effective_cpus;
    spin_unlock_irqrestore(&node->lock, flags);

    if (!mask) return cpu_current_id();

    unsigned current = cpu_current_id();
    if (mask & (1U << current)) return current;

    for (unsigned i = 0; i < CONFIG_NR_CPUS && i < 32; i++) {
        if (mask & (1U << i)) return i;
    }

    return current;
}

void cg_cpuset_update_effective(struct cg_node *cg, unsigned nr_cpus)
{
    if (!cg) return;
    cg_node_t *node = (cg_node_t *)cg;
    uint32_t all = (1U << nr_cpus) - 1;
    uint32_t parent_mask = all;

    if (node->parent) {
        uint64_t pflags = spin_lock_irqsave(&node->parent->lock);
        parent_mask = node->parent->res.cpuset.effective_cpus;
        spin_unlock_irqrestore(&node->parent->lock, pflags);
    }

    node->res.cpuset.effective_cpus = node->res.cpuset.cpus_allowed & parent_mask;
    if (!node->res.cpuset.effective_cpus)
        node->res.cpuset.effective_cpus = node->res.cpuset.cpus_allowed & all;
}
