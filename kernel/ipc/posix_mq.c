#include "proc/resource_ns.h"
#include "ipc/posix_mq.h"

#include "core/consts.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "proc/signal.h"
#include "sys/usercopy.h"

/*
 * POSIX message queues.
 *
 * Linux exposes mq_* as fds: mq_open() returns an fd backed by a mqueuefs
 * inode.  A20OS keeps the descriptor as a small integer in a per-task table
 * (the "mqd"), which the ABI layer maps to/from the fd number so userland
 * sees normal fd semantics.  The core here owns queue objects, attributes,
 * message storage and the park/wake blocking protocol.
 */

#define MQ_MAX_QUEUES 64
#define MQ_DEFAULT_MAXMSG 10
#define MQ_DEFAULT_MSGSIZE 8192
#define MQ_MAX_MSGSIZE     8192
#define MQ_PRIO_MAX        32

#define MQ_O_ACCMODE 3
#define MQ_O_NONBLOCK 0x800
#define MQ_O_CLOEXEC 0x80000

typedef struct mq_message {
    struct mq_message *next;
    unsigned prio;
    size_t size;
    char data[];
} mq_message_t;

typedef struct mq_queue {
    int used;
    uint64_t namespace_ino;
    char name[MQ_NAME_MAX];
    int64_t mq_flags;
    int64_t mq_maxmsg;
    int64_t mq_msgsize;
    int64_t mq_curmsgs;
    mq_message_t *head;
    mq_message_t *tail;
    int unlinked;
    int refcount;          /* open descriptor count */
    uint64_t notify_sig;
    int notify_pid;
    int notify_pending;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    wait_queue_t send_wq;
    wait_queue_t recv_wq;
    spinlock_t lock;
} mq_queue_t;

static mq_queue_t g_mq[MQ_MAX_QUEUES];
static spinlock_t g_mq_lock = SPINLOCK_INIT;

/* Per-task descriptor table (mqd -> queue pointer). */
#define MQ_MAX_DESCS 256
static mq_queue_t *g_mq_desc[MQ_MAX_DESCS];
static int g_mq_desc_nonblock[MQ_MAX_DESCS];
/* O_RDONLY/O_WRONLY/O_RDWR the descriptor was opened with.  The queue's mode
 * bits only answer "may this process use the queue at all"; they do not grant
 * send on an O_RDONLY descriptor or receive on an O_WRONLY one. */
static int g_mq_desc_accmode[MQ_MAX_DESCS];
static spinlock_t g_mq_desc_lock = SPINLOCK_INIT;

int a20_posix_mq_notify_txn(void *context, int mqd, const unsigned char *sigevent);
int a20_posix_mq_open_txn(void *queues, size_t count, void *context,
                          const char *name, int oflag, int mode,
                          const mq_attr_kern_t *attr);
int a20_posix_mq_unlink_txn(void *queues, size_t count, void *context, const char *name);
int a20_posix_mq_getsetattr_txn(void *context, int mqd,
                                const mq_attr_kern_t *newattr,
                                mq_attr_kern_t *oldattr);
int a20_posix_mq_close_txn(void *context, int mqd);
void a20_posix_mq_namespace_destroy_txn(void *queues, size_t count,
                                        void *context, uint64_t ino);


static int mq_alloc_descriptor(mq_queue_t *q, int nonblock, int accmode)
{
    uint64_t flags = spin_lock_irqsave(&g_mq_desc_lock);
    for (int i = 0; i < MQ_MAX_DESCS; i++) {
        if (!g_mq_desc[i]) {
            g_mq_desc[i] = q;
            g_mq_desc_nonblock[i] = nonblock;
            g_mq_desc_accmode[i] = accmode & MQ_O_ACCMODE;
            spin_unlock_irqrestore(&g_mq_desc_lock, flags);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_mq_desc_lock, flags);
    return -EMFILE;
}

void a20_posix_mq_queue_reset(void *context, void *queue_opaque)
{
    (void)context;
    mq_queue_t *q = queue_opaque;
    memset(q, 0, sizeof(*q));
    wait_queue_init(&q->send_wq);
    wait_queue_init(&q->recv_wq);
    spin_init(&q->lock);
}

int a20_posix_mq_desc_install(void *context, void *queue, int nonblock, int accmode)
{
    (void)context;
    return mq_alloc_descriptor(queue, nonblock, accmode);
}

void *a20_posix_mq_desc_take(void *context, int mqd)
{
    (void)context;
    if (mqd < 0 || mqd >= MQ_MAX_DESCS) return NULL;
    uint64_t flags = spin_lock_irqsave(&g_mq_desc_lock);
    mq_queue_t *q = g_mq_desc[mqd];
    g_mq_desc[mqd] = NULL;
    g_mq_desc_nonblock[mqd] = 0;
    g_mq_desc_accmode[mqd] = -1;
    spin_unlock_irqrestore(&g_mq_desc_lock, flags);
    return q;
}

void *a20_posix_mq_desc_snapshot(void *context, int mqd, int *nonblock)
{
    (void)context;
    if (mqd < 0 || mqd >= MQ_MAX_DESCS) return NULL;
    uint64_t flags = spin_lock_irqsave(&g_mq_desc_lock);
    mq_queue_t *q = g_mq_desc[mqd];
    if (nonblock) *nonblock = q ? g_mq_desc_nonblock[mqd] : 0;
    spin_unlock_irqrestore(&g_mq_desc_lock, flags);
    return q;
}

int a20_posix_mq_desc_accmode(void *context, int mqd)
{
    (void)context;
    if (mqd < 0 || mqd >= MQ_MAX_DESCS) return -EBADF;
    uint64_t flags = spin_lock_irqsave(&g_mq_desc_lock);
    int accmode = g_mq_desc[mqd] ? g_mq_desc_accmode[mqd] : -1;
    spin_unlock_irqrestore(&g_mq_desc_lock, flags);
    return accmode;
}

int a20_posix_mq_desc_set_nonblock(void *context, int mqd, void *queue, int value)
{
    (void)context;
    if (mqd < 0 || mqd >= MQ_MAX_DESCS) return -EBADF;
    uint64_t flags = spin_lock_irqsave(&g_mq_desc_lock);
    if (g_mq_desc[mqd] != queue) {
        spin_unlock_irqrestore(&g_mq_desc_lock, flags);
        return -EBADF;
    }
    g_mq_desc_nonblock[mqd] = value;
    spin_unlock_irqrestore(&g_mq_desc_lock, flags);
    return 0;
}

uint64_t a20_posix_mq_namespace(void *context)
{
    (void)context;
    return resource_ns_ino(PROCNS_IPC);
}

int a20_posix_mq_pid(void *context)
{
    (void)context;
    task_t *task = proc_current();
    return task ? task->pid : 0;
}

void a20_posix_mq_creds(uint32_t *uid, uint32_t *gid)
{
    sec_cred_t *sc = task_cred_snapshot(proc_current());
    if (uid) *uid = sc ? (uint32_t)sc->v.euid : (uint32_t)-1;
    if (gid) *gid = sc ? (uint32_t)sc->v.egid : (uint32_t)-1;
}

int a20_posix_mq_cap(int cap)
{
    return proc_has_cap(proc_current(), cap) ? 1 : 0;
}

static mq_queue_t *mq_desc_get(int mqd)
{
    if (mqd < 0 || mqd >= MQ_MAX_DESCS)
        return NULL;
    return g_mq_desc[mqd];
}

static int mq_desc_nonblock(int mqd)
{
    if (mqd < 0 || mqd >= MQ_MAX_DESCS)
        return 0;
    uint64_t flags = spin_lock_irqsave(&g_mq_desc_lock);
    int nonblock = g_mq_desc[mqd] ? g_mq_desc_nonblock[mqd] : 0;
    spin_unlock_irqrestore(&g_mq_desc_lock, flags);
    return nonblock;
}

int posix_mq_open(const char *name, int oflag, int mode,
                  const mq_attr_kern_t *attr)
{
    (void)mode;
    task_t *cur = proc_current();
    if (cur && !task_cred_snapshot(cur))
        return -EACCES;
    return a20_posix_mq_open_txn(g_mq, MQ_MAX_QUEUES, NULL, name, oflag, mode, attr);
}

int posix_mq_unlink(const char *name)
{
    return a20_posix_mq_unlink_txn(g_mq, MQ_MAX_QUEUES, NULL, name);
}

int posix_mq_getsetattr(int mqd, const mq_attr_kern_t *newattr,
                        mq_attr_kern_t *oldattr)
{
    return a20_posix_mq_getsetattr_txn(NULL, mqd, newattr, oldattr);
}

int posix_mq_notify(int mqd, const void *sigevent)
{
    unsigned char ev[24];
    if (sigevent && copy_from_user(ev, sigevent, sizeof(ev)) < 0)
        return -EFAULT;
    return a20_posix_mq_notify_txn(NULL, mqd, sigevent ? ev : NULL);
}

STATIC_ASSERT(__builtin_offsetof(mq_message_t, prio) == (sizeof(void *) == 8 ? 8 : 4), posix_mq_rust_message_prio);
STATIC_ASSERT(__builtin_offsetof(mq_message_t, size) == (sizeof(void *) == 8 ? 16 : 8), posix_mq_rust_message_size);
STATIC_ASSERT(sizeof(mq_message_t) == (sizeof(void *) == 8 ? 24 : 12), posix_mq_rust_message_layout);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, mq_flags) == 272, posix_mq_rust_flags);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, head) == 304, posix_mq_rust_head);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, tail) == (sizeof(void *) == 8 ? 312 : 308), posix_mq_rust_tail);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, unlinked) == (sizeof(void *) == 8 ? 320 : 312), posix_mq_rust_unlinked);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, notify_sig) == (sizeof(void *) == 8 ? 328 : 320), posix_mq_rust_notify_sig);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, notify_pid) == (sizeof(void *) == 8 ? 336 : 328), posix_mq_rust_notify_pid);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, notify_pending) == (sizeof(void *) == 8 ? 340 : 332), posix_mq_rust_notify_pending);
STATIC_ASSERT(__builtin_offsetof(mq_queue_t, send_wq) == (sizeof(void *) == 8 ? 360 : 352), posix_mq_rust_mechanisms);
STATIC_ASSERT(sizeof(mq_queue_t) == (sizeof(void *) == 8 ? 632 : 552), posix_mq_rust_queue_layout);

int a20_posix_mq_send_txn(void *context, int mqd, const void *msg,
                          size_t msg_len, unsigned prio, uint64_t deadline);
int64_t a20_posix_mq_receive_txn(void *context, int mqd, void *msg,
                                 size_t msg_len, unsigned *prio,
                                 uint64_t deadline);
int a20_posix_mq_open_txn(void *queues, size_t count, void *context,
                          const char *name, int oflag, int mode,
                          const mq_attr_kern_t *attr);
int a20_posix_mq_unlink_txn(void *queues, size_t count, void *context, const char *name);
int a20_posix_mq_getsetattr_txn(void *context, int mqd,
                                const mq_attr_kern_t *newattr,
                                mq_attr_kern_t *oldattr);
int a20_posix_mq_close_txn(void *context, int mqd);
int a20_posix_mq_notify_txn(void *context, int mqd, const unsigned char *sigevent);
void a20_posix_mq_namespace_destroy_txn(void *queues, size_t count,
                                        void *context, uint64_t ino);

typedef struct {
    proc_wait_token_t token;
    wait_queue_entry_t entry;
    wait_queue_t *queue;
} posix_mq_waiter_t;

void *a20_posix_mq_desc_get(void *context, int mqd)
{
    (void)context;
    return mq_desc_get(mqd);
}

int a20_posix_mq_desc_nonblock(void *context, int mqd)
{
    (void)context;
    return mq_desc_nonblock(mqd);
}

uint64_t a20_posix_mq_txn_lock(void *context)
{
    (void)context;
    return spin_lock_irqsave(&g_mq_lock);
}

void a20_posix_mq_txn_unlock(void *context, uint64_t flags)
{
    (void)context;
    spin_unlock_irqrestore(&g_mq_lock, flags);
}

uint64_t a20_posix_mq_txn_now(void *context)
{
    (void)context;
    return timer_get_ticks();
}

void *a20_posix_mq_message_alloc(void *context, const void *msg,
                                 size_t msg_len, unsigned prio)
{
    (void)context;
    mq_message_t *node = kmalloc(sizeof(*node) + msg_len);
    if (!node)
        return NULL;
    node->next = NULL;
    node->prio = prio;
    node->size = msg_len;
    if (msg_len > 0)
        memcpy(node->data, msg, msg_len);
    return node;
}

void a20_posix_mq_message_free(void *context, void *opaque)
{
    (void)context;
    kfree(opaque);
}

void a20_posix_mq_message_copy_out(void *context, void *opaque, void *msg,
                                   size_t msg_len, unsigned *prio)
{
    (void)context;
    (void)msg_len;
    mq_message_t *node = opaque;
    if (node->size > 0)
        memcpy(msg, node->data, node->size);
    if (prio)
        *prio = node->prio;
}

void *a20_posix_mq_wait_prepare(void *context, uint64_t deadline)
{
    posix_mq_waiter_t *waiter = context;
    if (!waiter)
        return NULL;
    memset(waiter, 0, sizeof(*waiter));
    waiter->token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, deadline);
    if (!waiter->token.task)
        return NULL;
    return waiter;
}

bool a20_posix_mq_wait_link(void *context, void *opaque, void *queue_opaque,
                            bool send)
{
    (void)context;
    posix_mq_waiter_t *waiter = opaque;
    mq_queue_t *queue = queue_opaque;
    wait_queue_t *wq = send ? &queue->send_wq : &queue->recv_wq;
    bool linked = wait_queue_link(wq, &waiter->entry, waiter->token, 0);
    waiter->queue = linked ? wq : NULL;
    return linked;
}

bool a20_posix_mq_wait_finish(void *opaque, bool linked, bool commit)
{
    posix_mq_waiter_t *waiter = opaque;
    proc_wake_reason_t reason;
    if (commit && linked)
        reason = proc_park_commit(waiter->token);
    else {
        (void)proc_park_cancel(waiter->token);
        reason = PROC_WAKE_CANCEL;
    }
    if (linked && waiter->queue)
        wait_queue_unlink(waiter->queue, &waiter->entry);
    proc_park_finish(waiter->token);
    bool interrupted = proc_wake_reason_is_task_interrupt(reason);
    return interrupted;
}

void a20_posix_mq_wake(void *context, void *queue_opaque, bool send)
{
    (void)context;
    mq_queue_t *queue = queue_opaque;
    wait_queue_wake_all(send ? &queue->send_wq : &queue->recv_wq,
                        0, PROC_WAKE_EVENT);
}

void a20_posix_mq_signal(void *context, int pid, int signo)
{
    (void)context;
    signal_send(pid, signo);
}

int posix_mq_timedsend(int mqd, const char *msg, size_t msg_len,
                       unsigned prio, uint64_t deadline)
{
    posix_mq_waiter_t waiter = {0};
    return a20_posix_mq_send_txn(&waiter, mqd, msg, msg_len, prio, deadline);
}

long posix_mq_timedreceive(int mqd, char *msg, size_t msg_len,
                           unsigned *prio, uint64_t deadline)
{
    posix_mq_waiter_t waiter = {0};
    return (long)a20_posix_mq_receive_txn(&waiter, mqd, msg, msg_len, prio,
                                          deadline);
}

int posix_mq_close(int mqd)
{
    return a20_posix_mq_close_txn(NULL, mqd);
}

void posix_mq_release_task(struct task_t *t)
{
    (void)t;
    /* Descriptors are kernel-global (mqd), not per-task; the fd-close path
     * in the ABI layer calls posix_mq_close when the mq fd is closed.  There
     * is no per-task descriptor storage to release here. */
}

void posix_mq_namespace_destroy(uint64_t ino)
{
    a20_posix_mq_namespace_destroy_txn(g_mq, MQ_MAX_QUEUES, NULL, ino);
}
