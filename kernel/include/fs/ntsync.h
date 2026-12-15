#ifndef _FS_NTSYNC_H
#define _FS_NTSYNC_H

#include "core/types.h"
#include "fs/vfs.h"

/*
 * Linux 6.14+ /dev/ntsync UAPI (uapi/linux/ntsync.h).
 * Windows NT synchronization primitives (semaphore, mutex, manual/auto event)
 * with atomic WAIT_ANY / WAIT_ALL, alertable waits, and abandoned mutexes.
 */

#define NTSYNC_MAX_WAIT_COUNT 64U
#define NTSYNC_WAIT_REALTIME  (1U << 0)

struct ntsync_sem_args {
    uint32_t count;
    uint32_t max;
};

struct ntsync_mutex_args {
    uint32_t owner;
    uint32_t count;
};

struct ntsync_event_args {
    uint32_t manual;
    uint32_t signaled;
};

struct ntsync_wait_args {
    uint64_t timeout;
    uint64_t objs;
    uint32_t count;
    uint32_t index;
    uint32_t flags;
    uint32_t owner;
    uint32_t alert;
    uint32_t pad;
};

#define NTSYNC_IOC_CREATE_SEM   0x40084e80UL
#define NTSYNC_IOC_SEM_RELEASE  0xc0044e81UL
#define NTSYNC_IOC_WAIT_ANY     0xc0284e82UL
#define NTSYNC_IOC_WAIT_ALL     0xc0284e83UL
#define NTSYNC_IOC_CREATE_MUTEX 0x40084e84UL
#define NTSYNC_IOC_MUTEX_UNLOCK 0xc0084e85UL
#define NTSYNC_IOC_MUTEX_KILL   0x40044e86UL
#define NTSYNC_IOC_CREATE_EVENT 0x40084e87UL
#define NTSYNC_IOC_EVENT_SET    0x80044e88UL
#define NTSYNC_IOC_EVENT_RESET  0x80044e89UL
#define NTSYNC_IOC_EVENT_PULSE  0x80044e8aUL
#define NTSYNC_IOC_SEM_READ     0x80084e8bUL
#define NTSYNC_IOC_MUTEX_READ   0x80084e8cUL
#define NTSYNC_IOC_EVENT_READ   0x80084e8dUL

extern vfile_ops_t g_ntsync_dev_ops;
int ntsync_dev_open(vfile_t *vf);

#endif /* _FS_NTSYNC_H */
