#ifndef _CG_CGROUP_H
#define _CG_CGROUP_H

#include "core/types.h"
#include "core/lock.h"

/*
 * Cgroup resource controller state.
 *
 * Lock ordering (outermost -> innermost):
 *   cg_node.lock -> tasklist_lock -> park_lock -> runq_lock -> pfa.lock
 * cg_node.lock is never held together with tasklist_lock; the memory
 * controller releases it before the victim scan, which is why cg_mem's task
 * walk nests tasklist_lock -> park_lock on its own.
 */

/* ---- Memory controller ---- */
typedef struct cg_mem_state {
    spinlock_t lock;
    size_t limit;            /* max RSS in pages (SIZE_MAX = unlimited) */
    size_t swap_limit;       /* physical swap slots; 0 forbids, SIZE_MAX unlimited */
    size_t rss;              /* current resident set size in pages */
    size_t shared_anon_rss;  /* subset owned by shared VMOs, not exiting MMs */
    size_t cache;            /* page cache pages */
    size_t swap_usage;       /* charged physical swap slots, independent of PTE aliases */
    size_t total_vm;         /* total virtual memory in pages */
    uint64_t failcnt;        /* how many times limit was hit */
    int oom_kill_disable;    /* 1 = disable OOM killer for this cgroup */
    int oom_kill_count;      /* number of tasks killed by OOM */
    int hierarchy;           /* 1 = hierarchical accounting enabled */
    unsigned swappiness;     /* swappiness value (0-100) */
    size_t min_val;          /* memory.min in pages */
    size_t low_val;          /* memory.low in pages */
    size_t vmo_pages;        /* materialized VMO physical pages currently charged */
    size_t vmo_limit;        /* max materialized VMO pages (SIZE_MAX = unlimited) */
} cg_mem_state_t;

/* ---- CPU bandwidth controller ---- */
#define CG_CPU_QUOTA_MAX  ((uint64_t)-1)  /* unlimited */

typedef struct cg_cpu_state {
    spinlock_t lock;
    uint64_t quota;          /* ns per period (CG_CPU_QUOTA_MAX = unlimited) */
    uint64_t period;         /* period duration in ns */
    uint64_t runtime;        /* ns consumed in current period */
    uint64_t period_start;   /* ticks when period began */
    int throttled;           /* 1 if cgroup is currently throttled */
    uint32_t nr_throttled;   /* throttle event count */
    uint64_t throttled_time; /* cumulative ns spent throttled */
    uint64_t total_runtime;  /* cumulative ns consumed ever */
    uint64_t shares;         /* CPU shares (default 1024) */
} cg_cpu_state_t;

/* ---- cpuset controller ---- */
typedef struct cg_cpuset_state {
    spinlock_t lock;
    uint32_t cpus_allowed;   /* bitmask of allowed CPUs */
    uint32_t mems_allowed;   /* NUMA node mask */
    uint32_t effective_cpus; /* parent intersect requested */
    int memory_migrate;
} cg_cpuset_state_t;

/* ---- Combined resource state per cgroup ---- */
typedef struct cg_resource {
    cg_mem_state_t    mem;
    cg_cpu_state_t    cpu;
    cg_cpuset_state_t cpuset;
} cg_resource_t;

/* Forward declaration — defined in fs/cgroupfs.c */
struct cg_node;
struct task_t;

/* ---- Init functions (called from cgroupfs_mount) ---- */
void cg_mem_init(cg_mem_state_t *mem);
void cg_cpu_init(cg_cpu_state_t *cpu);
void cg_cpuset_init(cg_cpuset_state_t *cs, unsigned nr_cpus);

/* ---- Memory controller API ---- */
int  cg_mem_charge(struct cg_node *cg, size_t nr_pages);
void cg_mem_uncharge(struct cg_node *cg, size_t nr_pages);
int  cg_mem_charge_shared_anon(struct cg_node *cg, size_t nr_pages);
void cg_mem_uncharge_shared_anon(struct cg_node *cg, size_t nr_pages);
int  cg_mem_swap_charge(struct task_t *t, size_t pages);
void cg_mem_swap_uncharge(struct task_t *t, size_t pages);
int cg_mem_swap_charge_node(struct cg_node *cg, size_t pages);
void cg_mem_swap_uncharge_node(struct cg_node *cg, size_t pages);
struct cg_node *cg_task_group_pin(struct task_t *t);
void cg_group_pin(struct cg_node *cg);
void cg_group_unpin(struct cg_node *cg);
void cg_mem_oom_kill(struct cg_node *cg);

/* ---- CPU controller API ---- */
int  cg_cpu_account(struct cg_node *cg, uint64_t elapsed_ns, uint64_t now_ns);
void cg_cpu_throttle_tasks(struct cg_node *cg);
void cg_cpu_check_unthrottle(struct cg_node *cg, uint64_t now_ns);
void cg_cpu_register_node(struct cg_node *cg);
void cg_cpu_unregister_node(struct cg_node *cg);
void cg_cpu_tick(uint64_t now_ns);

/* ---- cpuset controller API ---- */
unsigned cg_cpuset_select_cpu(struct cg_node *cg);
void     cg_cpuset_update_effective(struct cg_node *cg, unsigned nr_cpus);

/* ---- Task association API ---- */
void cg_attach_task(struct cg_node *cg, int pid);
void cg_inherit_task(struct task_t *child, struct task_t *parent);
void cg_detach_task(struct task_t *task);
struct cg_node *cg_root_node(void);
/* Kernel-created standalone service group (CPU bandwidth + VMO page quota). */
struct cg_node *cg_group_create(uint64_t cpu_quota_ns, uint64_t cpu_period_ns,
                                size_t vmo_page_limit);
void cg_task_attach_node(struct task_t *task, struct cg_node *cg);

#endif /* _CG_CGROUP_H */
