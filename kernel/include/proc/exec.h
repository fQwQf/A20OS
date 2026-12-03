#ifndef _PROC_EXEC_H
#define _PROC_EXEC_H

#include "core/types.h"

/* Kernel-owned startup bytes and an optional handle retirement list. The
 * process core transports the bytes without interpreting libc fd state. */
typedef struct proc_exec_bootstrap {
    const void *data;
    size_t size;
    const uint32_t *close_handles;
    uint32_t close_count;
} proc_exec_bootstrap_t;

int proc_exec_with_bootstrap(const char *path, char *const argv[],
                             char *const envp[],
                             const proc_exec_bootstrap_t *bootstrap);

#ifdef CONFIG_DUAL_ABI_WAIT_TEST
struct task_t;
/* Test-only: stage one file and one directory reference into a fresh Native
 * exec handoff table.  On commit the table is published into @task and owns
 * both references; on rollback the staged references are released and the
 * table is retired.  The caller transfers one owned reference per object. */
int a20_exec_native_handoff_test(struct task_t *task, int commit,
                                 void *file_object, void *dir_object,
                                 uint32_t *file_handle, uint32_t *dir_handle);

struct a20_ht_internal;
/* Test-only: run the Linux->Native fd conversion into @ht without loading an
 * image.  Returns the start_info fd limit in @out_limit. */
int a20_exec_native_fd_handoff_test(struct task_t *task,
                                    struct a20_ht_internal *ht,
                                    uint32_t *out_limit);
/* Test-only: rebuild fd 0/1/2 from the task's adopted Native stdio handles. */
void a20_exec_native_stdio_restore_test(struct task_t *task);
#endif

#endif
