/*
 * A20OS core — internal IPC subsystem and object model.
 *
 * Ownership principle (docs/zh/architecture.md): the internal kernel
 * implementation (kernel/ipc, kernel/proc, kernel/mm, kernel/drivers)
 * is self-contained and exposes its API here; the ABI layers
 * (kernel/abi/native, kernel/abi/linux) are thin wrappers that call into
 * it.  This header must NOT include anything under abi/.
 */
#ifndef _IPC_IPC_H
#define _IPC_IPC_H

#include <stdint.h>
#include "core/types.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "core/sync.h"

/* ---- Object model (docs/zh/native-abi/03-handle.md) ---- */

typedef uint32_t a20_handle_t;   /* process-local handle index */
typedef uint64_t a20_rights_t;   /* capability rights bitmask */

#define A20_HANDLE_NULL  ((a20_handle_t)0xFFFFFFFF)

typedef enum a20_object_type {
    A20_OBJ_INVALID          = 0,
    A20_OBJ_TASK             = 1,
    A20_OBJ_THREAD           = 2,
    A20_OBJ_FILE             = 3,
    A20_OBJ_DIRECTORY        = 4,
    A20_OBJ_SOCKET           = 5,
    A20_OBJ_PIPE_ENDPOINT    = 6,
    A20_OBJ_CHANNEL_ENDPOINT = 7,
    A20_OBJ_EVENT_QUEUE      = 8,
    A20_OBJ_TIMER            = 9,
    A20_OBJ_MEMORY           = 10,  /* shared memory (shm) */
    A20_OBJ_DEVICE           = 11,
    A20_OBJ_NAMESPACE        = 12,
    A20_OBJ_DEBUG            = 13,
    A20_OBJ_EXT_PROG         = 14,
    A20_OBJ_PAGER            = 15,  /* user-space pager (docs/zh/native-abi/09) */
    A20_OBJ_MONITOR          = 16,  /* perf-style counter object */
    A20_OBJ_VMAR             = 17,  /* address-region reservation node */
    A20_OBJ_HYP_VM           = 18,
    A20_OBJ_HYP_VCPU         = 19,
    /* Capability-bound device handle from device_open(); distinct from the
     * legacy A20_OBJ_DEVICE vfile handle for a /dev node. */
    A20_OBJ_DEVICE_CAP       = 20,
} a20_object_type_t;

/* 15 capability rights bits (docs/zh/native-abi/06-security.md §1, plus
 * A20_RIGHT_CLUSTER_ADMIN from docs/zh/cluster/01-abi.md §3) */
#define A20_RIGHT_READ       (1ull << 0)
#define A20_RIGHT_WRITE      (1ull << 1)
#define A20_RIGHT_EXEC       (1ull << 2)
#define A20_RIGHT_STAT       (1ull << 3)
#define A20_RIGHT_SEEK       (1ull << 4)
#define A20_RIGHT_DUP        (1ull << 5)
#define A20_RIGHT_TRANSFER   (1ull << 6)
#define A20_RIGHT_MAP        (1ull << 7)
#define A20_RIGHT_WAIT       (1ull << 8)
#define A20_RIGHT_CONNECT    (1ull << 9)
#define A20_RIGHT_ACCEPT     (1ull << 10)
#define A20_RIGHT_CONTROL    (1ull << 11)
#define A20_RIGHT_ADMIN      (1ull << 12)
#define A20_RIGHT_SIGNAL     (1ull << 13)
/* Cluster administration: cluster_set_self / cluster_route / cluster_export
 * (docs/zh/cluster/01-abi.md §3). A plain cluster_connect does not need it. */
#define A20_RIGHT_CLUSTER_ADMIN (1ull << 14)

#define A20_RIGHTS_ALL  (A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_EXEC | \
                         A20_RIGHT_STAT | A20_RIGHT_SEEK | A20_RIGHT_DUP | \
                         A20_RIGHT_TRANSFER | A20_RIGHT_MAP | A20_RIGHT_WAIT | \
                         A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT | A20_RIGHT_CONTROL | \
                         A20_RIGHT_ADMIN | A20_RIGHT_SIGNAL | \
                         A20_RIGHT_CLUSTER_ADMIN)

#define A20_RIGHTS_NONE ((a20_rights_t)0)

/* ---- Internal status codes (docs/zh/native-abi/02-errors.md) ---- */

#define A20_OK                       0
#define A20_ERR_PERM                 1
#define A20_ERR_NO_ENTRY             2
#define A20_ERR_INTERRUPTED          3
#define A20_ERR_IO                   4
#define A20_ERR_BAD_HANDLE           5
#define A20_ERR_NO_MEMORY            6
#define A20_ERR_ACCESS               7
#define A20_ERR_FAULT                8
#define A20_ERR_BUSY                 9
#define A20_ERR_EXISTS               10
#define A20_ERR_NOT_SUPPORTED        11
#define A20_ERR_INVALID_ARGUMENT     12
#define A20_ERR_NO_SPACE             13
#define A20_ERR_NOT_DIR              14
#define A20_ERR_IS_DIR               15
#define A20_ERR_NOT_EMPTY            16
#define A20_ERR_NAME_TOO_LONG        17
#define A20_ERR_WOULD_BLOCK          18
#define A20_ERR_TIMED_OUT            19
#define A20_ERR_CANCELED             20
#define A20_ERR_PROTOCOL             21
#define A20_ERR_NOT_FOUND            24
#define A20_ERR_RANGE                22
#define A20_ERR_TYPE_MISMATCH        23
#define A20_ERR_EXPIRED              25

/* ---- Cluster status codes (docs/zh/cluster/01-abi.md) ----
 * Appended after the 25 codes above; each one has exactly one trigger so a
 * remote failure can be mapped back to a cause without ambiguity. */
#define A20_ERR_NODE_UNREACHABLE     26   /* no route, link DOWN, TTL exhausted, no set_self */
#define A20_ERR_CLUSTER_TIMEOUT      27   /* remote CALL past deadline; link-up timeout */
#define A20_ERR_REMOTE_CLOSED        28   /* peer endpoint closed (remote CLOSE) */
#define A20_ERR_CLUSTER_UNSUPPORTED  29   /* cross-node handle/donate, MCU frag/broadcast, HELLO hash clash */


/* Extended I/O statuses: appended without changing existing ABI values. */
#define A20_ERR_BROKEN_PIPE               30
#define A20_ERR_NOT_SOCKET                31
#define A20_ERR_PROTOCOL_OPTION           32
#define A20_ERR_ADDRESS_IN_USE            33
#define A20_ERR_ADDRESS_NOT_AVAILABLE     34
#define A20_ERR_CONNECTION_REFUSED        35
#define A20_ERR_CONNECTION_RESET          36
#define A20_ERR_NOT_CONNECTED             37
#define A20_ERR_ALREADY_CONNECTED         38
#define A20_ERR_IN_PROGRESS               39
#define A20_ERR_ALREADY_IN_PROGRESS       40
#define A20_ERR_NETWORK_UNREACHABLE       41
#define A20_ERR_HOST_UNREACHABLE          42
#define A20_ERR_MESSAGE_TOO_LARGE         43
#define A20_ERR_ILLEGAL_SEEK              44
#define A20_ERR_NOT_TERMINAL              45
#define A20_ERR_OVERFLOW 46
#define A20_ERR_NO_LOCKS 47
#define A20_ERR_DEADLOCK 48

/* ---- Observable event types (docs/zh/native-abi/05-ipc.md §3.3) ---- */

#define A20_EVENT_READABLE        0u   /* file/socket/pipe: data readable   */
#define A20_EVENT_WRITABLE        1u   /* file/socket/pipe: space writable  */
#define A20_EVENT_ERROR           2u   /* file/socket: I/O error            */
#define A20_EVENT_CLOSED          3u   /* object closed                     */
#define A20_EVENT_CONNECTION      4u   /* socket: new connection arrived    */
#define A20_EVENT_ACCEPT_READY    5u   /* socket: accept would not block    */
#define A20_EVENT_EXPIRED         6u   /* timer: expiry fired               */
#define A20_EVENT_EXITED          7u   /* task/thread: exited               */
#define A20_EVENT_MESSAGE_READY   8u   /* channel: message available        */
#define A20_EVENT_PEER_CLOSED     9u   /* channel: peer endpoint closed     */
#define A20_EVENT_SIGNALED       10u   /* device: irq/signaled (udriver)    */

/* Filesystem watch events (docs/zh/native-abi/09-native-abi-deepening.md §6). */
#define A20_EVENT_FS_CREATE      16u
#define A20_EVENT_FS_DELETE      17u
#define A20_EVENT_FS_MODIFY      18u
#define A20_EVENT_FS_RENAME      19u

#define A20_EVENT_MASK(ev)        (1ull << (ev))

/* Pager page-request message kinds (data0 = vmo byte offset, data1 = 0). */
#define A20_PAGE_REQ_READ        0u
#define A20_PAGE_REQ_WRITE       1u

/* ---- Message flags ---- */

#define A20_MSG_NONBLOCK   (1u << 0)  /* fail with WOULD_BLOCK instead of sleeping */
/* Opt out of per-call private reply routing in channel_call.  The legacy
 * shared-endpoint reply path is kept for protocol tests and callers that
 * intentionally consume stale/shared replies. */
#define A20_MSG_LEGACY_REPLY (1u << 1)

#define A20_TIMEOUT_INFINITE  ((uint64_t)-1)

/* ---- Channel ---- */

#define A20_CH_MAX_DATA    65536
#define A20_CH_MAX_HANDLES 8
#define A20_CH_DEFAULT_CAP 64
#define A20_EVQ_DEFAULT_CAP 256

/* Wait-queue keys: receivers sleep waiting for messages, senders sleep
 * waiting for queue space (key 0 wakes either class). */
#define A20_CH_WAIT_RECV     1
#define A20_CH_WAIT_SEND     2

typedef struct a20_channel_type {
    uint32_t version;
    uint32_t send_handle_types;
    uint32_t recv_handle_types;
    uint32_t max_data_size;
    uint32_t max_handles;
    uint32_t flags;
} a20_channel_type_t;

#define A20_CHAN_TYPE_ORDERED (1u << 0)
#define A20_CHAN_TYPE_STRICT  (1u << 1)
/* Cluster proxy endpoint (docs/zh/cluster/03-kernel-impl.md §1): the peer is
 * off-node, so the cluster ABI maps the typed-channel handle refusal
 * (send_handle_types == 0) to A20_ERR_CLUSTER_UNSUPPORTED instead of
 * A20_ERR_TYPE_MISMATCH.  Set only by kernel/cluster/remote_ep.c. */
#define A20_CHAN_TYPE_REMOTE  (1u << 2)

#define A20_CHAN_TYPE_FILE     (1u << A20_OBJ_FILE)
#define A20_CHAN_TYPE_SOCKET   (1u << A20_OBJ_SOCKET)
#define A20_CHAN_TYPE_CHANNEL  (1u << A20_OBJ_CHANNEL_ENDPOINT)
#define A20_CHAN_TYPE_PIPE     (1u << A20_OBJ_PIPE_ENDPOINT)
#define A20_CHAN_TYPE_EVENTQ   (1u << A20_OBJ_EVENT_QUEUE)
#define A20_CHAN_TYPE_TIMER    (1u << A20_OBJ_TIMER)
#define A20_CHAN_TYPE_SHM      (1u << A20_OBJ_MEMORY)
#define A20_CHAN_TYPE_TASK     (1u << A20_OBJ_TASK)
#define A20_CHAN_TYPE_NS       (1u << A20_OBJ_NAMESPACE)
#define A20_CHAN_TYPE_ANY      0xFFFFFFFF

typedef struct a20_pending_event {
    a20_handle_t   source;
    uint32_t       type;
    uint64_t       events;
    uint64_t       user_data;
    uint64_t       data0, data1, data2;
    char           fs_name[32];   /* FS watch: changed entry name (NUL-padded) */
} a20_pending_event_t;

/* Handle info carried inside a channel message; preserves temporal
 * constraints and the security label so transfer cannot refresh them. */
typedef struct a20_ch_handle_info {
    void           *object;
    uint16_t        type;
    uint16_t        _pad;
    a20_rights_t    transfer_rights;
    uint64_t        expiry_tick;
    uint32_t        remaining_ops;
    uint32_t        temporal_flags;
    uint8_t         security_label;
    uint16_t        security_categories;
    uint8_t         _pad2[4];
} a20_ch_handle_info_t;

typedef struct a20_ch_message {
    uint32_t                data_len;
    uint32_t                handle_count;
    struct a20_ch_message  *next;
    /* Kernel-attested sender credentials, captured at send time.  A shared
     * endpoint can carry messages from many processes, so the receiver needs
     * per-message identity rather than an endpoint-level guess. */
    uint32_t                sender_pid;
    uint32_t                sender_uid;
    uint32_t                sender_euid;
    uint32_t                sender_gid;
    uint32_t                sender_egid;
    uint32_t                sender_ngroups;
    uint32_t                sender_valid;
    uint64_t                sender_cap_effective;
    uint64_t                sender_cap_permitted;
    uint64_t                sender_cap_ambient;
    uint32_t                sender_groups[32];
    uint8_t                 data[];
} a20_ch_message_t;

struct a20_ht_internal;
struct task_t;

typedef struct a20_channel_ep {
    refcount_t              refcount;
    spinlock_t              lock;
    wait_queue_t            waiters;
    struct a20_channel_ep  *peer;
    int                     peer_closed;
    /* Biba integrity of this endpoint.  Raised (never lowered) when the
     * endpoint is installed into a higher-integrity task; channel_send
     * compares the sender task's integrity with the peer endpoint's. */
    uint32_t                integrity;
    /* Credentials of the sender of the most recently dequeued message.  Set
     * by channel_recv, not by send, so another sender cannot overwrite it
     * between a receive and the peer_creds query. */
    uint32_t                last_pid;
    uint32_t                last_uid;
    uint32_t                last_euid;
    uint32_t                last_gid;
    uint32_t                last_egid;
    uint32_t                last_ngroups;
    uint32_t                last_groups[32];
    uint64_t                last_cap_effective;
    uint64_t                last_cap_permitted;
    uint64_t                last_cap_ambient;
    int                     last_valid;
    a20_channel_type_t     *chan_type;         /* NULL or &chan_type_storage */
    a20_channel_type_t      chan_type_storage; /* per-endpoint copy */

    a20_ch_message_t       *msg_head;
    a20_ch_message_t       *msg_tail;
    uint32_t                msg_count;
    uint32_t                msg_cap;
    uint32_t                total_data;
    /* Optional owner notification for peer shutdown. Registration is
     * serialized by g_ch_lock; callbacks run after channel locks release. */
    void                  (*peer_close_hook)(void *ctx);
    void                  (*peer_close_ref)(void *ctx);
    void                  (*peer_close_put)(void *ctx);
    void                   *peer_close_ctx;
    /* Per-call reply routing (task-owned linked list; only reply endpoints
     * are linked here).  pending_from holds the endpoint whose receive
     * produced this reply target, or NULL for a detached orphan reply. */
    struct a20_channel_ep  *pending_next;
    struct a20_channel_ep  *pending_from;
    /* Private reply client endpoint only: source request endpoint whose
     * peer holds the parked service waiter used for same-CPU donation. */
    struct a20_channel_ep  *reply_donate_from;
} a20_channel_ep_t;

typedef struct a20_watch_entry {
    a20_handle_t            target_handle;
    void                   *target_object;
    uint16_t                target_type;
    uint16_t                flags; /* A20_WATCH_F_* */
#define A20_WATCH_F_LEVEL  0x0001u
    uint64_t                event_mask;
    uint64_t                user_data;
    char                    fs_prefix[256]; /* relative entry-name prefix */
    struct a20_eventq      *owner_queue;
    struct a20_watch_entry *next;
} a20_watch_entry_t;

typedef struct a20_eventq {
    refcount_t              refcount;
    spinlock_t              lock;
    wait_queue_t            waiters;

    a20_watch_entry_t      *watches;
    uint32_t                watch_count;
    uint32_t                file_watch_count;
    uint32_t                level_watch_count;

    a20_pending_event_t    *ring;
    uint32_t                ring_cap;
    uint32_t                ring_head;
    uint32_t                ring_tail;
    uint32_t                ring_count;
} a20_eventq_t;

/* ---- Kernel objects carried by handles (native object model) ---- */

struct vmo;

typedef struct a20_socket {
    refcount_t  refcount;
    int         kern_fd;
} a20_socket_t;

typedef struct a20_shm {
    refcount_t  refcount;
    struct vmo *vmo;
    uint32_t    export_rights;
} a20_shm_t;

typedef struct a20_namespace {
    refcount_t  refcount;
    uint32_t    ns_type;
    uint32_t    flags;
    void       *isolated_data;
    /* Sized like task->fs.root_path: ns_create snapshots the caller's root
     * verbatim, so a shorter field would truncate a legal MAX_PATH_LEN path. */
    char        root_path[MAX_PATH_LEN];
    uint32_t    net_ifindex;
    uint64_t    pid_offset;
    uint32_t    dev_access_mask;
} a20_namespace_t;

typedef struct a20_debug {
    refcount_t  refcount;
    struct task_struct *target;
    uint32_t    options;
} a20_debug_t;

/* User-space pager: owns the request channel fed by PAGED-VMO page faults.
 * A PAGED VMO holds one reference to its pager while attached; the pager
 * holds no VMO reference (fault requests are resolved by the pager task).
 * See docs/zh/native-abi/09-native-abi-deepening.md §2. */
typedef struct a20_pager {
    refcount_t            refcount;
    spinlock_t            lock;
    struct a20_channel_ep *requests;   /* page-request sink (one endpoint) */
    struct vmo           **vmos;       /* attached PAGED VMOs (weak)       */
    uint32_t              vmo_count;
    uint32_t              vmo_cap;
    uint32_t              dead;        /* peer closure is terminal         */
    void                 *close_watch; /* private channel notification ref  */
} a20_pager_t;

/* Monitor: perf-style software-event counter object.
 * Kind constants live here (core, ABI-free); the syscall layer re-exports
 * them to userspace via the ABI type header. */
#define A20_MONITOR_TASK_CPU_TIME     1
#define A20_MONITOR_TASK_SYS_TIME     2
#define A20_MONITOR_TASK_PAGE_FAULTS  3
#define A20_MONITOR_TASK_CTX_SWITCH   4
#define A20_MONITOR_TASK_MIGRATIONS   5
#define A20_MONITOR_SYS_PAGE_FAULTS   6
#define A20_MONITOR_SYS_CTX_SWITCH    7

struct task_t;
typedef struct a20_monitor {
    refcount_t  refcount;
    spinlock_t  lock;
    uint32_t    kind;
    uint32_t    flags;
    int         target_pid;            /* task scope; 0 = system-wide */
    struct task_t *target;             /* referenced while alive */
    uint64_t    count;
    uint64_t    time_start_ns;
    uint64_t    period_ns;
    struct a20_eventq *queue;          /* optional periodic notify sink */
    uint64_t    last_sample;
    int         registered;            /* in the global periodic registry */
    struct a20_monitor *next_registered;
} a20_monitor_t;

/* ---- Object lifetime (type-aware ref/release) ---- */

int  a20_object_is_vfile_backed(uint16_t type);
void a20_object_ref(void *object, uint16_t type);
void a20_object_release(void *object, uint16_t type);
struct vfile;
void a20_eventq_on_vfile_destroy(struct vfile *vf);

/* ---- Channel API ---- */

a20_channel_ep_t *a20_channel_create(uint32_t msg_cap, const a20_channel_type_t *type);
/* Raise (never lower) an endpoint's Biba integrity. */
void a20_channel_ep_raise_integrity(a20_channel_ep_t *ep, uint32_t integrity);
uint32_t a20_channel_ep_integrity(const a20_channel_ep_t *ep);
/* Peer integrity read under the channel lifetime lock. */
uint32_t a20_channel_peer_integrity(a20_channel_ep_t *ep);
int64_t a20_channel_send(a20_channel_ep_t *ep, const void *data, uint32_t data_len,
                         a20_ch_handle_info_t *handles, uint32_t handle_count,
                         struct a20_ht_internal *sender_ht, uint32_t flags);
int64_t a20_channel_send_dwc(a20_channel_ep_t *ep, const void *data, uint32_t data_len,
                             a20_ch_handle_info_t *handles, uint32_t handle_count,
                             struct a20_ht_internal *sender_ht, uint32_t flags,
                             int defer_wake);
int64_t a20_channel_recv(a20_channel_ep_t *ep, void *data, uint32_t *data_len,
                         a20_ch_handle_info_t *handles, uint32_t *handle_count,
                         struct a20_ht_internal *receiver_ht, uint32_t flags);
int64_t a20_channel_recv_begin(a20_channel_ep_t *ep, uint32_t flags,
                               uint32_t *out_msg_data_len,
                               uint32_t *out_msg_handles);
int64_t a20_channel_recv_begin_donate(a20_channel_ep_t *ep, uint32_t flags,
                                      uint32_t *out_msg_data_len,
                                      uint32_t *out_msg_handles);
int64_t a20_channel_recv_finish(a20_channel_ep_t *ep, void *data, uint32_t *data_len,
                                a20_ch_handle_info_t *handles, uint32_t *handle_count);
void a20_channel_recv_abort(a20_channel_ep_t *ep);
void a20_channel_ep_release(a20_channel_ep_t *ep);
/* One-sided teardown: set the peer's peer_closed and wake its waiters.  Used
 * by umount to tell a service that it is going away. */
void a20_channel_ep_peer_shutdown(a20_channel_ep_t *ep);
/* Cluster proxy plumbing (kernel/cluster/remote_ep.c): take a reference on
 * the paired endpoint, or NULL when the peer is gone.  The peer pointer may
 * only be read under the channel lock discipline; this is that read plus a
 * reference, in one place.  Registered as the minimal a20_channel.c patch
 * in docs/zh/cluster/03-kernel-impl.md §1 (2026-10). */
a20_channel_ep_t *a20_channel_ep_peer_ref(a20_channel_ep_t *ep);

/* Per-call private reply routing.  A blocking channel_call creates a
 * private reply pair and binds its service-side endpoint to the request
 * message; the receiver's next channel_send on the same endpoint consumes
 * that binding, while a discarded message releases it.  These helpers are
 * internal to the channel/syscall layer. */
a20_channel_ep_t *a20_channel_task_take_reply(struct task_t *task,
                                              a20_channel_ep_t *from_ep);
void a20_channel_task_orphan_reply(struct task_t *task, a20_channel_ep_t *ep);
void a20_channel_task_exit(struct task_t *task);

/* ---- Event queue API ---- */

a20_eventq_t *a20_eventq_create(uint32_t capacity_hint);
int64_t a20_eventq_watch(a20_eventq_t *eq, a20_handle_t target_h, void *target_obj,
                         uint16_t target_type, uint64_t event_mask, uint64_t user_data, uint16_t watch_flags);
int64_t a20_eventq_watch_fs(a20_eventq_t *eq, a20_handle_t target_h,
                            void *vnode, uint64_t event_mask,
                            uint64_t user_data, const char *prefix);

/* Synchronous readiness bits for non-vfile-backed objects (channel
 * endpoints today): the level-mode complement of handle_poll's dispatch. */
uint64_t a20_eventq_level_bits(const void *object, uint16_t type);
int64_t a20_eventq_wait(a20_eventq_t *eq, a20_pending_event_t *out,
                        uint32_t max_events, uint64_t timeout_ns);
int64_t a20_eventq_cancel(a20_eventq_t *eq, a20_handle_t target_h);
void a20_eventq_release(a20_eventq_t *eq);

void a20_event_notify(void *target_object, uint16_t target_type,
                      uint32_t event_type, uint64_t data0, uint64_t data1);
void a20_fs_notify(void *vn, uint32_t event_type, const char *name,
                   uint64_t data0, uint64_t data1);
void a20_eventq_on_object_destroy(void *object, uint16_t object_type);

/* Native timer backend (drives timer object expiries). */
void a20_timer_tick(void);

/* ---- Pager core (kernel/ipc/a20_pager.c) ---- */

a20_pager_t *a20_pager_create(struct a20_channel_ep *requests);
void a20_pager_ref(a20_pager_t *pager);
void a20_pager_put(a20_pager_t *pager);
int  a20_pager_attach_vmo(a20_pager_t *pager, struct vmo *vmo);
void a20_pager_detach_vmo(struct vmo *vmo);
int64_t a20_pager_supply_pages(a20_pager_t *pager, struct vmo *vmo,
                               struct vmo *src, uint64_t vmo_offset,
                               uint64_t src_offset, uint64_t len);
/* Enqueue a page-request for @vmo page @index; returns 0 if the request was
 * queued or the page is already materialized.  Called under the fault path. */
int  a20_pager_request_page(struct vmo *vmo, uint32_t index, int write_access);

#ifdef CONFIG_VMO_PAGER_RUST
int  a20_pager_attach_vmo_rust(a20_pager_t *pager, struct vmo *vmo);
void a20_pager_detach_vmo_rust(struct vmo *vmo);
void a20_pager_peer_closed_rust(a20_pager_t *pager);
int  a20_pager_vmo_lock_pager(a20_pager_t *pager, uint64_t *flags);
void a20_pager_vmo_unlock_pager(a20_pager_t *pager, uint64_t flags);
int  a20_pager_vmo_lock_vmo(struct vmo *vmo, uint64_t *flags);
void a20_pager_vmo_unlock_vmo(struct vmo *vmo, uint64_t flags);
uint32_t a20_pager_vmo_type_locked(struct vmo *vmo);
a20_pager_t *a20_pager_vmo_get_locked(struct vmo *vmo);
void a20_pager_vmo_set_locked(struct vmo *vmo, a20_pager_t *pager);
int  a20_pager_vmo_dead_locked(a20_pager_t *pager);
void a20_pager_vmo_set_dead_locked(a20_pager_t *pager);
uint32_t a20_pager_vmo_count_locked(a20_pager_t *pager);
uint32_t a20_pager_vmo_capacity_locked(a20_pager_t *pager);
struct vmo *a20_pager_vmo_slot_locked(a20_pager_t *pager, uint32_t index);
void a20_pager_vmo_set_slot_locked(a20_pager_t *pager, uint32_t index,
                                   struct vmo *vmo);
void a20_pager_vmo_set_count_locked(a20_pager_t *pager, uint32_t count);
struct vmo **a20_pager_vmo_publish_list_locked(a20_pager_t *pager,
                                                struct vmo **list,
                                                uint32_t cap);
struct vmo **a20_pager_vmo_alloc_list(uint32_t cap);
void a20_pager_vmo_free_list(struct vmo **list);
void a20_pager_vmo_ref_pager(a20_pager_t *pager);
void a20_pager_vmo_put_pager(a20_pager_t *pager);
int  a20_pager_vmo_try_ref_vmo(struct vmo *vmo);
void a20_pager_vmo_put_vmo(struct vmo *vmo);
void a20_pager_vmo_wake(struct vmo *vmo);
#endif

/* ---- Monitor core (kernel/ipc/a20_monitor.c) ---- */

a20_monitor_t *a20_monitor_create(uint32_t kind, uint32_t flags,
                                  struct task_t *target,
                                  uint64_t period_ns);
void a20_monitor_ref(a20_monitor_t *m);
void a20_monitor_put(a20_monitor_t *m);
void a20_monitor_release(a20_monitor_t *m);
void a20_monitor_register(a20_monitor_t *m);
void a20_monitor_unregister(a20_monitor_t *m);
int64_t a20_monitor_sample(a20_monitor_t *m);
void    a20_monitor_tick(void);   /* scheduler/fault tick hook (periodic notify) */

/* Channel state helpers for poll/backpressure consumers (Linux ABI
 * socket bridge uses these). */
int  a20_channel_readable(a20_channel_ep_t *ep);   /* msg pending or peer closed */
int  a20_channel_writable(a20_channel_ep_t *ep);   /* enqueue would not block */
int  a20_channel_peer_closed(a20_channel_ep_t *ep);
int  a20_channel_ep_set_peer_close_hook(a20_channel_ep_t *ep,
                                         void (*hook)(void *),
                                         void (*ctx_ref)(void *),
                                         void (*ctx_put)(void *), void *ctx);
void a20_channel_ep_clear_peer_close_hook(a20_channel_ep_t *ep);

#endif /* _IPC_IPC_H */
