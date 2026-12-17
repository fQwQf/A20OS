#ifndef _PROC_H
#define _PROC_H

#include "core/types.h"
#include "core/consts.h"
#include "core/trap.h"
#include "core/defs.h"
#include "core/refcount.h"
#include "proc/nsproxy.h"
#include "core/sync.h"
#include "proc/park.h"
#include "proc/usage.h"
#include "proc/pidns.h"
#include "proc/userns.h"
#include <signal_abi.h>

struct signal_state;
struct mnt_namespace;
struct mm_struct;
struct mm_seg;
struct files_struct;
struct vmo;
struct cg_node;
typedef struct mm_struct mm_struct_t;

struct vnode;
struct mount;

/* Intrusive node and per-priority bucket ABI shared with rt_sched.rs.
 * The node is manipulated only while its owning runqueue lock is held. */
struct task_t;
typedef struct proc_rt_node {
    struct proc_rt_node *next;
    struct proc_rt_node *prev;
    int32_t queued_slot; /* -1 when detached */
    uint32_t policy;     /* policy snapshot while queued */
} proc_rt_node_t;

typedef struct proc_rt_bucket {
    proc_rt_node_t *head;
    proc_rt_node_t *tail;
} proc_rt_bucket_t;

#ifdef CONFIG_MCU
/*
 * The MCU profile cannot afford the hosted 100-bucket array, but 8 was too
 * coarse for CMSIS-RTOS2: that API exposes osPriorityLow(8) through
 * osPriorityRealtime7(55), and a20_rt_priority_slot() truncates anything at
 * or above `levels`.  With 8 levels every CMSIS priority >= 7 collapsed into
 * one FIFO bucket.  64 keeps each CMSIS level distinct (two bitmap words,
 * 512 bytes of buckets on the single MCU CPU) while still reserving 64..99
 * for Native applications.
 */
#define PROC_RT_PRI_LEVELS 64
#else
#define PROC_RT_PRI_LEVELS 100
#endif
#define PROC_RT_BITMAP_WORDS ((PROC_RT_PRI_LEVELS + 31) / 32)

_Static_assert(offsetof(proc_rt_node_t, queued_slot) == 2 * sizeof(void *) &&
               offsetof(proc_rt_node_t, policy) == 2 * sizeof(void *) + 4,
               "RT node C/Rust field offsets changed");
#if __SIZEOF_POINTER__ == 8
_Static_assert(sizeof(proc_rt_node_t) == 24 && __alignof__(proc_rt_node_t) == 8,
               "LP64 RT node ABI must match Rust repr(C)");
#elif __SIZEOF_POINTER__ == 4
_Static_assert(sizeof(proc_rt_node_t) == 16 && __alignof__(proc_rt_node_t) == 4,
               "ILP32 RT node ABI must match Rust repr(C)");
#else
#error "Unsupported pointer width for RT node ABI"
#endif
_Static_assert(offsetof(proc_rt_bucket_t, tail) == sizeof(void *) &&
               sizeof(proc_rt_bucket_t) == 2 * sizeof(void *),
               "RT bucket C/Rust ABI changed");

/*
 * Per-process filesystem position.
 *
 * cwd[] and root_path[] are the flattened spellings the path walker composes
 * against; the vnode/mount fields next to them are the authority.  A process
 * holds a reference on the directory object its cwd names and on the (mount,
 * vnode) pair that is its root, which is what makes chroot(2) and
 * pivot_root(2) operate on objects rather than on string prefixes:
 *
 *   - unmounting the filesystem a process is rooted in, or standing in, is
 *     refused because the mount can see those references;
 *   - pivot_root can therefore detach the old root without leaving any
 *     process holding a mount that nothing reaches any more;
 *   - a fork copies the pointers and takes its own references, so the parent
 *     and child can chdir/pivot independently.
 *
 * fdtable_close_all() releases both references; that is the single teardown
 * hook every exit path already calls.
 */
typedef struct proc_fs_context {
    char cwd[MAX_PATH_LEN];
    char root_path[MAX_PATH_LEN];
    struct vnode *cwd_vn;      /* pin on the directory the cwd names */
    struct mount *root_mnt;    /* mount the process root lives in */
    struct vnode *root_vn;     /* the root directory object itself */
    int  umask;
} proc_fs_context_t;

typedef struct proc_cred {
    int      uid;
    int      euid;
    int      suid;
    int      fsuid;
    int      gid;
    int      egid;
    int      sgid;
    int      fsgid;
    int      ngroups;
    int      groups[MAX_GROUPS];
    uint64_t cap_effective;
    uint64_t cap_permitted;
    uint64_t cap_inheritable;
    uint64_t cap_bounding;
    /* Linux ambient set: capabilities that survive a non-privileged execve()
     * and are added to the new permitted/effective sets.  Always a subset of
     * permitted and inheritable; PR_CAP_AMBIENT maintains that invariant. */
    uint64_t cap_ambient;
    /* Linux securebits (SECBIT_*): per-credential policy that modifies how a
     * uid transition and execve treat the capability sets.  prctl(PR_SET_
     * SECUREBITS)/PR_SET_KEEPCAPS write it; SECBIT_KEEP_CAPS is what the
     * capability-aware tools (iputils' ping among them) rely on. */
    uint32_t securebits;
} proc_cred_t;

/*
 * Immutable credential snapshot used by authorization decisions.
 *
 * `task_t::cred` remains the writable field projection (ABI output, procfs,
 * audit), but a security check never reads it directly.  Every credential
 * mutation publishes a fresh snapshot; readers load the current pointer
 * atomically and never observe a half-updated uid/gid/capability tuple.
 * Snapshots are immutable after publication and are reclaimed with the task,
 * which keeps a lock-free reader from racing a free.  The retired chain is
 * bounded; when it is full the task fails closed (its live snapshot is
 * cleared) and one last snapshot is parked for teardown, so repeated
 * credential transitions cannot grow kernel memory.
 */
typedef struct sec_cred {
    refcount_t refs;
    struct sec_cred *next;   /* task-local retired chain; owner-only */
    proc_cred_t v;
} sec_cred_t;

/* Linux securebits (include/uapi/linux/securebits.h).  Each *_LOCKED bit sits
 * immediately above the policy bit it freezes, which is what lets callers
 * derive the frozen mask as `(securebits >> 1) & 0xff`. */
#define SECBIT_NOROOT                      0x01
#define SECBIT_NOROOT_LOCKED               0x02
#define SECBIT_NO_SETUID_FIXUP             0x04
#define SECBIT_NO_SETUID_FIXUP_LOCKED      0x08
#define SECBIT_KEEP_CAPS                   0x10
#define SECBIT_KEEP_CAPS_LOCKED            0x20
#define SECBIT_NO_CAP_AMBIENT_RAISE        0x40
#define SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED 0x80

/* Linux capability numbers.  Keep this list contiguous with the kernel
 * capability ABI: a number that is missing here cannot be named by a caller,
 * while a number that is wrong silently grants a different privilege.  The
 * kernel currently models the traditional 41-capability space; numbers above
 * CAP_CHECKPOINT_RESTORE are intentionally absent rather than guessed. */
#define CAP_CHOWN            0
#define CAP_DAC_OVERRIDE     1
#define CAP_DAC_READ_SEARCH  2
#define CAP_FOWNER           3
#define CAP_FSETID           4
#define CAP_KILL             5
#define CAP_SETGID           6
#define CAP_SETUID           7
#define CAP_SETPCAP          8
#define CAP_LINUX_IMMUTABLE  9
#define CAP_NET_BIND_SERVICE 10
#define CAP_NET_BROADCAST    11
#define CAP_NET_ADMIN        12
#define CAP_NET_RAW          13
#define CAP_IPC_LOCK         14
#define CAP_IPC_OWNER        15
#define CAP_SYS_MODULE       16
#define CAP_SYS_RAWIO        17
#define CAP_SYS_CHROOT       18
#define CAP_SYS_PTRACE       19
#define CAP_SYS_PACCT        20
#define CAP_SYS_ADMIN        21
#define CAP_SYS_BOOT         22
#define CAP_SYS_NICE         23
#define CAP_SYS_RESOURCE     24
#define CAP_SYS_TIME         25
#define CAP_SYS_TTY_CONFIG   26
#define CAP_MKNOD            27
#define CAP_LEASE            28
#define CAP_AUDIT_WRITE      29
#define CAP_AUDIT_CONTROL    30
#define CAP_SETFCAP          31
#define CAP_MAC_OVERRIDE     32
#define CAP_MAC_ADMIN        33
#define CAP_SYSLOG           34
#define CAP_WAKE_ALARM       35
#define CAP_BLOCK_SUSPEND    36
#define CAP_AUDIT_READ       37
#define CAP_PERFMON          38
#define CAP_BPF              39
#define CAP_CHECKPOINT_RESTORE 40
#define CAP_LAST_CAP         CAP_CHECKPOINT_RESTORE
/* Linux's bounding set only contains valid capability bits; the high 23 bits
 * of a u64 are not capabilities and must never surface through CapBnd or an
 * exec plan. */
#define CAP_BOUNDING_VALID   ((1ULL << (CAP_LAST_CAP + 1)) - 1)

typedef struct proc_limits {
    uint64_t stack;
    uint64_t nofile;
    uint64_t memlock;
    uint64_t as;      /* RLIMIT_AS: address-space bytes, UINT64_MAX = unlimited */
    uint64_t nproc;   /* RLIMIT_NPROC: processes per uid, UINT64_MAX = unlimited */
    uint64_t rtprio;  /* RLIMIT_RTPRIO: zero forbids unprivileged RT entry */
    uint64_t rtprio_max; /* Hard ceilings.  A soft limit is never raised above
                          * its hard value; raising a hard value itself needs
                          * CAP_SYS_RESOURCE.  getrlimit() must report the two
                          * separately, so both halves are stored. */
    uint64_t stack_max;
    uint64_t nofile_max;
    uint64_t as_max;
    uint64_t nproc_max;
    uint64_t core_max;
    /* Per-process thread cap (thread group), UINT64_MAX = unlimited.  This is
     * independent of RLIMIT_NPROC, which is scoped to the caller's real uid. */
    uint64_t threads;
} proc_limits_t;

typedef struct proc_policy {
    int oom_score_adj;
    int thp_disabled;
    int no_new_privs;
    int mempolicy_mode;
    uint64_t mempolicy_nmask;
    /* Supervisor-fixed MLS ceiling for the task.  Kept outside the Native
     * handle table so a Linux-ABI task (which has no table) can carry the
     * session ceiling into a later Native exec.  Packed level/categories. */
    uint32_t mls_ceiling;
    uint8_t  mls_ceiling_set;
    uint8_t  _mls_pad[3];
    /* Linux personality bits are per-task state.  A global word let one
     * process change how every other process's exec/mmap behaved. */
    unsigned int personality;
} proc_policy_t;

typedef struct proc_ns_context {
    char     fs_root[MAX_PATH_LEN];
    uint32_t net_ifindex;
    uint64_t pid_offset;
    uint32_t dev_access_mask;
    uint32_t active_ns;
} proc_ns_context_t;

typedef struct proc_vm_stats {
    size_t anon_huge_pages;
    size_t shmem_huge_pages;
    size_t file_huge_pages;
} proc_vm_stats_t;

/*
 * task_t lifetime and state invariants:
 * - The idle task is static; normal tasks are dynamically allocated, linked
 *   into the global task list, and released only after they are unreachable
 *   from PID lookup, parent/wait lists, run queues, wait/timer entries, and
 *   current CPU slots. Every pointer which survives its protecting lock owns a
 *   task reference.
 * - Normal task state flows are:
 *     private ALLOCATED -> INITIALIZING -> PUBLISHED -> PROC_READY
 *     PROC_READY -> PROC_RUNNING
 *     PROC_RUNNING -> PROC_READY     (yield/preemption)
 *     PROC_RUNNING -> PROC_BLOCKED   (wait queue, sleep, child wait, futex)
 *     PROC_BLOCKED -> PROC_READY     (wake, timeout, signal)
 *     PROC_RUNNING -> PROC_STOPPED   (job-control stop)
 *     PROC_STOPPED -> PROC_READY     (SIGCONT, fatal signal, or task exit)
 *     PROC_RUNNING/BLOCKED -> PROC_ZOMBIE -> PROC_UNUSED
 *   A task must not be put on a run queue unless its state is PROC_READY, and a
 *   zombie or unused task must never be requeued.
 * - Lock ownership (design lock-serialization-split §1.2):
 *     task->park_lock  owns ->state / ->park_state / ->wait_seq / ->wake_reason /
 *                      ->on_cpu, plus the ptrace and ->mm / ->files / ->cred
 *                      fields that travel with the task;
 *     per-CPU runqueue lock owns ->on_rq / ->cpu_id / ->sched_level /
 *                      ->ready_since and publishes ->dispatching / ->owner_cpu
 *                      (atomic reads elsewhere);
 *     tasklist_lock    owns task-list membership (->all_next/->all_prev) and
 *                      the parent/children and thread-group chains.  It does
 *                      NOT protect scheduling state.
 *   PID lookup has its own pid_lock and signal pending/actions have
 *   signal_state.lock.  Local pick atomically publishes on_rq -> dispatching
 *   under only that CPU's runqueue lock and then releases it before switch
 *   publication takes the selected task's park_lock.  Every path needing two
 *   of these locks follows tasklist_lock -> park_lock -> runq_lock; a path
 *   needing two task park_locks takes them in ascending task-pointer order
 *   (proc_lock_two_tasks).
 * - cpu_id selects the owning run queue while on_rq is true. Code that changes
 *   cpu_id for a queued task must first remove it from its current run queue or
 *   hold the locks needed to move it atomically.
 * - on_rq, dispatching, and on_cpu are mutually exclusive. owner_cpu identifies
 *   the CPU which selected or still owns a dispatching/on_cpu task; it is
 *   PROC_CPU_NONE otherwise.
 * - proc_current()/proc_set_current() use CPU-local slots. A task remains
 *   on_cpu until the replacement task has taken over the kernel stack and
 *   proc_switch_complete() releases the old ownership.
 * - External modules should prefer proc_* and signal_* helpers instead of
 *   directly changing state, credentials, fs context, or run-queue fields.
 *
 * TASK_STATE_MUTATION_CONTRACT:
 * - New-task activation goes through proc_make_ready(). STOPPED tasks resume
 *   only through proc_sched_resume_stopped() for SIGCONT, fatal signal, or
 *   task exit. A parked task is resumed only by proc_try_wake() with the
 *   matching wait token and a reason allowed by its wait mode.
 * - Timed or indefinite sleeps go through the Park/Wake protocol or a wait
 *   object. The caller registers object-specific waiter state before commit.
 * - RUNNING is assigned only by context_switch()/sched() after a task has moved
 *   from on_rq to dispatching. A READY task that is still on_cpu is queued only
 *   by proc_switch_complete(). ZOMBIE/UNUSED are exit/reap states and must not
 *   be written by synchronization primitives.
 */
#define PROC_CPU_NONE ((unsigned)-1)

#ifdef CONFIG_NOMMU
typedef struct nommu_vfork_snap_entry {
    void   *dst;
    void   *data;
    size_t  size;
} nommu_vfork_snap_entry_t;
#endif

/*
 * Intrusive EEVDF runqueue node. C owns its lifetime and lock discipline;
 * the selected C or Rust EEVDF implementation mutates only these node fields.
 * The per-CPU runqueue keeps normal tasks in a randomized (treap) BST ordered
 * by earliest virtual deadline and augmented with the subtree-minimum
 * vruntime so the eligible-gated pick can prune ineligible subtrees in
 * O(log n) instead of walking a sorted list.
 */
typedef struct eevdf_node {
    struct eevdf_node *left;
    struct eevdf_node *right;
    struct eevdf_node *parent;
    uint64_t min_vruntime;   /* min eevdf_vruntime within this subtree */
    uint32_t heap_prio;      /* treap heap key (smaller = closer to root) */
    void *owner;             /* stable task identity while linked */
    uint64_t deadline_key;   /* immutable BST key while queued */
    uint64_t vruntime_key;   /* immutable BST/augmentation key while queued */
} eevdf_node_t;

/* These offsets are shared with kernel/proc/eevdf_math.rs (repr(C)). Keep
 * the ILP32 alignment explicit: the RV32/ARM Rust targets align u64 to 8. */
_Static_assert(offsetof(eevdf_node_t, left) == 0, "EEVDF node left offset");
#if __SIZEOF_POINTER__ == 8
_Static_assert(offsetof(eevdf_node_t, min_vruntime) == 24 &&
               offsetof(eevdf_node_t, heap_prio) == 32 &&
               offsetof(eevdf_node_t, owner) == 40 &&
               offsetof(eevdf_node_t, deadline_key) == 48 &&
               offsetof(eevdf_node_t, vruntime_key) == 56 &&
               sizeof(eevdf_node_t) == 64 && __alignof__(eevdf_node_t) == 8,
               "LP64 EEVDF node ABI must match Rust repr(C)");
#elif __SIZEOF_POINTER__ == 4
_Static_assert(offsetof(eevdf_node_t, min_vruntime) == 16 &&
               offsetof(eevdf_node_t, heap_prio) == 24 &&
               offsetof(eevdf_node_t, owner) == 28 &&
               offsetof(eevdf_node_t, deadline_key) == 32 &&
               offsetof(eevdf_node_t, vruntime_key) == 40 &&
               sizeof(eevdf_node_t) == 48 && __alignof__(eevdf_node_t) == 8,
               "ILP32 EEVDF node ABI must match Rust repr(C)");
#else
#error "Unsupported pointer width for the EEVDF node ABI"
#endif

#define A20_LOGINUID_UNSET 0xFFFFFFFFu

typedef struct task_t {
    /*
     * Architecture context-switch assembly depends on these two offsets.
     * Keep them first and guard the layout with static assertions below.
     */
    uintptr_t kstack;
    void    *kstack_base;
    /* The kernel-mode sp guard in trap.S (riscv64) runs before the register
     * frame is saved and must not clobber any live register, so its scratch
     * slots live in the task struct and are addressed through tp, which in
     * kernel mode always holds the current task_t (see switch.S).  The guard
     * reaches them at fixed offsets. */
    uintptr_t trap_guard_scratch[7];
    refcount_t refs;
    int      destroy_started;
    int      pid;
    int      tgid;
    int      ppid;
    proc_state_t state;
    vaddr_t  ustack;
    pt_root_t *pgdir;
    trap_context_t *trap_ctx;
    int      exit_code;
    struct files_struct *files;
    proc_fs_context_t fs;
    int      vfs_open_errno;   /* specific error from the last failed vnode open */
    int      lookup_errno;     /* error from the last failed path resolution
                                (was the global g_lookup_errno, which made
                                concurrent lookups overwrite each other's
                                failure reason) */
    struct task_t *parent;
    /* Parent-children membership, kept in lockstep with ->parent under
     * tasklist_lock so wait4/reparent walk O(children) instead of the global
     * task list. */
    struct task_t *sibling_next;
    struct task_t **sibling_prev_ptr;
    struct task_t *children;
    /* Thread-group chain rooted at the leader (leader excluded from its own
     * tg_next chain); tg_leader is self for non-thread tasks. */
    struct task_t *tg_leader;
    /* Non-leader tasks pin tg_leader while their chain links or task lifetime
     * may still refer to leader-owned tg_next storage. */
    int      tg_leader_ref_held;
    struct task_t *tg_next;
    struct task_t **tg_prev_ptr;
    uint64_t wake_time;
    uint64_t alarm_expire;
    uint64_t itimer_real_interval;
    proc_cpu_itimer_t cpu_itimers[2]; /* group leader's park_lock */
    unsigned cpu_itimers_armed;
    int      priority;
    int      sched_level;
    unsigned cpu_id;
    int      on_rq;
    int      dispatching;
    int      on_cpu;
    unsigned owner_cpu;
    unsigned affinity_migrate_pending; /* park_lock; consumed after stack retirement */
    int      vfork_waiting;
#ifdef CONFIG_NOMMU
    /* A NOMMU vfork child shares writable memory until exec/exit. */
    nommu_vfork_snap_entry_t *nommu_vfork_snaps;
    int nommu_num_vfork_snapshots;
#endif
    proc_rt_node_t rt_node;
    eevdf_node_t eevdf_node;  /* EEVDF runqueue treap membership (runq lock) */
    struct task_t *wait_next;
    uint64_t total_time;
    uint64_t utime_ticks;          /* scheduler ticks charged in user mode */
    uint64_t stime_ticks;          /* scheduler ticks charged in kernel mode */
    uint64_t start_jiffies;        /* creation time, 10 ms jiffies since boot */
    /* The scheduler updates these under park_lock at real context switches. */
    size_t saved_peak_rss;       /* address spaces released at exec or exit */
    uint64_t cpu_runtime;
    uint64_t cpu_run_start;
    /* Group leader totals, serialized with membership by tasklist_lock. */
    proc_usage_t retired_usage;
    proc_usage_t children_usage;
    uint64_t exec_start;
    uint64_t ready_since;
    uint64_t perf_page_faults;     /* perf_event_open PERF_COUNT_SW_PAGE_FAULTS */
    uint64_t perf_page_faults_maj; /* faults that performed backing I/O */
    uint64_t perf_switches;        /* PERF_COUNT_SW_CONTEXT_SWITCHES */
    /* Context switches by cause, for getrusage's ru_nvcsw/ru_nivcsw.  A task
     * that already moved itself to PROC_BLOCKED yielded voluntarily; anything
     * else was preempted.  perf_switches is the sum of the two. */
    uint64_t perf_switches_vol;
    uint64_t perf_switches_invol;
    /* /proc/<pid>/io accounting.  rchar/wchar are bytes through read/write(2);
     * read_bytes/write_bytes are bytes actually moved to/from the block
     * device, so cached I/O leaves them near zero.  Relaxed: these are
     * statistics and must not order the I/O they describe. */
    uint64_t io_rchar;
    uint64_t io_wchar;
    uint64_t io_syscr;
    uint64_t io_syscw;
    uint64_t io_read_bytes;
    uint64_t io_write_bytes;
    uint32_t cfs_weight;
    uint32_t pi_boost_weight;    /* PI-futex waiter weight donation, atomic */
    uint64_t eevdf_vruntime;     /* weighted virtual run time (ticks) */
    uint64_t eevdf_deadline;     /* virtual deadline: vruntime + virtual slice */
    uint64_t eevdf_last_account; /* tick stamp of the last vruntime charge */
    int      sched_policy;
    int      sched_reset_on_fork;
    /* Written only by this task's user-trap path. Interrupts do not reset a
     * synchronous-fault streak; syscalls and different faults do. */
    vaddr_t  fault_storm_pc;
    vaddr_t  fault_storm_va;
    reg_t    fault_storm_cause;
    uint64_t fault_storm_start;
    uint32_t fault_storm_count;
    int      waiting_for_child;
    /* park_lock protects registration before the final CPU-slot release.
     * Frozen after that release; the completion callback holds a task pin. */
    int      reap_wait_requested;
    /* Owned pins transferred by exit to the CPU completion callback. */
    struct task_t *exit_signal_parent;
    struct task_t *exit_signal_child;
    int      exit_signal_pending;
    int      exit_events_pending;
    int      exit_pending;
    int      pending_exit_code;
    int      stop_report_pending;
    int      continue_report_pending;

    struct signal_state *signals;

    mm_struct_t *mm;
#ifdef CONFIG_FLAT_USER_MEMORY
    struct a20_flat_space *flat_user; /* Owner outlives task references/pins. */
#endif

    uintptr_t entry;
    uintptr_t first_kernel_entry;
    vaddr_t   exec_load_addr;
    size_t    exec_load_size;

    int       pgid;
    int       sid;
    /* Audit login uid, inherited across fork/exec while set.  UNSET until an
     * authenticated login (or CAP_AUDIT_CONTROL) publishes the session uid. */
    uint32_t  loginuid;

    proc_limits_t limits;
    proc_cred_t   cred;
    /* Authorization snapshot: immutable after publication, atomically
     * replaced by every credential transition.  Readers never take the task
     * lock, so a concurrent setuid cannot tear a capability decision. */
    sec_cred_t   *sec_cred;
    sec_cred_t   *sec_cred_retired;
    uint32_t      sec_cred_retired_count;
    /* At most one snapshot that was live when the retired chain reached its
     * bound.  It cannot be linked, but a reader may still hold it, so it is
     * kept until task teardown instead of being freed. */
    sec_cred_t   *sec_cred_orphan;
    proc_policy_t policy;
    int       clone_flags;
    int       exit_signal;
    int       hyp_cleanup_done; /* group leader, tasklist_lock; one-shot VM bridge teardown */
    int       pdeathsig;       /* PR_SET_PDEATHSIG: one-shot signal delivered
                                * when the parent exits (0 = none) */
#if !defined(CONFIG_MCU) || defined(CONFIG_MCU_NATIVE_PROGRAM)
#define PROC_GROUP_EXIT_NOTIFY_ENABLED 1
    /* tasklist_lock owns the once-only reportable group-exit notification. */
    int exit_parent_notified;
#endif
    int      *clear_child_tid;
    uintptr_t robust_list_head;

    char      name[64];
    char      exec_path[MAX_PATH_LEN];
    struct task_t *pid_hash_next;
    struct task_t *all_next;
    struct task_t *all_prev;
    int       dynamic_alloc;
    void     *scratch_buf;
    size_t    scratch_size;
#if (defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)) &&                \
    (!defined(CONFIG_MCU) || defined(CONFIG_MCU_NATIVE_PROGRAM))
#define A20_TASK_OBJECTS_ENABLED 1
    struct a20_task_object
        *a20_object;       /* weak task binding; task owns one ref */
    unsigned a20_joinable; /* published once; dying detached thread clears atomically */
    /* Native thread checkpoint state, protected by its shared handle-table
     * lock. Separate from Linux signal state and legacy process checkpoints. */
    uint64_t a20_signal_pending;
    uint64_t a20_signal_blocked;
#endif
    void     *a20_ht;   /* Native ABI handle table (separate from scratch_buf,
                         * which is reused by Linux ABI I/O buffers) */
    /* Native channel_call private-reply state (kernel/ipc/a20_channel.c).
     * reply_head/tail are a task-owned list of service-side reply endpoints
     * awaiting a channel_send on the matching source endpoint; send_reply is
     * the transient ownership handoff used while allocating a request. */
    void     *a20_ch_reply_head;
    void     *a20_ch_reply_tail;
    void     *a20_ch_send_reply;
#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)
    /* Native ABI standard handles (fd 0/1/2 + root/cwd/self) declared by the
     * libc via A20_SYS_task_adopt.  exec preserves them for native processes
     * so fork+exec keeps the caller's stdio (e.g. a pipeline read end). */
    uint32_t a20_stdin_h;
    uint32_t a20_stdout_h;
    uint32_t a20_stderr_h;
    uint32_t a20_root_h;
    uint32_t a20_cwd_h;
    uint32_t a20_self_h;
    int      a20_stdio_adopted;
    /* Highest fd+1 carried through the Native fd-handle range (base 64).
     * Preserved across native->native exec and cleared by native->linux. */
    uint32_t a20_fd_limit;
#endif

    trap_context_t sig_saved_ctx;
    uint64_t       sig_blocked;
    uint64_t       sig_old_blocked;
    int            sig_handling;
    uint64_t       sigsuspend_old_blocked;
    int            sigsuspend_active;
    uint64_t       sigwait_mask;
    int            sigwait_active;
    arch_sigaltstack_t sigaltstack;
    uint64_t       thread_pending;
    void          *thread_signal_info; /* lazily allocated, signals->lock */

    /* Debug/tracing state (kernel/proc/debug.c).  Protected by the task's own
     * park_lock for transitions; the tracer reads the snapshot fields only
     * while the tracee is in a ptrace stop (ptrace_stop_active), which the
     * tracee publishes under its park_lock before blocking. */
    struct task_t *ptracer;          /* observing task, or NULL */
    int            ptrace_orig_parent_pid; /* real parent pid, restored on detach */
    uint32_t       ptrace_flags;     /* PT_DEBUG_FLAG_* */
    int            ptrace_stop_active;
    int            ptrace_stop_kind; /* PT_DEBUG_STOP_* */
    int            ptrace_event;     /* PT_DEBUG_EVENT_*, 0 = none */
    uint64_t       ptrace_event_msg;
    int            ptrace_stop_sig;  /* signal reported by this stop */
    uint8_t        ptrace_siginfo[128]; /* siginfo snapshot of this stop */
    int            ptrace_siginfo_valid;
    int            ptrace_deliver_sig; /* one-shot no-re-stop signal */
    int            ptrace_ctx_valid;
    int            ptrace_exit_reported; /* zombie exit reported to an observer */
    trap_context_t ptrace_saved_ctx; /* regs snapshot at stop time */

    ARCH_TASK_FIELDS

    /* Native ABI support */
    uint32_t       abi_mode;        /* 0 = Linux ABI, 1 = Native ABI */
    struct vmo *stack_vmo;
    struct vmo *heap_vmo;
    /* Mount + pid-for-children + user namespace bundle
     * (kernel/proc/nsproxy.c).  The bundle is task-private and owns one
     * reference on each non-initial namespace.  A single nsproxy_apply()
     * swaps all three members under nsproxy_lock, which is what makes a
     * combined setns() atomic; individual fork/unshare paths update one
     * member at a time. */
    struct nsproxy *nsproxy;
    spinlock_t       nsproxy_lock;
    struct resource_namespace *resource_ns[8];
    proc_ns_context_t ns_ctx;

    /* The task's own PID namespace membership (kernel/proc/pidns.c).  The
     * namespace a fork() places children in lives in nsproxy, because
     * setns(CLONE_NEWPID) changes only that half.  NULL means the initial
     * namespace; a non-NULL pointer owns one reference. */
    struct pid_namespace *pid_ns;
    /* One id per namespace LEVEL the task is visible in.  Level 0 is the
     * initial namespace and is task_t::pid itself; entries 1..pid_ns_level
     * are the container-local ids. */
    int          ns_pid[PID_MAX_LEVELS];
    int          pid_ns_level;

    /* Kernel keyring subsystem (kernel/security/keyring.c).  Owning reference to a
     * keyring object, shared with children at fork and released at teardown. */
    void           *session_keyring;

    /* Seccomp state (kernel/security/seccomp.c): SECCOMP_MODE_* plus a refcounted
     * newest-first classic-BPF filter chain shared with children at fork. */
    void           *seccomp_chain;
    uint32_t        seccomp_mode;

    /* Landlock LSM ruleset list (kernel/security/landlock.c), process-local. */
    void           *landlock_rulesets;

    /* Capability envelope (kernel/abi/linux/envelope.c): budgeted-capability
     * policy attached to this Linux-ABI process by its supervisor.  NULL =
     * unenveloped (the mediation fast path).  Survives fork (shared refcount)
     * and execve; a process cannot shed it.  See docs/zh/research/05. */
    void           *envelope;

    /* Restartable sequences (rseq(2)): user-registered per-thread rseq area
     * and signature.  0 when not registered. */
    uintptr_t       rseq_area;
    uint32_t        rseq_sig;
    uint32_t        rseq_flags;

    /* Syscall-restart block (SYS_restart_syscall): nr+args recorded by the
     * dispatcher on the -ERESTARTSYS accepted-restart rewind, replayed by
     * SYS_restart_syscall, invalidated when any other syscall dispatches
     * first.  Not inherited across fork. */
    int             restart_active;
    uint64_t        restart_nr;
    uint64_t        restart_args[6];

    /* ioprio_get/ioprio_set(2): the encoded I/O priority (class<<13 | data). */
    int             ioprio;
    /* pkey_alloc/pkey_mprotect(2): allocated protection keys bitmap. */
    uint32_t        pkey_bitset;
#ifdef CONFIG_XLATOR
    /* Set when execve re-execed this task through a foreign-architecture
     * translator (kernel/proc/exec.c).  A qemu-user style translator has
     * to JIT guest code into an RWX buffer, so this is the one task
     * allowed past the user W^X gate in mm_wx_filter_prot().  Only the
     * kernel sets it, on the re-exec path, and it is deliberately not
     * inherited across fork: a child that is itself foreign has to go
     * through execve and the same check again.
     *
     * Conditional on CONFIG_XLATOR (like the NOMMU fields above) so that a
     * build with no translator channel does not carry the byte. */
    uint8_t         xlator_host;
#endif

    /* Cgroup resource control */
    struct cg_node *cgroup;
    uint32_t        cpus_allowed;
    int             cg_throttled;
    uint64_t        cg_cpu_start;

    completion_t vfork_done;

    /* Scheduler-private A20 park/wake state.  park_lock serializes the
     * transitions between PREPARING/PARKED/WOKEN and IDLE plus the timer
     * register/cancel (park_lock -> timer_heap lock) and the runqueue
     * enqueue in the wake path (park_lock -> runq lock).  It must never be
     * held while acquiring tasklist_lock, and never held while acquiring
     * another task's park_lock except through proc_lock_two_tasks(), which
     * imposes the ascending task-pointer order. */
    spinlock_t         park_lock;
    uint64_t           wait_seq;
    uint64_t           wait_deadline;
    int                wait_timer_index;
    int                alarm_timer_index;
    proc_park_state_t  park_state;
    proc_wait_mode_t   wait_mode;
    proc_wake_reason_t wake_reason;
    /* Lifecycle phase is initialized before global-list publication and is
     * changed under tasklist_lock/park_lock at the corresponding boundaries. */
    uint32_t           lifecycle_phase;
    /* Appended to preserve all existing task_t offsets (including assembly
     * context fields). Serializes deadline publication/snapshot on 32-bit. */
    spinlock_t         eevdf_deadline_lock;
    /* RR elapsed/remaining state is serialized by park_lock across ticks,
     * context switches, and remote policy changes. */
    uint64_t           rt_rr_remaining;
    uint64_t           rt_rr_last_account;
    /* Authoritative user thread-pointer bases (x86_64 consumers only).  The
     * syscall entry zeroes the trap-frame copies, so the values that survive
     * a context switch must live here, not in a frame that is rebuilt on
     * every trap.  Appended to preserve all existing task_t offsets. */
    uint64_t           arch_tls_fs_base;
    uint64_t           arch_tls_gs_base;
    /* Appended so every existing task_t offset (including assembly-visible
     * context fields) is unchanged. */
    /* RT priority inheritance (CMSIS-RTOS2 / any fixed-priority personality).
     * Owned by the scheduler so the donation, its base snapshot and restore
     * are one implementation instead of per-library user-space state. */
    spinlock_t         pi_lock;          /* serializes donate/restore per task */
    uint32_t           pi_boosted;       /* base saved in pi_saved_* */
    uint32_t           pi_rt_priority;   /* highest donated RT priority, 0 = none */
    int                pi_saved_policy;
    int                pi_saved_priority;
    int                pi_saved_nice;
    int                pi_saved_reset_on_fork;
    /* Per-task scheduler lock (osKernelLock).  While non-zero, the IRQ and
     * syscall preemption points defer a pending reschedule. */
    uint32_t           sched_lock_depth;
    /* SCHED_DEADLINE (EDF) state, in kernel ticks.  The ready list is sorted
     * by absolute deadline; a task whose runtime is exhausted moves to the
     * per-CPU throttle list until its next period begins.  Serialized by the
     * owning runqueue lock and by park_lock for attribute changes. */
    uint64_t           dl_runtime;
    uint64_t           dl_deadline;
    uint64_t           dl_period;
    uint64_t           dl_remaining;
    uint64_t           dl_period_start;
    uint64_t           dl_next_release;
    uint32_t           dl_throttled;
    uint32_t           dl_admitted;
    uint32_t           dl_overrun;   /* missed an absolute deadline */
    uint32_t           dl_pad;
    struct task_t     *dl_ready_next;
    struct task_t     *dl_throttle_next;
    /* Cross-thread suspend/resume.  suspend_pending is set by another task
     * and consumed at the target's next syscall/IRQ-return safe point;
     * cmsis_suspend distinguishes this from job-control STOPPED so SIGCONT
     * and parent wait status cannot resume a CMSIS-suspended thread. */
    uint32_t           suspend_pending;
    uint32_t           cmsis_suspend;
    /* Group leader: generation serialization outside tasklist_lock; state
     * writes hold tasklist_lock and publish atomically to stop safe points.
     * state: bit 0 active, bit 1 reported, upper bits SIGCONT generation. */
    spinlock_t         jobctl_lock;
    uint32_t           jobctl_state;
    uint32_t           jobctl_stop_epoch; /* member's queued stop generation */
    /* Controlling terminal belongs to the thread group. Access the leader's
     * slot through tty_control; generations invalidate detached sessions. */
    uint32_t           ctty_id;
    uint64_t           ctty_generation;
#if defined(CONFIG_ABI_LINUX) || defined(CONFIG_ABI_BOTH)
    wait_queue_t pidfd_waiters;
    int pidfd_watch_state;
#endif
} task_t;

static inline int proc_task_tgid(const task_t *task)
{
    return task ? (task->tgid > 0 ? task->tgid : task->pid) : -1;
}

_Static_assert(sizeof(proc_park_state_t) == sizeof(int32_t) &&
               sizeof(proc_wait_mode_t) == sizeof(int32_t) &&
               sizeof(proc_wake_reason_t) == sizeof(int32_t),
               "park wait C/Rust scalar ABI changed");
_Static_assert(offsetof(task_t, wait_deadline) ==
                   offsetof(task_t, wait_seq) + 8 &&
               offsetof(task_t, wait_timer_index) ==
                   offsetof(task_t, wait_seq) + 16 &&
               offsetof(task_t, alarm_timer_index) ==
                   offsetof(task_t, wait_seq) + 20 &&
               offsetof(task_t, park_state) ==
                   offsetof(task_t, wait_seq) + 24 &&
               offsetof(task_t, wake_reason) ==
                   offsetof(task_t, wait_seq) + 32,
               "task park/wait field offsets changed");

_Static_assert(offsetof(task_t, kstack) == 0,
               "task_t.kstack must remain at assembly ABI offset 0");
_Static_assert(offsetof(task_t, kstack_base) == sizeof(uintptr_t),
               "task_t.kstack_base must remain at assembly ABI offset 8/4");
_Static_assert(offsetof(task_t, trap_guard_scratch) == 2 * sizeof(uintptr_t),
               "task_t.trap_guard_scratch must remain at assembly ABI offset 16/8");
/* ARCH_TASK_TRAP_CTX_OFFSET is 0 on architectures whose trap entry does not
 * hard-code this offset; where it does, the two must agree. */
_Static_assert(ARCH_TASK_TRAP_CTX_OFFSET == 0 ||
               offsetof(task_t, trap_ctx) == ARCH_TASK_TRAP_CTX_OFFSET,
               "task_t.trap_ctx must match the arch trap entry offset");

#define PROC_SCHED_POLICY   (1U << 0)
#define PROC_SCHED_PRIORITY (1U << 1)
#define PROC_SCHED_AFFINITY (1U << 2)
#define PROC_SCHED_NICE     (1U << 3)
#define PROC_SCHED_DL       (1U << 4)

typedef struct proc_sched_config {
    uint32_t fields;
    int policy;
    int priority;
    int nice;
    uint32_t affinity;
    int reset_on_fork;
    /* SCHED_DEADLINE parameters in nanoseconds, matching Linux sched_attr.
     * A zero period means "equal to deadline" as on Linux. */
    uint64_t dl_runtime_ns;
    uint64_t dl_deadline_ns;
    uint64_t dl_period_ns;
    uint32_t dl_overrun;
} proc_sched_config_t;

/* Immutable authorization snapshot accessors (kernel/security/cred.c). */
sec_cred_t *task_cred_snapshot(const task_t *t);
void cred_snapshot_init(task_t *t);
void cred_snapshot_publish(task_t *t);
void cred_snapshot_release(task_t *t);

/* Does @t hold @cap with respect to @ns?
 *
 * This is the namespace-aware form.  Authority over a namespace belongs to
 * tasks whose own user namespace is @ns or an ancestor of it; a process that
 * unshared CLONE_NEWUSER has a full capability set in its new namespace but
 * none in the namespace it came from.  See userns_capable(). */
static inline int proc_has_cap_in_ns(const task_t *t, user_namespace_t *ns, int cap)
{
    if (!t) return 1;   /* kernel threads carry the initial credentials */
    if (!ns || cap < 0 || cap >= 64) return 0;
    return userns_capable(t, ns, cap);
}

/* Does @t hold @cap in the initial (host) user namespace?
 *
 * Almost every caller is guarding a host-global resource: a mount, a module,
 * a raw socket, another process's memory.  Such a check must use the initial
 * namespace, exactly like Linux's capable().  Reading the raw cap_effective
 * word here would let unshare(CLONE_NEWUSER) manufacture host root, because
 * userns_unshare() fills that word with all ones inside the new namespace.
 * Namespace-scoped callers use proc_has_cap_in_ns() with the namespace that
 * owns the resource instead. */
static inline int proc_has_cap(const task_t *t, int cap)
{
    if (!t) return 1;   /* kernel threads carry the initial credentials */
    if (cap < 0 || cap >= 64) return 0;
    /* Fast path: a task that never entered a user namespace has the initial
     * namespace as its own, so the scoping walk is a single bit test.  This is
     * the overwhelmingly common case and keeps the DAC hot path unchanged. */
    user_namespace_t *own = ((task_t *)t)->nsproxy
        ? __atomic_load_n(&((task_t *)t)->nsproxy->user_ns, __ATOMIC_ACQUIRE)
        : NULL;
    if (!own) {
        sec_cred_t *sc = task_cred_snapshot(t);
        return sc && (sc->v.cap_effective & (1ULL << cap)) != 0;
    }
    return userns_capable(t, userns_init_ns(), cap);
}

/* Charge the calling task for one read/write of `bytes` transferred.
 * `to_device` selects the block-layer counter, which is only meaningful
 * once a request actually reaches the device. */
void proc_io_account(uint64_t rbytes, uint64_t wbytes,
                     uint64_t read_to_device, uint64_t write_to_device);

/* /proc/loadavg sampling.  Call proc_loadavg_tick() from the scheduler tick;
 * proc_loadavg_snapshot() reports the EMAs in Q16 fixed point plus the
 * instantaneous running/total task counts. */
void proc_loadavg_tick(void);
void proc_loadavg_snapshot(uint64_t *avg1, uint64_t *avg5, uint64_t *avg15,
                           unsigned *running, unsigned *total, int *max_pid);

/* ---- Process management API ---- */
void     proc_init(void);
void     proc_init_secondary(unsigned cpu_id);
void     idle_loop(void) NORETURN;
task_t  *proc_current(void);
void     proc_sleep_until(uint64_t wake_time);
/*
 * SMP_RUNQUEUE_PREEMPT_PROTOCOL:
 * Reschedule requests are persistent per-CPU state. Architecture IPI handlers
 * only acknowledge notification; scheduling is consumed by a common trap or
 * syscall return safe point, a timer-return safe point, or an explicit sched().
 */
void     proc_sched_handle_reschedule_ipi(void);
void     proc_sched_tick(int from_user);
void     proc_sched_pi_boost(task_t *owner, task_t *pi_waiter);
void     proc_sched_pi_unboost(task_t *owner);
uint64_t proc_runq_load_sum(void);
void     proc_get_cpu_times(unsigned cpu, uint64_t *user, uint64_t *system,
                            uint64_t *idle);
void     proc_sched_request_current(void);
int      proc_sched_safe_point(void);
/* Called by the trap layer at the IRQ return point; yields the current task
 * when this CPU is preemptible and a reschedule is pending.  Never called from
 * a synchronous-exception path -- see kernel/core/trap.c. */
void     kernel_preempt_at_irq_return(void);
/*
 * TASK_REFERENCE_LIFETIME:
 * proc_find_get() returns a referenced task which remains valid after the PID
 * lock is released. Every successful lookup must be paired with proc_put().
 * proc_get() is for scheduler/wait/timer owners which already have a live task.
 */
task_t  *proc_get(task_t *task);
void     proc_put(task_t *task);
task_t  *proc_find_get(int pid);
mm_struct_t *proc_task_get_mm(task_t *task);
int proc_task_may_access(const task_t *caller, const task_t *target);
int      proc_pid_max(void);
int      proc_set_pid_max(int value);
void     proc_get_vm_stats(proc_vm_stats_t *stats);
size_t   proc_format_pidmap(char *buf, size_t bufsz);
int      proc_alloc(void (*entry)(void));
/* Initialize architecture/loader-owned state before exposing a runnable task. */
int      proc_alloc_deferred(void (*entry)(void));
/* Detached kernel workers do not inherit user process resources. */
int      proc_alloc_detached(void (*entry)(void));
int      proc_alloc_user(uintptr_t entry, vaddr_t sp, pt_root_t *pgdir);
enum {
    PROC_USER_IMAGE_DEFER_READY = 1,
    PROC_USER_IMAGE_BOOT_INIT = 2,
};
int      proc_alloc_user_image(uintptr_t entry, vaddr_t sp, pt_root_t *pgdir,
                               struct mm_seg *mmap, vaddr_t brk,
                               vaddr_t stack_top, size_t total_vm,
                               vaddr_t tls_tp
#ifdef CONFIG_NOMMU
                          , void **nommu_allocs, const size_t *nommu_alloc_sizes,
                           const uint8_t *nommu_alloc_types, int num_nommu_allocs
#endif
                          , int create_flags);
/* Publish a fully initialized task created with defer_ready=1. */
void     proc_publish_deferred_task(task_t *task);
void     proc_free_pid(int pid);
void     proc_exit(int exit_code) NORETURN;
void     proc_exit_group(int exit_code) NORETURN;
void     proc_exec_terminate_siblings(task_t *self);
void     proc_force_exit(task_t *t, int exit_code);
void     proc_check_exit_pending(void);
int      proc_wait4_usage(int pid, task_t *target_task, int *status, int options,
                          proc_usage_t *usage);
int      proc_wait4(int pid, int *status, int options);
int      proc_wait4_task(task_t *target_task, int *status, int options);
void     proc_yield(void);
void     proc_yield_user(void);
int      proc_sched_get(task_t *t, proc_sched_config_t *out);
/* May yield when the current task excludes its executing CPU. That case
 * requires IRQs enabled and no spinlock/hardirq context; migration is only
 * published after the old kernel stack has stopped executing. */
int      proc_sched_set(task_t *t, const proc_sched_config_t *config);
/*
 * RT priority inheritance.  donate() raises t to at least `priority` and
 * snapshots its base scheduling attributes on the first donation; restore()
 * puts the snapshot back.  Both are scheduler-owned so every personality
 * (CMSIS-RTOS2, vendor HALs) shares the same donation/restore path.
 */
int      proc_sched_rt_donate(task_t *t, int priority);
int      proc_sched_rt_restore(task_t *t);
/* Drop SCHED_DEADLINE admission/throttle state at task destruction. */
void     proc_sched_dl_release(task_t *t);
/*
 * Per-task scheduler lock used by osKernelLock().  mode is one of
 * PROC_SCHED_LOCK_ACQUIRE / RELEASE / RESTORE; returns the previous depth.
 * Releasing to zero consumes a pending reschedule through the normal safe
 * point.  Interrupts still run; a blocking call while locked is an
 * application error, as in CMSIS-RTOS2.
 */
#define PROC_SCHED_LOCK_ACQUIRE 0
#define PROC_SCHED_LOCK_RELEASE 1
#define PROC_SCHED_LOCK_RESTORE 2
int      proc_sched_lock_set(int mode, int depth);
/* Cross-thread suspend/resume (CMSIS osThreadSuspend/osThreadResume). */
int      proc_sched_suspend_task(task_t *t);
int      proc_sched_resume_task(task_t *t);
int      proc_sched_priority_range(int policy, int *min, int *max);
uint32_t proc_sched_effective_affinity(task_t *t);
void     sched(void);
void     context_switch(task_t *next);
uint64_t proc_next_timer_interval(uint64_t now);
void     proc_set_alarm_expire(task_t *t, uint64_t alarm_expire);
void     sched_note_timer_deadline(uint64_t deadline);
void     sched_set_posix_deadline(uint64_t deadline);
void     proc_dump(void);
int      proc_kill(int pid, int signum);
int      proc_pgid_alive(int pgid);
/* Effective-credential DAC check used by IPC objects.  The algebra lives in
 * kernel/security/dac.c; @bypass is the caller's CAP_IPC_OWNER/CAP_SYS_ADMIN
 * decision. */
int      a20_dac_may_current(uint32_t obj_uid, uint32_t obj_cuid,
                             uint32_t obj_gid, uint32_t obj_cgid,
                             uint32_t mode, uint32_t need, int owner_only,
                             int bypass);
void     proc_set_name(task_t *t, const char *name);
void     proc_make_ready(task_t *t);
void    *proc_scratch_buffer(size_t size);

/* For execve: replace current process image */
int      proc_exec(const char *path, char *const argv[], char *const envp[]);

/* mmap/brk helpers */
vaddr_t  proc_brk(vaddr_t newbrk);
struct vfile;
vaddr_t  proc_mmap(vaddr_t addr, size_t len, int prot, int flags, int fd, long off);
/* Variant for callers already holding a vfile reference (consumed). */
vaddr_t  proc_mmap_vfile(vaddr_t addr, size_t len, int prot, int flags,
                         struct vfile *file, long off);
int      proc_munmap(vaddr_t addr, size_t len);

/* Clone (fork-like) */
int      proc_clone(uint64_t flags, vaddr_t stack, int *ptid, vaddr_t tls, int *ctid, int exit_signal);

/* Native ABI thread creation: shares address space / fd table / handle table,
 * starts at `entry` with `arg` in the first argument register. */
int proc_create_thread(uint64_t entry, uint64_t arg, vaddr_t sp, vaddr_t tls);
/* Referenced unpublished child; caller must publish or destroy and proc_put. */
int proc_create_thread_deferred(uint64_t entry, uint64_t arg, vaddr_t sp,
                                vaddr_t tls, size_t stack_size,
                                task_t **out_task);

/* Called with tasklist_lock, or before publishing the new task. Linux clone
 * threads retain their existing auto-reap path. A Native child retains its
 * exit record only while another member can join it. */
static inline int proc_native_thread_waitable(const task_t *task,
                                              const task_t *parent) {
#if (defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)) &&                \
    (!defined(CONFIG_MCU) || defined(CONFIG_MCU_NATIVE_PROGRAM))
    return task && __atomic_load_n(&task->a20_joinable, __ATOMIC_ACQUIRE) && parent && parent != task &&
           parent->tgid == task->tgid;
#else
    (void)task;
    (void)parent;
    return 0;
#endif
}

/* Global task-list membership (task_list_head/tail, ->all_next/->all_prev) and
 * the parent/children/sibling plus thread-group chains are guarded by
 * tasklist_lock, which does NOT protect scheduling state. */
task_t *proc_first_task_locked(void);
task_t *proc_next_task_locked(task_t *t);

/*
 * Consistent read of a task's scheduling state.
 *
 * ->state and ->on_cpu are park_lock-owned (INV-P1), while ->on_rq/->cpu_id are
 * runq_lock-owned and ->dispatching/->owner_cpu are published under the
 * runqueue lock (INV-P2/INV-P4b).  A low-frequency reader that walks the task
 * list under tasklist_lock must NOT read those fields directly: doing so has no
 * synchronisation relationship with any writer.  Take a snapshot instead.
 */
typedef struct proc_task_sched_state {
    proc_state_t state;
    int          on_cpu;
    int          task_on_rq;
    int          dispatching;
    unsigned     owner_cpu;
    unsigned     task_cpu_id;
} proc_task_sched_state_t;

void proc_task_sched_state_snapshot(task_t *t, proc_task_sched_state_t *out);
/* Convenience wrapper for callers that only need ->state. */
int  proc_task_state_get(task_t *t);

#endif /* _PROC_H */
