/*
 * A20OS core — handle table (capability store).
 *
 * Ownership principle: the handle table is an internal capability
 * mechanism; the Native ABI syscall layer wraps it.  Internal code must
 * include this header, never anything under abi/.
 */
#ifndef _IPC_HANDLE_TABLE_H
#define _IPC_HANDLE_TABLE_H

#include "core/types.h"
#include "core/timer.h"
#include "proc/proc.h"
#include "ipc/ipc.h"

/* Temporal sweeper cadence (docs/zh/native-abi/03-handle.md §2.6.4). */
#define A20_SWEEP_INTERVAL_TICKS  (TICKS_PER_SEC / 10 > 0 ? TICKS_PER_SEC / 10 : 1)

/* Handle-table sizing (per-task quota, M2). */
#if defined(CONFIG_MCU) && defined(CONFIG_RISCV32)
/* The RV32 trust-boundary profile starts small (the learner demos use a
 * handful of handles) and grows on demand. */
#define A20_HT_INITIAL_CAP    32
#else
#define A20_HT_INITIAL_CAP    256
#endif
/* Slot storage is chunked; the initial capacity is also the chunk size. */
#define A20_HT_CHUNK_SLOTS    A20_HT_INITIAL_CAP
/* Logical index space.  It must cover the Native fd mapping range
 * (A20_NATIVE_FD_HANDLE_BASE + MAX_FILES) so cross-ABI exec can preserve a
 * server's million descriptors; chunks are still allocated on demand. */
#define A20_HT_MAX_CAP        (2u << 20)
/* A Native process needs room for stdio/root/self and the fd-to-handle
 * mapping range (A20_NATIVE_FD_HANDLE_BASE) on top of the Linux-compatible
 * open-file budget.  Keep 64 slots of headroom so a 4096-fd Linux process can
 * still exec a Native image without dropping descriptors. */
#define A20_HT_FD_RESERVE     64u
#ifndef CONFIG_NATIVE_HANDLE_QUOTA
#define A20_HT_DEFAULT_QUOTA  (4096u + A20_HT_FD_RESERVE)
#else
#define A20_HT_DEFAULT_QUOTA  CONFIG_NATIVE_HANDLE_QUOTA
#endif
#define A20_HT_GROWTH_FACTOR  2

/* Temporal capability flags. */
#define A20_TEMPORAL_EXPIRY_ABSOLUTE  (1u << 0)
#define A20_TEMPORAL_OP_COUNT         (1u << 1)
#define A20_TEMPORAL_AUTO_CLOSE       (1u << 2)

/* Handle states (docs/zh/native-abi/03-handle.md §3.1). */
typedef enum a20_handle_state {
    A20_HS_FREE      = 0,
    A20_HS_ACTIVE    = 1,
    A20_HS_EXPIRED   = 2,
    A20_HS_CLOSING   = 3,
} a20_handle_state_t;

typedef struct a20_handle_entry {
    void           *object;
    uint16_t        type;          /* a20_object_type_t */
    uint16_t        _pad;
    a20_rights_t    rights;
    uint64_t        expiry_tick;
    uint32_t        remaining_ops;
    uint32_t        temporal_flags;
    uint8_t         security_label; /* MLS level 0..7 (Bell-LaPadula) */
    uint8_t         state;          /* a20_handle_state_t */
    uint16_t        security_categories; /* MLS category set (16 bits) */
    uint8_t         _pad2[4];
} a20_handle_entry_t;

struct a20_ht_internal;

/*
 * Native handle lifetime invariants:
 * - ACTIVE entries are usable only when the type, rights, temporal limits,
 *   and security label admit the requested operation.
 * - CLOSING and EXPIRED entries reject new lookups; FREE entries own no object
 *   reference.
 * - install/dup/transfer may preserve or reduce rights and temporal limits,
 *   but must never make a capability more permissive.
 * - NATIVE_HANDLE_CAPABILITY_CONSISTENCY_MATRIX: static gates require evidence
 *   for rights downgrade, temporal rights, security labels, close/dup/transfer,
 *   and partial delivery before this model can be marked complete.
 * - The table lock protects entry allocation, state transitions, operation
 *   count consumption, the free bitmap, and count/free_hint.
 */

/* ---- Handle table lifecycle ---- */

struct a20_ht_internal *a20_ht_create(void);
void a20_ht_destroy(struct a20_ht_internal *ht);
struct a20_ht_internal *a20_ht_get_ref(struct a20_ht_internal *ht);
void a20_ht_put_ref(struct a20_ht_internal *ht);
/* Per-process handle quota.  Independent of RLIMIT_NOFILE: lowering it never
 * closes live handles, it only rejects new installations.  Returns the quota
 * currently in force; set returns 0 or -EINVAL above A20_HT_MAX_CAP. */
uint32_t a20_ht_get_quota(struct a20_ht_internal *ht);
int a20_ht_set_quota(struct a20_ht_internal *ht, uint32_t quota);
/* Current logical capacity and live/reserved slot count (diagnostics). */
uint32_t a20_ht_capacity(struct a20_ht_internal *ht);
uint32_t a20_ht_used(struct a20_ht_internal *ht);

/* ---- Handle operations ---- */
/* Install a new reference to stable task identity. Caller pins task. A type
 * of INVALID in task_get accepts TASK/THREAD; DEBUG selects debug sessions. */
int64_t a20_handle_install_task(struct a20_ht_internal *ht, task_t *task,
                                uint16_t type, a20_rights_t rights);
int64_t a20_handle_task_get(struct a20_ht_internal *ht, a20_handle_t handle,
                            uint16_t type, a20_rights_t rights, task_t **out);

int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                           uint16_t type, a20_rights_t rights);
int64_t a20_handle_install_temporal(struct a20_ht_internal *ht, void *object,
                                     uint16_t type, a20_rights_t rights,
                                     uint64_t expiry_tick,
                                     uint32_t remaining_ops,
                                     uint32_t temporal_flags,
                                     uint8_t security_label);
int64_t a20_handle_install_at_temporal(struct a20_ht_internal *ht,
                                       a20_handle_t slot, void *object,
                                       uint16_t type, a20_rights_t rights,
                                       uint64_t expiry_tick,
                                       uint32_t remaining_ops,
                                       uint32_t temporal_flags,
                                       uint8_t security_label);
int64_t a20_handle_lookup_internal(struct a20_ht_internal *ht, a20_handle_t h,
                                     uint16_t expected_type,
                                     a20_rights_t required_rights,
                                     a20_handle_entry_t *out);
int64_t a20_handle_lookup_ref_internal(struct a20_ht_internal *ht,
                                        a20_handle_t h,
                                        uint16_t expected_type,
                                        a20_rights_t required_rights,
                                        a20_handle_entry_t *out);
/* Task-like variants accept TASK or THREAD handles (threads are
 * task-like objects; docs/zh/native-abi/09-native-abi-deepening.md §8). */
int64_t a20_handle_lookup_task_like(struct a20_ht_internal *ht,
                                    a20_handle_t h,
                                    a20_rights_t required_rights,
                                    a20_handle_entry_t *out);
int64_t a20_handle_lookup_ref_task_like(struct a20_ht_internal *ht,
                                        a20_handle_t h,
                                        a20_rights_t required_rights,
                                        a20_handle_entry_t *out);
int64_t a20_handle_remove(struct a20_ht_internal *ht, a20_handle_t h);
int64_t a20_handle_reserve_many(struct a20_ht_internal *ht,
                                a20_handle_t *handles, uint32_t count);
void a20_handle_abort_reserved(struct a20_ht_internal *ht,
                               a20_handle_t *handles, uint32_t count);
int64_t a20_handle_commit_reserved_temporal(struct a20_ht_internal *ht,
                                            a20_handle_t h, void *object,
                                            uint16_t type, a20_rights_t rights,
                                            uint64_t expiry_tick,
                                            uint32_t remaining_ops,
                                            uint32_t temporal_flags,
                                            uint8_t security_label,
                                            uint16_t security_categories);
int64_t a20_handle_set_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                uint64_t expiry_tick, uint32_t remaining_ops,
                                uint32_t temporal_flags);
int64_t a20_handle_get_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                uint64_t *expiry_tick, uint32_t *remaining_ops,
                                uint32_t *temporal_flags);
int64_t a20_handle_set_label(struct a20_ht_internal *ht, a20_handle_t h,
                             uint8_t label, uint16_t categories);
/* Install a handle carrying an explicit MLS classification.  The plain
 * install/install_at entry points use category set 0 for new objects. */
int64_t a20_handle_install_temporal_class(
    struct a20_ht_internal *ht, void *object, uint16_t type,
    a20_rights_t rights, uint64_t expiry_tick, uint32_t remaining_ops,
    uint32_t temporal_flags, uint8_t security_label,
    uint16_t security_categories);
int64_t a20_handle_install_at_temporal_class(
    struct a20_ht_internal *ht, a20_handle_t slot, void *object,
    uint16_t type, a20_rights_t rights, uint64_t expiry_tick,
    uint32_t remaining_ops, uint32_t temporal_flags,
    uint8_t security_label, uint16_t security_categories);

/* ---- Per-task accessors ---- */

struct a20_ht_internal *task_get_a20_ht(task_t *t);
struct a20_ht_internal *task_get_a20_ht_ref(task_t *t);
uint8_t a20_ht_get_label(struct a20_ht_internal *ht);
uint16_t a20_ht_get_categories(struct a20_ht_internal *ht);
/* Atomic packed clearance: level | (categories << 8). */
uint32_t a20_ht_get_clearance(struct a20_ht_internal *ht);
/* Fixed at task creation; never raised by a runtime syscall. */
uint32_t a20_ht_get_ceiling(struct a20_ht_internal *ht);
void a20_ht_set_ceiling(struct a20_ht_internal *ht, uint8_t level,
                        uint16_t categories);
/* Biba integrity level (0..A20_INTEGRITY_MAX). */
uint32_t a20_ht_get_integrity(struct a20_ht_internal *ht);
void a20_ht_set_integrity(struct a20_ht_internal *ht, uint32_t integrity);
void a20_ht_set_label(struct a20_ht_internal *ht, uint8_t label);
/* Raise-only and ceiling-bounded.  Returns 0 or -A20_ERR_ACCESS. */
int a20_ht_set_clearance(struct a20_ht_internal *ht, uint8_t level,
                         uint16_t categories);

/* Checkpoint-based signal simulation (no async signals on the native ABI). */
void     a20_ht_sig_pend(struct a20_ht_internal *ht, int sig);
uint64_t a20_ht_sig_take(struct a20_ht_internal *ht);
uint64_t a20_ht_sig_blocked(struct a20_ht_internal *ht);
uint64_t a20_ht_sig_set_blocked(struct a20_ht_internal *ht, uint64_t mask);

/* Optional thread checkpoints. The table lock protects both the process
 * queue and these per-task fields. Caller holds a live task reference. */
void a20_thread_sig_pend(task_t *task, int sig);
uint64_t a20_thread_sig_check(task_t *task, uint32_t flags, uint64_t selected);
uint64_t a20_thread_sig_mask(task_t *task, uint64_t mask, int query);

/* Temporal sweeper. */
void a20_temporal_sweep(struct a20_ht_internal *ht);
void a20_temporal_sweep_all(void);

#endif /* _IPC_HANDLE_TABLE_H */
