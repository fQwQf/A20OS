#include "proc/resource_ns.h"
#include "ipc/sysv_msg.h"

#include "core/consts.h"
#include "core/lock.h"
#include "core/string.h"
#include "core/sync.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

/*
 * SysV message queues.
 *
 * Reply layout for IPC_STAT/MSG_STAT, matching musl and glibc `struct
 * msqid_ds` on LP64 (48 + 8*6 + 4 + 4 + 8*2 = 120 bytes):
 *   struct ipc_perm msg_perm;    // 48  key(4) uid(4) gid(4) cuid(4) cgid(4)
 *                               //     mode(4) seq(4) pad(4) unused1(8) unused2(8)
 *   time_t msg_stime;            // 48
 *   time_t msg_rtime;            // 56
 *   time_t msg_ctime;            // 64
 *   unsigned long msg_cbytes;    // 72
 *   msgqnum_t msg_qnum;          // 80  int in musl, so 4 bytes of pad follow
 *   msglen_t msg_qbytes;         // 88
 *   pid_t msg_lspid;             // 96
 *   pid_t msg_lrpid;             // 100
 *   unsigned long __unused[2];   // 104
 *                              => 120 bytes total
 *
 * The trailing msg_lspid/msg_lrpid/__unused belong to the userspace layout and
 * have to be written, or at minimum explicitly zeroed: a short reply does not
 * fail, it just leaves those fields holding whatever the caller's buffer
 * already contained, so the bug is invisible from the kernel side.
 */

#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_NOWAIT  04000
#define IPC_64_BIT  0x100
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define IPC_INFO    3

#define MSG_STAT    11
#define MSG_INFO    12
#define MSG_STAT_ANY 13

#define MSG_NOERROR 010000
#define MSG_MAX     8192
#define MSG_QBYTES  16384

#define SYSV_MSG_MAX 32

typedef struct {
    int key;
    unsigned int uid;
    unsigned int gid;
    unsigned int cuid;
    unsigned int cgid;
    unsigned int mode;
    int seq;
    unsigned int pad;
    unsigned long unused1;
    unsigned long unused2;
} sysv_ipc_perm64_t;

/* Userspace-visible reply for IPC_STAT/MSG_STAT.  qnum is held in an
 * 8-byte slot rather than an int so that the struct matches musl's
 * int-plus-4-bytes-of-padding at offset 80 without depending on how the
 * compiler happens to pad it.
 *
 * The size check is LP64-only, and deliberately so.  On ILP32 this struct
 * does not describe the native ABI: it carries the IPC64 perm (with 4-byte
 * unsigned long fields) and native-width long timestamps, which works out to
 * 80 bytes.  musl's ILP32 struct msqid_ds is 112 bytes, because it uses a
 * native-width struct ipc_perm (36 bytes, with two 4-byte long pads) and a
 * 64-bit time_t (_Int64) even on riscv32.  The two layouts disagree, so an
 * ILP32 MSG_STAT must not be answered with this struct: the reply would be
 * read at the wrong offsets.  The STAT handlers report -EOPNOTSUPP there
 * instead, which is the honest answer for an ABI that is not implemented. */
typedef struct {
    sysv_ipc_perm64_t msg_perm;
    long stime, rtime, ctime;
    unsigned long cbytes;
    unsigned long qnum;
    unsigned long qbytes;
    int lspid, lrpid;
    unsigned long unused[2];
} sysv_msqid_ds_t;

#ifdef CONFIG_64BIT
STATIC_ASSERT(sizeof(sysv_msqid_ds_t) == 120, msqid_ds_matches_libc);
#define SYSV_MSQID_DS_SUPPORTED 1
#endif

/* Kernel-side message node. */
typedef struct sysv_msg_node {
    struct sysv_msg_node *next;
    int64_t type;
    size_t  size;
    char    data[];
} sysv_msg_node_t;

typedef struct {
    int used;
    uint64_t namespace_ino;
    int key;
    sysv_ipc_perm64_t perm;
    uint64_t stime;
    uint64_t rtime;
    uint64_t ctime;
    size_t cbytes;
    size_t qnum;
    size_t qbytes;
    int lspid;
    int lrpid;
    sysv_msg_node_t *head;
    sysv_msg_node_t *tail;
    wait_queue_t recv_wq;
    wait_queue_t send_wq;
} sysv_msg_queue_t;

static sysv_msg_queue_t g_msg[SYSV_MSG_MAX];
static spinlock_t g_msg_lock = SPINLOCK_INIT;




STATIC_ASSERT(__builtin_offsetof(sysv_msg_node_t, type) == 8, sysv_msg_rust_node_type);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_node_t, size) == 16, sysv_msg_rust_node_size);
STATIC_ASSERT(sizeof(sysv_msg_node_t) == 24, sysv_msg_rust_node_layout);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, perm) == (sizeof(void *) == 8 ? 24 : 20), sysv_msg_rust_perm);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, stime) == (sizeof(void *) == 8 ? 72 : 64), sysv_msg_rust_stime);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, cbytes) == (sizeof(void *) == 8 ? 96 : 88), sysv_msg_rust_cbytes);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, qnum) == (sizeof(void *) == 8 ? 104 : 92), sysv_msg_rust_qnum);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, qbytes) == (sizeof(void *) == 8 ? 112 : 96), sysv_msg_rust_qbytes);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, lspid) == (sizeof(void *) == 8 ? 120 : 100), sysv_msg_rust_lspid);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, head) == (sizeof(void *) == 8 ? 128 : 108), sysv_msg_rust_head);
STATIC_ASSERT(__builtin_offsetof(sysv_msg_queue_t, tail) == (sizeof(void *) == 8 ? 136 : 112), sysv_msg_rust_tail);
STATIC_ASSERT(sizeof(sysv_msg_queue_t) == (sizeof(void *) == 8 ? 336 : 264), sysv_msg_rust_queue_size);

int a20_sysv_msg_send_txn(void *queues, size_t count, void *context, int msqid,
                          const void *msgp, size_t msgsz, int msgflg);
int64_t a20_sysv_msg_receive_txn(void *queues, size_t count, void *context,
                                 int msqid, void *msgp, size_t msgsz,
                                 int64_t msgtyp, int msgflg);
void a20_sysv_msg_remove_locked(void *context, void *queue);
int a20_sysv_msg_get_txn(void *queues, size_t count, void *context, int key, int msgflg);
int a20_sysv_msg_control_txn(void *queues, size_t count, void *context,
                             int msqid, int cmd, void *arg);

typedef struct {
    proc_wait_token_t token;
    wait_queue_entry_t entry;
    wait_queue_t *queue;
} sysv_msg_waiter_t;

uint64_t a20_sysv_msg_txn_lock(void *context)
{
    (void)context;
    return spin_lock_irqsave(&g_msg_lock);
}

void a20_sysv_msg_txn_unlock(void *context, uint64_t flags)
{
    (void)context;
    spin_unlock_irqrestore(&g_msg_lock, flags);
}

uint64_t a20_sysv_msg_txn_namespace(void *context)
{
    (void)context;
    return resource_ns_ino(PROCNS_IPC);
}

int a20_sysv_msg_txn_pid(void *context)
{
    (void)context;
    task_t *task = proc_current();
    return task ? task->pid : 0;
}

unsigned int a20_sysv_msg_txn_uid(void *context)
{
    (void)context;
    sec_cred_t *sc = task_cred_snapshot(proc_current());
    return sc ? (unsigned int)sc->v.euid : (unsigned int)-1;
}

unsigned int a20_sysv_msg_txn_gid(void *context)
{
    (void)context;
    sec_cred_t *sc = task_cred_snapshot(proc_current());
    return sc ? (unsigned int)sc->v.egid : (unsigned int)-1;
}

int a20_sysv_msg_txn_cap(int cap)
{
    return proc_has_cap(proc_current(), cap) ? 1 : 0;
}

void a20_sysv_msg_queue_init(void *queue_opaque)
{
    sysv_msg_queue_t *queue = queue_opaque;
    memset(queue, 0, sizeof(*queue));
    wait_queue_init(&queue->recv_wq);
    wait_queue_init(&queue->send_wq);
}

int a20_sysv_msg_copy_from_user(void *context, void *dst, const void *src, size_t len)
{
    (void)context;
    return copy_from_user(dst, src, len);
}

int a20_sysv_msg_copy_to_user(void *context, void *dst, const void *src, size_t len)
{
    (void)context;
    return copy_to_user(dst, src, len);
}

uint64_t a20_sysv_msg_txn_now(void *context)
{
    (void)context;
    return timer_get_ticks();
}

int a20_sysv_msg_read_type(void *context, const void *msgp, int64_t *type)
{
    (void)context;
    return copy_from_user(type, msgp, sizeof(*type));
}

void *a20_sysv_msg_message_alloc(void *context, const void *msgp,
                                 size_t msgsz, int *status)
{
    (void)context;
    sysv_msg_node_t *node = kmalloc(sizeof(*node) + msgsz);
    if (!node) {
        *status = -ENOMEM;
        return NULL;
    }
    if (msgsz > 0 && copy_from_user(node->data,
                                    (const char *)msgp + sizeof(int64_t),
                                    msgsz) < 0) {
        kfree(node);
        *status = -EFAULT;
        return NULL;
    }
    return node;
}

void a20_sysv_msg_message_free(void *context, void *opaque)
{
    (void)context;
    kfree(opaque);
}

int a20_sysv_msg_message_copy_out(void *context, void *opaque, void *msgp,
                                  size_t len)
{
    (void)context;
    sysv_msg_node_t *node = opaque;
    int64_t type = node->type;
    if (copy_to_user(msgp, &type, sizeof(type)) < 0)
        return -EFAULT;
    if (len > 0 && copy_to_user((char *)msgp + sizeof(type), node->data, len) < 0)
        return -EFAULT;
    return 0;
}

void *a20_sysv_msg_wait_prepare(void *context)
{
    sysv_msg_waiter_t *waiter = context;
    if (!waiter)
        return NULL;
    memset(waiter, 0, sizeof(*waiter));
    waiter->token = proc_park_prepare(PROC_WAIT_INTERRUPTIBLE, 0);
    if (!waiter->token.task)
        return NULL;
    return waiter;
}

bool a20_sysv_msg_wait_link(void *context, void *opaque, void *queue_opaque,
                            bool send)
{
    (void)context;
    sysv_msg_waiter_t *waiter = opaque;
    sysv_msg_queue_t *queue = queue_opaque;
    wait_queue_t *wq = send ? &queue->send_wq : &queue->recv_wq;
    bool linked = wait_queue_link(wq, &waiter->entry, waiter->token, 0);
    waiter->queue = linked ? wq : NULL;
    return linked;
}

bool a20_sysv_msg_wait_finish(void *opaque, bool linked, bool commit)
{
    sysv_msg_waiter_t *waiter = opaque;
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

void a20_sysv_msg_wake(void *context, void *queue_opaque, bool send, bool all)
{
    (void)context;
    sysv_msg_queue_t *queue = queue_opaque;
    wait_queue_t *wq = send ? &queue->send_wq : &queue->recv_wq;
    if (all)
        wait_queue_wake_all(wq, 0, PROC_WAKE_EVENT);
    else
        wait_queue_wake_one(wq, 0, PROC_WAKE_EVENT);
}

void a20_sysv_msg_queue_reset(void *context, void *queue_opaque)
{
    (void)context;
    sysv_msg_queue_t *queue = queue_opaque;
    memset(queue, 0, sizeof(*queue));
}

int sysv_msg_get(int key, int msgflg)
{
    task_t *cur = proc_current();
    if (cur && !task_cred_snapshot(cur))
        return -EACCES;
    return a20_sysv_msg_get_txn(g_msg, SYSV_MSG_MAX, NULL, key, msgflg);
}

int sysv_msg_send(int msqid, const void *msgp, size_t msgsz, int msgflg)
{
    sysv_msg_waiter_t waiter = {0};
    return a20_sysv_msg_send_txn(g_msg, SYSV_MSG_MAX, &waiter, msqid, msgp,
                                 msgsz, msgflg);
}

long sysv_msg_recv(int msqid, void *msgp, size_t msgsz, int64_t msgtyp,
                   int msgflg)
{
    sysv_msg_waiter_t waiter = {0};
    return (long)a20_sysv_msg_receive_txn(g_msg, SYSV_MSG_MAX, &waiter, msqid,
                                          msgp, msgsz, msgtyp, msgflg);
}

int sysv_msg_control(int msqid, int cmd, void *arg)
{
    return a20_sysv_msg_control_txn(g_msg, SYSV_MSG_MAX, NULL, msqid, cmd, arg);
}

int sysv_msg_count(void)
{
    int n = 0;
    uint64_t flags = spin_lock_irqsave(&g_msg_lock);
    for (int i = 0; i < SYSV_MSG_MAX; i++)
        if ((g_msg[i].used & 3) == 1 && g_msg[i].namespace_ino == resource_ns_ino(PROCNS_IPC))
            n++;
    spin_unlock_irqrestore(&g_msg_lock, flags);
    return n;
}

void sysv_msg_namespace_destroy(uint64_t ino)
{
    uint64_t irq = spin_lock_irqsave(&g_msg_lock);
    for (int i = 0; i < SYSV_MSG_MAX; i++) {
        sysv_msg_queue_t *q = &g_msg[i];
        if ((q->used & 3) != 1 || q->namespace_ino != ino) continue;
        a20_sysv_msg_remove_locked(NULL, q);
    }
    spin_unlock_irqrestore(&g_msg_lock, irq);
}
