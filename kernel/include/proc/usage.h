#ifndef A20_PROC_USAGE_H
#define A20_PROC_USAGE_H

#include "core/types.h"

#define PROC_ACCOUNT_HZ 100U
struct task_t;

typedef struct proc_cpu_itimer {
    uint64_t interval, remaining;  /* scheduler accounting samples */
} proc_cpu_itimer_t;

typedef struct proc_usage {
    uint64_t runtime;       /* On-CPU time in hardware timer ticks. */
    uint64_t user, system;  /* Samples in units of 1 / PROC_ACCOUNT_HZ. */
    uint64_t max_rss_pages;
    uint64_t minor_faults, major_faults;
    uint64_t read_bytes, write_bytes;
    uint64_t voluntary, involuntary;
} proc_usage_t;

void proc_thread_usage(struct task_t *task, proc_usage_t *out);
uint64_t proc_thread_runtime(struct task_t *task);
unsigned proc_task_usage(struct task_t *task, int thread_only, proc_usage_t *self,
                         proc_usage_t *children);
/* Either output may be NULL. Children includes descendants collected by wait. */
void proc_group_usage(struct task_t *task, proc_usage_t *self, proc_usage_t *children);

#endif
