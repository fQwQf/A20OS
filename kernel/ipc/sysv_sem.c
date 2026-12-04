#include "proc/resource_ns.h"
#include "ipc/sysv_sem.h"

#include "core/consts.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "proc/signal.h"
#include "sys/usercopy.h"

#define IPC_CREAT       01000
#define IPC_EXCL        02000
#define IPC_NOWAIT      04000
#define IPC_64_BIT      0x100
#define IPC_RMID        0
#define IPC_SET         1
#define IPC_STAT        2
#define IPC_INFO        3

#define GETPID          11
#define GETVAL          12
#define GETALL          13
#define GETNCNT         14
#define GETZCNT         15
#define SETVAL          16
#define SETALL          17
#define SEM_STAT        18
#define SEM_INFO        19
#define SEM_STAT_ANY    20

#define SYSV_SEM_MAX        32
#define SYSV_SEM_PER_SET    64

typedef struct {
    unsigned short sem_num;
    short sem_op;
    short sem_flg;
} sysv_sembuf_t;

/* 64-bit Linux UAPI layout shared by riscv64 and loongarch64. */
typedef struct {
    int key;
    unsigned int uid;
    unsigned int gid;
    unsigned int cuid;
    unsigned int cgid;
    unsigned int mode;
    int seq;
    unsigned long unused1;
    unsigned long unused2;
} sysv_ipc_perm64_t;

typedef struct {
    sysv_ipc_perm64_t sem_perm;
    long sem_otime;
    long sem_ctime;
    unsigned long sem_nsems;
    unsigned long unused3;
    unsigned long unused4;
} sysv_semid64_ds_t;

typedef struct {
    int semmap;
    int semmni;
    int semmns;
    int semmnu;
    int semmsl;
    int semopm;
    int semume;
    int semusz;
    int semvmx;
    int semaem;
} sysv_seminfo_t;


typedef struct {
    uint64_t namespace_ino;
    int used;
    int key;
    int nsems;
    unsigned int uid;
    unsigned int gid;
    unsigned int cuid;
    unsigned int cgid;
    unsigned int mode;
    unsigned short val[SYSV_SEM_PER_SET];
    unsigned short ncnt[SYSV_SEM_PER_SET];
    unsigned short zcnt[SYSV_SEM_PER_SET];
    int last_pid;
    wait_queue_t waiters;
} sysv_sem_set_t;

static sysv_sem_set_t g_sem[SYSV_SEM_MAX];
static spinlock_t g_sem_lock = SPINLOCK_INIT;

STATIC_ASSERT(__builtin_offsetof(sysv_sem_set_t, used) == 8, sysv_sem_rust_used);
STATIC_ASSERT(__builtin_offsetof(sysv_sem_set_t, mode) == 36, sysv_sem_rust_mode);
STATIC_ASSERT(__builtin_offsetof(sysv_sem_set_t, val) == 40, sysv_sem_rust_val);
STATIC_ASSERT(__builtin_offsetof(sysv_sem_set_t, ncnt) == 168, sysv_sem_rust_ncnt);
STATIC_ASSERT(__builtin_offsetof(sysv_sem_set_t, zcnt) == 296, sysv_sem_rust_zcnt);
STATIC_ASSERT(__builtin_offsetof(sysv_sem_set_t, last_pid) == 424, sysv_sem_rust_last_pid);
STATIC_ASSERT(sizeof(sysv_sem_set_t) == (sizeof(void *) == 8 ? 528 : 504), sysv_sem_rust_set_size);

int a20_sysv_sem_timedop_txn(void *sets, size_t set_count, void *context,
                             int semid, const void *sops, size_t nsops,
                             uint64_t deadline);
int a20_sysv_sem_get_txn(void *sets, size_t set_count, void *context,
                         int key, int nsems, int semflg);
int a20_sysv_sem_control_txn(void *sets, size_t set_count, void *context,
                             int semid, int semnum, int cmd, void *arg);

typedef struct {
    proc_wait_token_t token;
    wait_queue_entry_t entry;
    wait_queue_t *queue;
} sysv_sem_waiter_t;

uint64_t a20_sysv_sem_txn_lock(void *context)
{
    (void)context;
    return spin_lock_irqsave(&g_sem_lock);
}

void a20_sysv_sem_txn_unlock(void *context, uint64_t flags)
{
    (void)context;
    spin_unlock_irqrestore(&g_sem_lock, flags);
}

uint64_t a20_sysv_sem_txn_namespace(void *context)
{
    (void)context;
    return resource_ns_ino(PROCNS_IPC);
}

int a20_sysv_sem_txn_pid(void *context)
{
    (void)context;
    task_t *task = proc_current();
    return task ? task->pid : 0;
}

unsigned int a20_sysv_sem_txn_uid(void *context)
{
    (void)context;
    sec_cred_t *sc = task_cred_snapshot(proc_current());
    return sc ? (unsigned int)sc->v.euid : (unsigned int)-1;
}

unsigned int a20_sysv_sem_txn_gid(void *context)
{
    (void)context;
    sec_cred_t *sc = task_cred_snapshot(proc_current());
    return sc ? (unsigned int)sc->v.egid : (unsigned int)-1;
}

int a20_sysv_sem_txn_cap(int cap)
{
    return proc_has_cap(proc_current(), cap) ? 1 : 0;
}

void a20_sysv_sem_txn_waitq_init(void *set)
{
    sysv_sem_set_t *entry = set;
    wait_queue_init(&entry->waiters);
}

bool a20_sysv_sem_txn_signal_pending(void *context)
{
    (void)context;
    return signal_task_has_unblocked(proc_current());
}

uint64_t a20_sysv_sem_txn_now(void *context)
{
    (void)context;
    return timer_get_ticks();
}

int a20_sysv_sem_txn_copy_from_user(void *context, void *dst,
                                    const void *src, size_t len)
{
    (void)context;
    return copy_from_user(dst, src, len);
}

int a20_sysv_sem_txn_copy_to_user(void *context, void *dst,
                                  const void *src, size_t len)
{
    (void)context;
    return copy_to_user(dst, src, len);
}

void *a20_sysv_sem_txn_wait_prepare(void *context, uint64_t deadline)
{
    sysv_sem_waiter_t *waiter = context;
    if (!waiter)
        return NULL;
    memset(waiter, 0, sizeof(*waiter));
    waiter->token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
    if (!waiter->token.task)
        return NULL;
    return waiter;
}

bool a20_sysv_sem_txn_wait_link(void *context, void *opaque, void *set_opaque)
{
    (void)context;
    sysv_sem_waiter_t *waiter = opaque;
    sysv_sem_set_t *set = set_opaque;
    bool linked = wait_queue_link(&set->waiters, &waiter->entry,
                                  waiter->token, 0);
    waiter->queue = linked ? &set->waiters : NULL;
    return linked;
}

void a20_sysv_sem_txn_wait_finish(void *opaque, bool linked, bool commit)
{
    sysv_sem_waiter_t *waiter = opaque;
    if (commit && linked)
        (void)proc_park_commit(waiter->token);
    else
        (void)proc_park_cancel(waiter->token);
    if (linked && waiter->queue)
        wait_queue_unlink(waiter->queue, &waiter->entry);
    proc_park_finish(waiter->token);
}

void a20_sysv_sem_txn_wake(void *context, void *set_opaque)
{
    (void)context;
    sysv_sem_set_t *set = set_opaque;
    wait_queue_wake_all(&set->waiters, 0, PROC_WAKE_EVENT);
}


int sysv_sem_get(int key, int nsems, int semflg)
{
    task_t *cur = proc_current();
    if (cur && !task_cred_snapshot(cur))
        return -EACCES;
    return a20_sysv_sem_get_txn(g_sem, SYSV_SEM_MAX, NULL, key, nsems, semflg);
}

int sysv_sem_control(int semid, int semnum, int cmd, void *arg)
{
    return a20_sysv_sem_control_txn(g_sem, SYSV_SEM_MAX, NULL, semid, semnum, cmd, arg);
}
int sysv_sem_timedop(int semid, const void *sops, size_t nsops, uint64_t deadline)
{
    sysv_sem_waiter_t waiter = {0};
    return a20_sysv_sem_timedop_txn(g_sem, SYSV_SEM_MAX, &waiter, semid,
                                    sops, nsops, deadline);
}

int sysv_sem_op(int semid, const void *sops, size_t nsops)
{
    return sysv_sem_timedop(semid, sops, nsops, 0);
}

int sysv_sem_count(void)
{
    int n = 0;
    uint64_t flags = spin_lock_irqsave(&g_sem_lock);
    for (int i = 0; i < SYSV_SEM_MAX; i++)
        if (g_sem[i].used && g_sem[i].namespace_ino == resource_ns_ino(PROCNS_IPC))
            n++;
    spin_unlock_irqrestore(&g_sem_lock, flags);
    return n;
}

void sysv_sem_namespace_destroy(uint64_t ino)
{
    uint64_t irq = spin_lock_irqsave(&g_sem_lock);
    for (int i = 0; i < SYSV_SEM_MAX; i++) {
        if (!g_sem[i].used || g_sem[i].namespace_ino != ino) continue;
        wait_queue_wake_all(&g_sem[i].waiters, 0, PROC_WAKE_EVENT);
        memset(&g_sem[i], 0, sizeof(g_sem[i]));
    }
    spin_unlock_irqrestore(&g_sem_lock, irq);
}
