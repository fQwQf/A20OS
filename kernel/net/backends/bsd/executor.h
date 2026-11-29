/* Serialized execution contract for the isolated FreeBSD protocol core. */
#ifndef A20_NET_BSD_EXECUTOR_H
#define A20_NET_BSD_EXECUTOR_H

#include "core/types.h"

typedef int (*a20_bsd_executor_job_t)(void *argument);
typedef void (*a20_bsd_executor_progress_t)(void *argument);

/* Start after proc_init(). The worker and the initialized BSD domain deliberately
 * have kernel lifetime; unloading a live protocol stack is not part of this API. */
int a20_bsd_executor_start(void);
int a20_bsd_executor_ready(void);
int a20_bsd_executor_is_current(void);

/* A process-context job may sleep until the worker completes it. Calls made
 * within the domain execute directly. IRQ and timer paths only use notify. */
int a20_bsd_executor_call(a20_bsd_executor_job_t job, void *argument);
/* TCP send may execute on the caller when the domain and queue are idle.
 * A successful inline send can run bounded protocol progress before unbind. */
int a20_bsd_executor_call_send(a20_bsd_executor_job_t job, void *argument,
                               a20_bsd_executor_progress_t inline_progress);
void a20_bsd_executor_notify(void);

/* Runs in the owning worker after a bounded group of jobs and whenever
 * NIC/timer work wakes it. Flush publishes any deferred NIC work after jobs
 * and after progress, before the worker can sleep. Set before start. */
void a20_bsd_executor_set_progress(a20_bsd_executor_progress_t progress,
                                   a20_bsd_executor_progress_t flush,
                                   void *argument);

#endif
