#if !defined(CONFIG_MCU) || defined(CONFIG_MCU_NATIVE_PROGRAM)
/*
 * A20OS Native ABI — Handle table implementation.
 * Design reference: docs/zh/native-abi/03-handle.md §2
 * Design inspiration: unified kernel-object handles with a rights model and
 * capability-transfer semantics; see docs/zh/ACKNOWLEDGMENTS.md §3.
 * NATIVE_HANDLE_CAPABILITY_TEST_CONTRACT: lookup/install/remove paths are the
 * checked surface for rights downgrade, temporal limits, labels, close/dup/
 * transfer, and partial-delivery consistency gates.
 */
#include "core/types.h"
#include "uapi/a20/task_signal.h"
#include "core/string.h"
#include "core/lock.h"
#include "core/refcount.h"
#include "core/klog.h"
#include "core/panic.h"
#include "core/defs.h"
#include "core/timer.h"
#include "core/slot_arena.h"
#include "mm/slab.h"
#include "fs/vfs.h"
#include "fs/locks.h"
#include "abi/native/types.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/ipc_internal.h"
#include "abi/native/handle_table.h"
#include "abi/native/vmo.h"
#include "abi/native/objects.h"
#include "ipc/objstats.h"
#include "security/mls.h"
#include "security/biba.h"
#include "proc/proc.h"
#include "handle_table.h"
#include "proc/signal_core.h"
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
#include "handle_slot.h"
#endif
_Static_assert(sizeof(a20_handle_entry_t) == (sizeof(void *) == 8 ? 48 : 40), "handle entry ABI size mismatch");
/* AAPCS32 and RV32-ILP32D align the uint64_t members to eight while pointers
 * stay four bytes wide; __alignof__(uint64_t) is the ABI property that
 * distinguishes them from ILP32 ABIs packing 64-bit aggregates to four, so
 * the C and Rust views can be compared without naming an architecture. */
_Static_assert(__alignof__(a20_handle_entry_t) == __alignof__(uint64_t), "handle entry ABI alignment mismatch");
_Static_assert(__builtin_offsetof(a20_handle_entry_t, type) == sizeof(void *), "handle entry type offset mismatch");
_Static_assert(__builtin_offsetof(a20_handle_entry_t, rights) == (sizeof(void *) == 8 ? 16 : 8), "handle entry rights offset mismatch");
_Static_assert(__builtin_offsetof(a20_handle_entry_t, expiry_tick) == (sizeof(void *) == 8 ? 24 : 16), "handle entry expiry offset mismatch");
_Static_assert(__builtin_offsetof(a20_handle_entry_t, remaining_ops) == (sizeof(void *) == 8 ? 32 : 24), "handle entry budget offset mismatch");
_Static_assert(__builtin_offsetof(a20_handle_entry_t, security_label) == (sizeof(void *) == 8 ? 40 : 32), "handle entry label offset mismatch");
_Static_assert(__builtin_offsetof(a20_handle_entry_t, state) == (sizeof(void *) == 8 ? 41 : 33), "handle entry state offset mismatch");

struct a20_ht_internal {
    /* Chunked slot storage shared with the Linux fd high region.  Entry
     * payloads and Linux fd slots both use the same bitmap/hint/chunk
     * allocator; the ABI-specific table only adds entry semantics. */
    struct slot_arena  slots;
    spinlock_t          lock;
    /* Packed MLS clearance: level in bits 0..2, categories in 8..23.  One
     * atomic word so a lookup cannot observe a level from one transition and
     * a category set from another. */
    uint32_t            security_clearance;
    /* Packed ceiling fixed by the creator.  Defaults to the top of the
     * lattice so legacy v1-v4 tasks retain their old self-raise behavior. */
    uint32_t            security_ceiling;
    /* Biba integrity level (0..3).  Independent of BLP clearance. */
    uint32_t            security_integrity;
    refcount_t          refcount;       /* shared by all threads of a process */
    struct a20_ht_internal *registry_next; /* global sweeper registry */
    /* Checkpoint-based signal simulation (native ABI has no async signals).
     * bit n == signal n; SIGKILL (9) is handled immediately, never queued. */
    uint64_t            sig_pending;
    uint64_t            sig_blocked;
};

/* ---- Capability revocation groups ----
 * A revocation id is carried in the high 24 bits of entry->temporal_flags;
 * the low three bits retain the ordinary temporal flags.  Keeping the id in
 * the existing temporal_flags field means dup, spawn, channel transfer and
 * temporal queries already propagate it without changing any wire layout.
 * Channel endpoint handles intentionally do not carry CONTROL, so the
 * make/revoke control operations require TRANSFER instead.
 */
#define A20_TEMPORAL_KNOWN_FLAGS \
    (A20_TEMPORAL_EXPIRY_ABSOLUTE | A20_TEMPORAL_OP_COUNT | A20_TEMPORAL_AUTO_CLOSE)
#define A20_REVOKE_ID_SHIFT 8U
#define A20_REVOKE_ID_MASK (0xFFFFFFu << A20_REVOKE_ID_SHIFT)
#define A20_REVOKE_TOKEN_MAX 1024U

struct a20_revoke_token {
    uint32_t id;
    uint32_t refs;
    uint8_t  used;
    uint8_t  revoked;
};

static spinlock_t g_revoke_lock = SPINLOCK_INIT;
static struct a20_revoke_token g_revoke_tokens[A20_REVOKE_TOKEN_MAX];
static uint32_t g_revoke_next_id;

static inline uint32_t revoke_id_from_flags(uint32_t flags)
{
    return (flags & A20_REVOKE_ID_MASK) >> A20_REVOKE_ID_SHIFT;
}

static inline uint32_t revoke_flags_from_id(uint32_t id)
{
    return (id << A20_REVOKE_ID_SHIFT) & A20_REVOKE_ID_MASK;
}

static int revoke_token_create(uint32_t *out_id)
{
    uint64_t flags = spin_lock_irqsave(&g_revoke_lock);
    int slot = -1;
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        if (!g_revoke_tokens[i].used) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_revoke_lock, flags);
        return -1;
    }
    uint32_t id = g_revoke_next_id;
    int found = 0;
    for (uint32_t tries = 0; tries < A20_REVOKE_TOKEN_MAX; tries++) {
        id = (id + 1U) & 0xFFFFFFU;
        if (id == 0)
            id = 1;
        int collision = 0;
        for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
            if (g_revoke_tokens[i].used && g_revoke_tokens[i].id == id) {
                collision = 1;
                break;
            }
        }
        if (!collision) {
            found = 1;
            break;
        }
    }
    if (!found) {
        spin_unlock_irqrestore(&g_revoke_lock, flags);
        return -1;
    }
    struct a20_revoke_token *tok = &g_revoke_tokens[slot];
    tok->id = id;
    tok->refs = 1;
    tok->used = 1;
    tok->revoked = 0;
    g_revoke_next_id = id;
    spin_unlock_irqrestore(&g_revoke_lock, flags);
    *out_id = id;
    return 0;
}

static int revoke_token_ref(uint32_t id)
{
    if (!id)
        return 0;
    uint64_t flags = spin_lock_irqsave(&g_revoke_lock);
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        if (g_revoke_tokens[i].used && g_revoke_tokens[i].id == id) {
            g_revoke_tokens[i].refs++;
            spin_unlock_irqrestore(&g_revoke_lock, flags);
            return 0;
        }
    }
    /* An in-flight channel message can outlive every sender-side handle.
     * Revive an unrevoked tombstone so delivery still works; a revoked
     * tombstone (or a reused slot with another id) stays fail-closed. */
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        struct a20_revoke_token *tok = &g_revoke_tokens[i];
        if (!tok->used && tok->id == id && !tok->revoked) {
            tok->used = 1;
            tok->refs = 1;
            spin_unlock_irqrestore(&g_revoke_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_revoke_lock, flags);
    return -1;
}

static void revoke_token_put(uint32_t id)
{
    if (!id)
        return;
    uint64_t flags = spin_lock_irqsave(&g_revoke_lock);
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        struct a20_revoke_token *tok = &g_revoke_tokens[i];
        if (tok->used && tok->id == id) {
            if (tok->refs > 0)
                tok->refs--;
            if (tok->refs == 0)
                tok->used = 0; /* keep id/revoked as a tombstone */
            break;
        }
    }
    spin_unlock_irqrestore(&g_revoke_lock, flags);
}

static int revoke_token_is_revoked(uint32_t id)
{
    if (!id)
        return 0;
    uint64_t flags = spin_lock_irqsave(&g_revoke_lock);
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        if (g_revoke_tokens[i].used && g_revoke_tokens[i].id == id) {
            int revoked = g_revoke_tokens[i].revoked != 0;
            spin_unlock_irqrestore(&g_revoke_lock, flags);
            return revoked;
        }
    }
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        if (!g_revoke_tokens[i].used && g_revoke_tokens[i].id == id) {
            int revoked = g_revoke_tokens[i].revoked != 0;
            spin_unlock_irqrestore(&g_revoke_lock, flags);
            return revoked;
        }
    }
    spin_unlock_irqrestore(&g_revoke_lock, flags);
    /* A non-zero id without a live token is treated as revoked (fail closed). */
    return 1;
}

static int revoke_token_mark_revoked(uint32_t id)
{
    if (!id)
        return -1;
    uint64_t flags = spin_lock_irqsave(&g_revoke_lock);
    for (uint32_t i = 0; i < A20_REVOKE_TOKEN_MAX; i++) {
        if (g_revoke_tokens[i].used && g_revoke_tokens[i].id == id) {
            g_revoke_tokens[i].revoked = 1;
            spin_unlock_irqrestore(&g_revoke_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_revoke_lock, flags);
    return -1;
}

static void *ht_slot_alloc(size_t bytes, void *ctx)
{
    (void)ctx;
#ifdef CONFIG_MCU
    /* The fixed-heap MCU allocator has no sleeping backend and is called with
     * the table lock held as before. */
    return kmalloc(bytes);
#else
    return kmalloc_atomic(bytes);
#endif
}

static void ht_slot_free(void *ptr, void *ctx)
{
    (void)ctx;
    kfree(ptr);
}

static inline uint32_t ht_capacity(const struct a20_ht_internal *ht)
{
    return slot_arena_capacity(&ht->slots);
}

static inline uint32_t ht_count(const struct a20_ht_internal *ht)
{
    return slot_arena_used(&ht->slots);
}

static inline uint32_t ht_quota(const struct a20_ht_internal *ht)
{
    return slot_arena_quota(&ht->slots);
}

static inline a20_handle_entry_t *ht_entry(const struct a20_ht_internal *ht,
                                            uint32_t slot)
{
    if (slot >= ht_capacity(ht))
        return NULL;
    void *chunk = slot_arena_slot_payload(&ht->slots, slot);
    if (!chunk)
        return NULL;
    return (a20_handle_entry_t *)((uint8_t *)chunk +
        (size_t)(slot & (A20_HT_CHUNK_SLOTS - 1U)) *
            sizeof(a20_handle_entry_t));
}

/* ---- Global handle-table registry (sweeper) ----
 * Every live handle table is linked here so a20_temporal_sweep_all() can
 * enforce AUTO_CLOSE semantics without knowing about tasks.  Lock ordering:
 * registry lock → per-table lock (never the reverse). */
static spinlock_t g_a20_ht_registry_lock = SPINLOCK_INIT;
static struct a20_ht_internal *g_a20_ht_registry;

extern void a20_timer_object_ref(int slot);
extern void a20_timer_object_release(int slot);

/* a20_object_is_vfile_backed / a20_object_ref / a20_object_release live in
 * kernel/ipc/a20_object.c (always compiled; see that file's header comment). */

static uint64_t a20_current_tick(void)
{
    return timer_get_ticks();
}

static inline a20_rights_t a20_effective_rights(const a20_handle_entry_t *e)
{
    if (e->expiry_tick > 0 && a20_current_tick() >= e->expiry_tick)
        return 0;
    if ((e->temporal_flags & A20_TEMPORAL_OP_COUNT) && e->remaining_ops == 0)
        return 0;
    return e->rights;
}

/*
 * a20_blp_read_ok  — No Read Up (docs/zh/native-abi/06-security.md §5.2).
 * Process label must dominate object label: ℓ(p) ≥ ℓ(o).
 */
static inline int a20_blp_read_ok(uint8_t proc_label, uint8_t obj_label)
{
    return proc_label >= obj_label;
}

/*
 * a20_blp_write_ok — No Write Down (docs/zh/native-abi/06-security.md §5.2).
 * Process label must be dominated by object label: ℓ(p) ≤ ℓ(o).
 */
static inline int a20_blp_write_ok(uint8_t proc_label, uint8_t obj_label)
{
    return proc_label <= obj_label;
}

uint32_t a20_ht_get_clearance(struct a20_ht_internal *ht)
{
    if (!ht)
        return 0;
    return __atomic_load_n(&ht->security_clearance, __ATOMIC_ACQUIRE);
}

uint32_t a20_ht_get_ceiling(struct a20_ht_internal *ht)
{
    if (!ht)
        return 0;
    return __atomic_load_n(&ht->security_ceiling, __ATOMIC_ACQUIRE);
}

uint32_t a20_ht_get_integrity(struct a20_ht_internal *ht)
{
    if (!ht)
        return 0;
    return __atomic_load_n(&ht->security_integrity, __ATOMIC_ACQUIRE);
}

void a20_ht_set_integrity(struct a20_ht_internal *ht, uint32_t integrity)
{
    if (!ht || integrity > A20_INTEGRITY_MAX)
        return;
    __atomic_store_n(&ht->security_integrity, integrity, __ATOMIC_RELEASE);
}

/* Creation-time only.  A live task never receives a new ceiling: lowering it
 * after the task observed high-classification state would not retract that
 * observation, and raising it would bypass the supervisor's fixed bound. */
void a20_ht_set_ceiling(struct a20_ht_internal *ht, uint8_t level,
                        uint16_t categories)
{
    if (!ht || level > MLS_LEVEL_MAX)
        return;
    __atomic_store_n(&ht->security_ceiling, mls_pack(level, categories),
                     __ATOMIC_RELEASE);
}

uint8_t a20_ht_get_label(struct a20_ht_internal *ht)
{
    return mls_level(a20_ht_get_clearance(ht));
}

uint16_t a20_ht_get_categories(struct a20_ht_internal *ht)
{
    return mls_categories(a20_ht_get_clearance(ht));
}

void a20_ht_set_label(struct a20_ht_internal *ht, uint8_t label)
{
    if (!ht || label > MLS_LEVEL_MAX)
        return;
    (void)a20_ht_set_clearance(ht, label, a20_ht_get_categories(ht));
}

/* Clearance transitions are raise-only in the dominance order and may never
 * exceed the creator-fixed ceiling: a task may add level or categories (more
 * restricted), never remove either or cross the supervisor's bound.  The
 * packed word is updated with a compare-exchange so a concurrent lookup sees
 * either the old or the new clearance, never a mixture. */
int a20_ht_set_clearance(struct a20_ht_internal *ht, uint8_t level,
                         uint16_t categories)
{
    if (!ht || level > MLS_LEVEL_MAX)
        return -A20_ERR_INVALID_ARGUMENT;
    uint32_t ceiling = __atomic_load_n(&ht->security_ceiling, __ATOMIC_ACQUIRE);
    uint32_t old = __atomic_load_n(&ht->security_clearance, __ATOMIC_ACQUIRE);
    uint32_t want = mls_pack(level, categories);
    for (;;) {
        if (!mls_clearance_transition_ok(old, ceiling, want))
            return -A20_ERR_ACCESS;
        if (__atomic_compare_exchange_n(&ht->security_clearance, &old, want,
                                        false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return 0;
    }
}

static int ht_alloc_slot(struct a20_ht_internal *ht)
{
    uint32_t slot = 0;
    int r = slot_arena_alloc_from(&ht->slots, slot_arena_hint(&ht->slots),
                                  &slot);
    return r < 0 ? r : (int)slot;
}

static void ht_free_slot(struct a20_ht_internal *ht, uint32_t slot)
{
    slot_arena_release(&ht->slots, slot);
}

static int ht_alloc_slot_at(struct a20_ht_internal *ht, uint32_t slot)
{
    return slot_arena_reserve_at(&ht->slots, slot);
}

static const a20_rights_t a20_type_rights[A20_OBJ_DEVICE_CAP + 1] = {
    [A20_OBJ_INVALID]          = 0,
    [A20_OBJ_HYP_VM] = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_CONTROL |
                      A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER,
    [A20_OBJ_HYP_VCPU] = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_CONTROL |
                        A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER,
    [A20_OBJ_TASK]             = A20_RIGHT_WAIT | A20_RIGHT_SIGNAL | A20_RIGHT_STAT |
                                 A20_RIGHT_DUP | A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL |
                                 A20_RIGHT_ADMIN | A20_RIGHT_READ | A20_RIGHT_WRITE,
    /* Threads are task-like for the native ABI: same default ceiling as
     * TASK so join/signal/debug work on THREAD handles (09 §8 rollout). */
    [A20_OBJ_THREAD]           = A20_RIGHT_WAIT | A20_RIGHT_SIGNAL | A20_RIGHT_STAT |
                                 A20_RIGHT_DUP | A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL |
                                 A20_RIGHT_ADMIN | A20_RIGHT_READ | A20_RIGHT_WRITE,
    [A20_OBJ_FILE]             = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                                 A20_RIGHT_SEEK | A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                 A20_RIGHT_EXEC | A20_RIGHT_MAP | A20_RIGHT_CONTROL,
    [A20_OBJ_DIRECTORY]        = A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_SOCKET]           = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                                 A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                 A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT | A20_RIGHT_CONTROL,
    [A20_OBJ_PIPE_ENDPOINT]    = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                                 A20_RIGHT_DUP | A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_CHANNEL_ENDPOINT] = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                                 A20_RIGHT_DUP | A20_RIGHT_TRANSFER,
    [A20_OBJ_EVENT_QUEUE]      = A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                 A20_RIGHT_CONTROL,
    [A20_OBJ_TIMER]            = A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                 A20_RIGHT_CONTROL,
    [A20_OBJ_MEMORY]           = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_EXEC |
                                 A20_RIGHT_MAP |
                                 A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                 A20_RIGHT_CONTROL,
    [A20_OBJ_DEVICE]           = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_MAP |
                                 A20_RIGHT_STAT | A20_RIGHT_SEEK | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_NAMESPACE]        = A20_RIGHT_STAT | A20_RIGHT_DUP | A20_RIGHT_TRANSFER |
                                 A20_RIGHT_CONTROL | A20_RIGHT_ADMIN,
    [A20_OBJ_DEBUG]            = A20_RIGHT_READ | A20_RIGHT_WRITE |
                                 A20_RIGHT_WAIT | A20_RIGHT_SIGNAL |
                                 A20_RIGHT_STAT | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL |
                                 A20_RIGHT_ADMIN,
    [A20_OBJ_EXT_PROG]         = A20_RIGHT_READ | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_PAGER]            = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                                 A20_RIGHT_DUP | A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_VMAR]             = A20_RIGHT_MAP | A20_RIGHT_STAT | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_MONITOR]          = A20_RIGHT_READ | A20_RIGHT_STAT | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
    [A20_OBJ_DEVICE_CAP]       = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_MAP |
                                 A20_RIGHT_STAT | A20_RIGHT_DUP |
                                 A20_RIGHT_TRANSFER | A20_RIGHT_CONTROL,
};

a20_rights_t a20_type_valid_rights(uint16_t type)
{
#ifdef CONFIG_NATIVE_TASK_HANDLES_ONLY
    if (type != A20_OBJ_TASK && type != A20_OBJ_THREAD
#ifdef CONFIG_NATIVE_FLAT_FILES
        && type != A20_OBJ_FILE
#endif
    )
        return 0;
#endif
    if (type > A20_OBJ_DEVICE_CAP) return 0;
    return a20_type_rights[type];
}

struct a20_ht_internal *a20_ht_create(void)
{
    struct a20_ht_internal *ht = kmalloc(sizeof(*ht));
    if (!ht) return NULL;
    /* kmalloc may return another process's storage: initialize checkpoint
     * state as well as slots before publishing this table. */
    memset(ht, 0, sizeof(*ht));

    ht->security_clearance = 0; /* default clearance: L, no categories */
    ht->security_ceiling = mls_pack(MLS_LEVEL_MAX, MLS_CATEGORY_MASK);
    ht->security_integrity = 0; /* untrusted until a supervisor raises it */
    refcount_set(&ht->refcount, 1);
    spin_init(&ht->lock);
    spin_set_debug(&ht->lock, "a20_handle_table", ht);
    uint32_t quota = A20_HT_DEFAULT_QUOTA;
    if (quota > A20_HT_MAX_CAP)
        quota = A20_HT_MAX_CAP;
    if (slot_arena_init(&ht->slots, A20_HT_CHUNK_SLOTS,
                        (size_t)A20_HT_CHUNK_SLOTS *
                            sizeof(a20_handle_entry_t),
                        quota, A20_HT_MAX_CAP, ht_slot_alloc,
                        ht_slot_free, NULL) < 0) {
        kfree(ht);
        return NULL;
    }
    /* The initial chunk is part of the table's contract: a later allocation
     * failure must not make the advertised initial capacity unusable. */
    if (slot_arena_prime(&ht->slots) < 0) {
        slot_arena_destroy(&ht->slots);
        kfree(ht);
        return NULL;
    }

    uint64_t rflags = spin_lock_irqsave(&g_a20_ht_registry_lock);
    ht->registry_next = g_a20_ht_registry;
    g_a20_ht_registry = ht;
    spin_unlock_irqrestore(&g_a20_ht_registry_lock, rflags);
    return ht;
}

uint32_t a20_ht_get_quota(struct a20_ht_internal *ht)
{
    if (!ht) return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint32_t quota = slot_arena_quota(&ht->slots);
    spin_unlock_irqrestore(&ht->lock, flags);
    return quota;
}

uint32_t a20_ht_capacity(struct a20_ht_internal *ht)
{
    if (!ht) return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint32_t capacity = ht_capacity(ht);
    spin_unlock_irqrestore(&ht->lock, flags);
    return capacity;
}

uint32_t a20_ht_used(struct a20_ht_internal *ht)
{
    if (!ht) return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint32_t used = ht_count(ht);
    spin_unlock_irqrestore(&ht->lock, flags);
    return used;
}

/* Sum the logical sizes of VMO handles currently held by this table.
 * Used as a conservative service memory-budget check on VMO creation; a
 * shared VMO reachable through multiple handles is counted once per handle,
 * which can only reject early, never admit over budget. */
uint64_t a20_ht_memory_bytes(struct a20_ht_internal *ht)
{
    if (!ht) return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint64_t total = 0;
    uint32_t cap = ht_capacity(ht);
    for (uint32_t slot = 0; slot < cap; slot++) {
        a20_handle_entry_t *e = ht_entry(ht, slot);
        if (!e || e->state != A20_HS_ACTIVE ||
            e->type != A20_OBJ_MEMORY || !e->object)
            continue;
        uint64_t sz = ((struct vmo *)e->object)->size;
        if (total > UINT64_MAX - sz) {
            total = UINT64_MAX;
            break;
        }
        total += sz;
    }
    spin_unlock_irqrestore(&ht->lock, flags);
    return total;
}

int a20_ht_set_quota(struct a20_ht_internal *ht, uint32_t quota)
{
    if (!ht) return -1;
    if (quota > A20_HT_MAX_CAP) return -1;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    /* Live handles above the new quota stay valid; only the next install is
     * rejected.  This mirrors lowering RLIMIT_NOFILE below open descriptors. */
    int r = slot_arena_set_quota(&ht->slots, quota);
    spin_unlock_irqrestore(&ht->lock, flags);
    return r;
}

#ifdef A20_HANDLE_SLOT_HOST_TEST
void a20_handle_host_set_quota(struct a20_ht_internal *ht, uint32_t quota)
{
    (void)a20_ht_set_quota(ht, quota);
}
#endif

void a20_ht_destroy(struct a20_ht_internal *ht)
{
    if (!ht) return;
#if !defined(CONFIG_MCU) && !defined(CONFIG_NATIVE_TASK_HANDLES_ONLY)
    fs_locks_release_native(ht, NULL);
#endif

#ifndef CONFIG_NATIVE_TASK_HANDLES_ONLY
    extern void a20_channel_trace_dump(void);
    extern void a20_channel_trace(uint32_t op, uint32_t len, void *p1,
                                  void *p2, uint32_t meta);
    a20_channel_trace(9, 0, ht, &ht->slots, 0);
    printf("[HT-DESTROY] ht=%p arena=%p cap=%u used=%u refs=%d pid=%d\n",
           (void *)ht, (void *)&ht->slots, ht_capacity(ht), ht_count(ht),
           (int)ht->refcount.value, proc_current() ? proc_current()->pid : -1);
#endif
    uint64_t rflags = spin_lock_irqsave(&g_a20_ht_registry_lock);
    struct a20_ht_internal **pp = &g_a20_ht_registry;
    while (*pp) {
        if (*pp == ht) {
            *pp = ht->registry_next;
            break;
        }
        pp = &(*pp)->registry_next;
    }
    ht->registry_next = NULL;
    spin_unlock_irqrestore(&g_a20_ht_registry_lock, rflags);

    /* The table is dead (refcount hit zero): no concurrent lookups remain.
     * Drop every entry's object reference so channels see peer_closed,
     * event queues are released and vfile fds are closed on process exit. */
    uint32_t cursor = 0;
    uint32_t slot = 0;
    while (slot_arena_next_used(&ht->slots, &cursor, &slot)) {
        a20_handle_entry_t *entry = ht_entry(ht, slot);
        void *object = NULL;
        uint16_t type = A20_OBJ_INVALID;
        uint32_t rid = 0;
        if (!entry) {
            slot_arena_release(&ht->slots, slot);
            continue;
        }
        rid = revoke_id_from_flags(entry->temporal_flags);
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
        int detached = a20_rust_handle_slot_destroy(entry, &object, &type);
#else
        int detached = 0;
        if (entry->object && entry->state != A20_HS_FREE) {
            object = entry->object;
            type = entry->type;
            entry->object = NULL;
            entry->state = A20_HS_FREE;
            detached = 1;
        }
#endif
        slot_arena_release(&ht->slots, slot);
        if (detached && rid)
            revoke_token_put(rid);
        if (detached && object) {
            a20_objstat_add(&g_a20_objstats.handles, -1);
            a20_object_release(object, type);
        }
    }
    slot_arena_destroy(&ht->slots);
    kfree(ht);
}

/*
 * The handle table is process-local: every thread created via
 * proc_create_thread (CLONE_THREAD) holds one reference.  The finalizer
 * runs when the last thread of the process drops its reference.
 */
struct a20_ht_internal *a20_ht_get_ref(struct a20_ht_internal *ht)
{
    if (!ht) return NULL;
    refcount_inc(&ht->refcount);
    return ht;
}

void a20_ht_put_ref(struct a20_ht_internal *ht)
{
    if (!ht) return;
    if (refcount_dec_and_test(&ht->refcount))
        a20_ht_destroy(ht);
}

static int ht_entry_install(struct a20_ht_internal *ht, uint32_t slot,
                            void *object, uint16_t type, a20_rights_t rights,
                            uint64_t expiry_tick, uint32_t remaining_ops,
                            uint32_t temporal_flags, uint8_t security_label,
                            uint16_t security_categories)
{
    a20_handle_entry_t *entry = ht_entry(ht, slot);
    if (!entry)
        return -A20_ERR_NO_SPACE;
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
    return a20_rust_handle_slot_install(entry, object, type, rights,
                                        expiry_tick, remaining_ops,
                                        temporal_flags, security_label,
                                        security_categories) == 1
               ? 0 : -A20_ERR_NO_SPACE;
#else
    entry->object = object;
    entry->type = type;
    entry->rights = rights;
    entry->expiry_tick = expiry_tick;
    entry->remaining_ops = remaining_ops;
    entry->temporal_flags = temporal_flags;
    entry->security_label = security_label;
    entry->security_categories = security_categories;
    entry->state = A20_HS_ACTIVE;
    return 0;
#endif
}

static int ht_alloc_error(int error)
{
    /* Match the historical handle-table contract: growth/allocation failure
     * rejects the install with NO_SPACE; callers do not observe a distinct
     * NO_MEMORY from this path. */
    (void)error;
    return -A20_ERR_NO_SPACE;
}

int64_t a20_handle_install_temporal_class(
    struct a20_ht_internal *ht, void *object, uint16_t type,
    a20_rights_t rights, uint64_t expiry_tick, uint32_t remaining_ops,
    uint32_t temporal_flags, uint8_t security_label,
    uint16_t security_categories);

int64_t a20_handle_install(struct a20_ht_internal *ht, void *object,
                           uint16_t type, a20_rights_t rights)
{
    return a20_handle_install_temporal_class(ht, object, type, rights,
                                             0, 0, 0, 0, 0);
}

/*
 * a20_handle_install_temporal — install handle inheriting temporal constraints
 * from a source handle. Enforces non-refreshability (docs/zh/native-abi/06-security.md §6.4):
 * the new handle's expiry ≤ source expiry, ops ≤ source remaining_ops.
 */
int64_t a20_handle_install_temporal_class(
    struct a20_ht_internal *ht, void *object, uint16_t type,
    a20_rights_t rights, uint64_t expiry_tick, uint32_t remaining_ops,
    uint32_t temporal_flags, uint8_t security_label,
    uint16_t security_categories)
{
    if (!ht || !object)
        return -A20_ERR_INVALID_ARGUMENT;
    if (security_label > MLS_LEVEL_MAX)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_rights_t valid = a20_type_valid_rights(type);
    if ((rights & ~valid) != 0)
        rights &= valid;

    uint32_t rid = revoke_id_from_flags(temporal_flags);
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (rid && revoke_token_ref(rid) < 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }
    if (ht_count(ht) >= ht_quota(ht)) {
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_NO_SPACE;
    }
    int slot = ht_alloc_slot(ht);
    if (slot < 0) {
        int error = ht_alloc_error(slot);
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return error;
    }
    if (ht_entry_install(ht, (uint32_t)slot, object, type, rights,
                         expiry_tick, remaining_ops, temporal_flags,
                         security_label, security_categories) < 0) {
        ht_free_slot(ht, (uint32_t)slot);
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_NO_SPACE;
    }
    a20_objstat_add(&g_a20_objstats.handles, 1);
    spin_unlock_irqrestore(&ht->lock, flags);
    return slot;
}

int64_t a20_handle_install_temporal(struct a20_ht_internal *ht, void *object,
                                     uint16_t type, a20_rights_t rights,
                                     uint64_t expiry_tick, uint32_t remaining_ops,
                                     uint32_t temporal_flags, uint8_t security_label)
{
    return a20_handle_install_temporal_class(ht, object, type, rights,
        expiry_tick, remaining_ops, temporal_flags, security_label, 0);
}

/* Install at a caller-selected slot for Native fd inheritance.  The reserved
 * range is kept separate from ordinary allocation so libc can reconstruct
 * fd-to-handle mapping from the startup count. */
int64_t a20_handle_install_at_temporal_class(
    struct a20_ht_internal *ht, a20_handle_t slot, void *object,
    uint16_t type, a20_rights_t rights, uint64_t expiry_tick,
    uint32_t remaining_ops, uint32_t temporal_flags,
    uint8_t security_label, uint16_t security_categories)
{
    if (!ht || !object || slot >= A20_HT_MAX_CAP ||
        security_label > MLS_LEVEL_MAX)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_rights_t valid = a20_type_valid_rights(type);
    if ((rights & ~valid) != 0)
        rights &= valid;

    uint32_t rid = revoke_id_from_flags(temporal_flags);
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (rid && revoke_token_ref(rid) < 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }
    if (ht_count(ht) >= ht_quota(ht)) {
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_NO_SPACE;
    }
    int r = ht_alloc_slot_at(ht, slot);
    if (r < 0) {
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return r == -EEXIST ? -A20_ERR_EXISTS : ht_alloc_error(r);
    }
    if (ht_entry_install(ht, slot, object, type, rights, expiry_tick,
                         remaining_ops, temporal_flags, security_label,
                         security_categories) < 0) {
        ht_free_slot(ht, slot);
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_NO_SPACE;
    }
    a20_objstat_add(&g_a20_objstats.handles, 1);
    spin_unlock_irqrestore(&ht->lock, flags);
    return (int64_t)slot;
}

int64_t a20_handle_install_at_temporal(struct a20_ht_internal *ht,
                                       a20_handle_t slot, void *object,
                                       uint16_t type, a20_rights_t rights,
                                       uint64_t expiry_tick,
                                       uint32_t remaining_ops,
                                       uint32_t temporal_flags,
                                       uint8_t security_label)
{
    return a20_handle_install_at_temporal_class(ht, slot, object, type,
        rights, expiry_tick, remaining_ops, temporal_flags, security_label, 0);
}

static int64_t a20_handle_lookup_ref_mode(struct a20_ht_internal *ht,
                                          a20_handle_t h,
                                          uint16_t expected_type,
                                          a20_rights_t required_rights,
                                          a20_handle_entry_t *out,
                                          int take_ref)
{
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (h >= ht_capacity(ht) || !slot_arena_is_used(&ht->slots, h)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_entry_t *e = ht_entry(ht, h);
    if (!e) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    if (e->object != NULL && e->state == A20_HS_ACTIVE) {
        uint32_t rid = revoke_id_from_flags(e->temporal_flags);
        if (rid && revoke_token_is_revoked(rid)) {
            spin_unlock_irqrestore(&ht->lock, flags);
            return -A20_ERR_ACCESS;
        }
    }
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
    int64_t result = a20_rust_handle_slot_lookup(
        e, expected_type, required_rights, a20_current_tick(), out);
#else
    int64_t result = A20_OK;
    if (e->object == NULL || e->state == A20_HS_FREE ||
        e->state == A20_HS_CLOSING) {
        result = -A20_ERR_BAD_HANDLE;
    } else if (e->state == A20_HS_EXPIRED) {
        result = -A20_ERR_EXPIRED;
    } else if (expected_type != A20_OBJ_INVALID && e->type != expected_type) {
        result = -A20_ERR_BAD_HANDLE;
    } else {
        a20_rights_t effective = a20_effective_rights(e);
        if ((effective & required_rights) != required_rights) {
            result = -A20_ERR_ACCESS;
        } else {
            uint32_t clearance = __atomic_load_n(&ht->security_clearance,
                                                 __ATOMIC_ACQUIRE);
            if (!mls_access_ok(mls_level(clearance),
                               mls_categories(clearance), e->security_label,
                               e->security_categories, required_rights)) {
                result = -A20_ERR_ACCESS;
            } else {
                if ((e->temporal_flags & A20_TEMPORAL_OP_COUNT) &&
                    e->remaining_ops > 0)
                    e->remaining_ops--;
                *out = *e;
                out->rights = effective;
            }
        }
    }
#endif
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
    if (result == A20_OK &&
        !mls_access_ok(mls_level(__atomic_load_n(&ht->security_clearance,
                                                 __ATOMIC_ACQUIRE)),
                       mls_categories(__atomic_load_n(&ht->security_clearance,
                                                      __ATOMIC_ACQUIRE)),
                       out->security_label, out->security_categories,
                       required_rights)) {
        result = -A20_ERR_ACCESS;
    }
#endif
    if (result == A20_OK && take_ref)
        a20_object_ref(out->object, out->type);
    spin_unlock_irqrestore(&ht->lock, flags);
    return result;
}

/* Task-like lookup: accept TASK or THREAD handles.  Threads became a
 * distinct object type (09-native-abi-deepening §8); every syscall that
 * operates on "some runnable thing" must take both. */
int64_t a20_handle_lookup_task_like(struct a20_ht_internal *ht,
                                    a20_handle_t h,
                                    a20_rights_t required_rights,
                                    a20_handle_entry_t *out)
{
    int64_t r = a20_handle_lookup_internal(ht, h, A20_OBJ_TASK,
                                           required_rights, out);
    if (r < 0)
        r = a20_handle_lookup_internal(ht, h, A20_OBJ_THREAD,
                                       required_rights, out);
    return r;
}

int64_t a20_handle_lookup_ref_task_like(struct a20_ht_internal *ht,
                                        a20_handle_t h,
                                        a20_rights_t required_rights,
                                        a20_handle_entry_t *out)
{
    int64_t r = a20_handle_lookup_ref_internal(ht, h, A20_OBJ_TASK,
                                               required_rights, out);
    if (r < 0)
        r = a20_handle_lookup_ref_internal(ht, h, A20_OBJ_THREAD,
                                           required_rights, out);
    return r;
}

int64_t a20_handle_lookup_internal(struct a20_ht_internal *ht, a20_handle_t h,
                                    uint16_t expected_type, a20_rights_t required_rights,
                                    a20_handle_entry_t *out)
{
    return a20_handle_lookup_ref_mode(ht, h, expected_type, required_rights, out, 0);
}

int64_t a20_handle_lookup_ref_internal(struct a20_ht_internal *ht,
                                       a20_handle_t h,
                                       uint16_t expected_type,
                                       a20_rights_t required_rights,
                                       a20_handle_entry_t *out)
{
    return a20_handle_lookup_ref_mode(ht, h, expected_type, required_rights, out, 1);
}

/*
 * a20_handle_remove — detach the entry and drop its object reference.
 * The object release runs after the table lock is dropped (the release path
 * may wake waiters or notify event queues).  Returns 0 on success or
 * -A20_ERR_BAD_HANDLE when the handle is not live.
 */
int64_t a20_handle_remove(struct a20_ht_internal *ht, a20_handle_t h)
{
    void *obj = NULL;
    uint16_t type = A20_OBJ_INVALID;

    uint64_t flags = spin_lock_irqsave(&ht->lock);
    a20_handle_entry_t *entry = ht_entry(ht, h);
    int detached = 0;
    uint32_t rid = 0;
    if (entry && slot_arena_is_used(&ht->slots, h)) {
        rid = revoke_id_from_flags(entry->temporal_flags);
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
        detached = a20_rust_handle_slot_remove(entry, &obj, &type);
#else
        if (entry->object && entry->state != A20_HS_FREE &&
            entry->state != A20_HS_CLOSING) {
            obj = entry->object;
            type = entry->type;
            entry->object = NULL;
            entry->type = A20_OBJ_INVALID;
            entry->rights = 0;
            entry->state = A20_HS_FREE;
            detached = 1;
        }
#endif
        if (detached) {
            ht_free_slot(ht, h);
            a20_objstat_add(&g_a20_objstats.handles, -1);
        }
    }
    spin_unlock_irqrestore(&ht->lock, flags);

    if (!obj) {
        if (detached && rid)
            revoke_token_put(rid);
        return -A20_ERR_BAD_HANDLE;
    }
    if (detached && rid)
        revoke_token_put(rid);
#if !defined(CONFIG_MCU) && !defined(CONFIG_NATIVE_TASK_HANDLES_ONLY)
    if (type == A20_OBJ_FILE) fs_locks_release_native(ht, obj);
#endif
    a20_object_release(obj, type);
    return A20_OK;
}

/* ---- Reserve/abort/commit (docs/zh/native-abi/03-handle.md §2.5) ----
 * channel_recv uses this to guarantee atomic delivery: slots are reserved
 * before the message is dequeued, so a full table yields NO_SPACE with the
 * message still queued instead of a partial delivery.
 */
int64_t a20_handle_reserve_many(struct a20_ht_internal *ht,
                                a20_handle_t *handles, uint32_t count)
{
    if (count == 0) return A20_OK;

    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (count > ht_quota(ht) || ht_count(ht) > ht_quota(ht) - count) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_NO_SPACE;
    }

    uint32_t done = 0;
    for (uint32_t i = 0; i < count; i++) {
        int slot = ht_alloc_slot(ht);
        if (slot < 0) {
            int error = ht_alloc_error(slot);
            for (uint32_t j = 0; j < done; j++) {
                a20_handle_entry_t *entry = ht_entry(ht, handles[j]);
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
                if (entry)
                    (void)a20_rust_handle_slot_abort(entry);
#else
                if (entry)
                    entry->state = A20_HS_FREE;
#endif
                ht_free_slot(ht, handles[j]);
            }
            spin_unlock_irqrestore(&ht->lock, flags);
            return error;
        }
        a20_handle_entry_t *entry = ht_entry(ht, (uint32_t)slot);
        int reserved = 0;
        if (entry) {
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
            reserved = a20_rust_handle_slot_reserve(entry) == 1;
#else
            entry->state = A20_HS_CLOSING;
            reserved = 1;
#endif
        }
        if (!reserved) {
            ht_free_slot(ht, (uint32_t)slot);
            for (uint32_t j = 0; j < done; j++) {
                a20_handle_entry_t *prev = ht_entry(ht, handles[j]);
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
                if (prev)
                    (void)a20_rust_handle_slot_abort(prev);
#else
                if (prev)
                    prev->state = A20_HS_FREE;
#endif
                ht_free_slot(ht, handles[j]);
            }
            spin_unlock_irqrestore(&ht->lock, flags);
            return -A20_ERR_NO_SPACE;
        }
        handles[i] = (a20_handle_t)slot;
        done++;
    }
    spin_unlock_irqrestore(&ht->lock, flags);
    return A20_OK;
}

void a20_handle_abort_reserved(struct a20_ht_internal *ht,
                               a20_handle_t *handles, uint32_t count)
{
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    for (uint32_t i = 0; i < count; i++) {
        a20_handle_t h = handles[i];
        a20_handle_entry_t *entry = ht_entry(ht, h);
        if (!entry || !slot_arena_is_used(&ht->slots, h))
            continue;
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
        if (a20_rust_handle_slot_abort(entry) == 1)
            ht_free_slot(ht, h);
#else
        if (entry->state == A20_HS_CLOSING && entry->object == NULL) {
            entry->state = A20_HS_FREE;
            ht_free_slot(ht, h);
        }
#endif
    }
    spin_unlock_irqrestore(&ht->lock, flags);
}

int64_t a20_handle_commit_reserved_temporal(struct a20_ht_internal *ht,
                                            a20_handle_t h, void *object,
                                            uint16_t type, a20_rights_t rights,
                                            uint64_t expiry_tick,
                                            uint32_t remaining_ops,
                                            uint32_t temporal_flags,
                                            uint8_t security_label,
                                            uint16_t security_categories)
{
    if (!ht || !object || security_label > MLS_LEVEL_MAX)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_rights_t valid = a20_type_valid_rights(type);
    if ((rights & ~valid) != 0)
        rights &= valid;

    uint32_t rid = revoke_id_from_flags(temporal_flags);
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (rid && revoke_token_ref(rid) < 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }
    a20_handle_entry_t *entry = ht_entry(ht, h);
    int committed = 0;
    if (entry && slot_arena_is_used(&ht->slots, h)) {
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
        committed = a20_rust_handle_slot_commit(
                        entry, object, type, rights, expiry_tick,
                        remaining_ops, temporal_flags, security_label,
                        security_categories) == 1;
#else
        if (entry->state == A20_HS_CLOSING && entry->object == NULL) {
            entry->object = object;
            entry->type = type;
            entry->rights = rights;
            entry->expiry_tick = expiry_tick;
            entry->remaining_ops = remaining_ops;
            entry->temporal_flags = temporal_flags;
            entry->security_label = security_label;
            entry->security_categories = security_categories;
            entry->state = A20_HS_ACTIVE;
            committed = 1;
        }
#endif
    }
    if (!committed) {
        if (rid) revoke_token_put(rid);
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_objstat_add(&g_a20_objstats.handles, 1);
    spin_unlock_irqrestore(&ht->lock, flags);
    return A20_OK;
}

struct a20_ht_internal *task_get_a20_ht(task_t *t)
{
    return t ? (struct a20_ht_internal *)
        __atomic_load_n(&t->a20_ht, __ATOMIC_ACQUIRE) : NULL;
}

/* Obtain a stable table reference for another task. The registry lock
 * serializes against a20_ht_destroy() between loading a20_ht and
 * incrementing the table refcount. */
struct a20_ht_internal *task_get_a20_ht_ref(task_t *t)
{
    if (!t) return NULL;
    uint64_t flags = spin_lock_irqsave(&g_a20_ht_registry_lock);
    struct a20_ht_internal *ht = (struct a20_ht_internal *)
        __atomic_load_n(&t->a20_ht, __ATOMIC_ACQUIRE);
    if (ht && !refcount_inc_not_zero(&ht->refcount))
        ht = NULL;
    spin_unlock_irqrestore(&g_a20_ht_registry_lock, flags);
    return ht;
}

/* ---- Temporal constraint control (docs/zh/native-abi/06-security.md §6.4) ----
 * SET is strengthening-only (non-refreshability): flags can only be added,
 * an existing absolute expiry can only be lowered, and an existing
 * operation budget can only be decreased.
 */
int64_t a20_handle_set_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                uint64_t expiry_tick, uint32_t remaining_ops,
                                uint32_t temporal_flags)
{
    if (temporal_flags & ~A20_TEMPORAL_KNOWN_FLAGS)
        return -A20_ERR_INVALID_ARGUMENT;

    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (h >= ht_capacity(ht) || !slot_arena_is_used(&ht->slots, h)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_entry_t *e = ht_entry(ht, h);
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
    if (!e) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    int32_t rust_result = a20_rust_handle_slot_set_temporal(
        e, expiry_tick, remaining_ops, temporal_flags);
    spin_unlock_irqrestore(&ht->lock, flags);
    if (rust_result != 0)
        return rust_result;
#else
    if (e->object == NULL || e->state != A20_HS_ACTIVE) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }

    /* No flag may be cleared once set.  Revocation-id bits are internal and
     * are preserved across temporal updates. */
    uint32_t existing_revoke = e->temporal_flags & A20_REVOKE_ID_MASK;
    if (((e->temporal_flags & A20_TEMPORAL_KNOWN_FLAGS) & ~temporal_flags) != 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }
    /* An existing expiry can only be lowered (never extended or removed). */
    if ((e->temporal_flags & A20_TEMPORAL_EXPIRY_ABSOLUTE) && e->expiry_tick > 0 &&
        (expiry_tick == 0 || expiry_tick > e->expiry_tick)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }
    /* An existing operation budget can only be decreased. */
    if ((e->temporal_flags & A20_TEMPORAL_OP_COUNT) &&
        remaining_ops > e->remaining_ops) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }

    if (temporal_flags & A20_TEMPORAL_EXPIRY_ABSOLUTE)
        e->expiry_tick = expiry_tick;
    if (temporal_flags & A20_TEMPORAL_OP_COUNT)
        e->remaining_ops = remaining_ops;
    e->temporal_flags = (temporal_flags & A20_TEMPORAL_KNOWN_FLAGS) | existing_revoke;
    spin_unlock_irqrestore(&ht->lock, flags);
#endif

    /* Wake the sweeper at the relevant tick: at the expiry itself, or one
     * cadence ahead for op-count-only constraints. */
    if ((temporal_flags & A20_TEMPORAL_EXPIRY_ABSOLUTE) && expiry_tick > 0)
        sched_note_timer_deadline(expiry_tick);
    else if (temporal_flags != 0)
        sched_note_timer_deadline(timer_get_ticks() + A20_SWEEP_INTERVAL_TICKS);
    return A20_OK;
}

int64_t a20_handle_get_temporal(struct a20_ht_internal *ht, a20_handle_t h,
                                uint64_t *expiry_tick, uint32_t *remaining_ops,
                                uint32_t *temporal_flags)
{
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (h >= ht_capacity(ht) || !slot_arena_is_used(&ht->slots, h)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_entry_t *e = ht_entry(ht, h);
    if (!e) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
    int32_t rust_result = a20_rust_handle_slot_get_temporal(
        e, expiry_tick, remaining_ops, temporal_flags);
    spin_unlock_irqrestore(&ht->lock, flags);
    if (rust_result == 0)
        *temporal_flags &= A20_TEMPORAL_KNOWN_FLAGS;
    return rust_result;
#else
    if (e->object == NULL || e->state == A20_HS_FREE || e->state == A20_HS_CLOSING) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    *expiry_tick = e->expiry_tick;
    *remaining_ops = e->remaining_ops;
    *temporal_flags = e->temporal_flags & A20_TEMPORAL_KNOWN_FLAGS;
    spin_unlock_irqrestore(&ht->lock, flags);
    return A20_OK;
#endif
}

int64_t a20_handle_make_revocable(struct a20_ht_internal *ht, a20_handle_t h)
{
    if (!ht) return -A20_ERR_BAD_HANDLE;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (h >= ht_capacity(ht) || !slot_arena_is_used(&ht->slots, h)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_entry_t *e = ht_entry(ht, h);
    if (!e || e->object == NULL || e->state != A20_HS_ACTIVE) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    if (revoke_id_from_flags(e->temporal_flags) != 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return A20_OK; /* idempotent: already in a revocation group */
    }
    uint32_t id = 0;
    if (revoke_token_create(&id) < 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_NO_SPACE;
    }
    e->temporal_flags = (e->temporal_flags & ~A20_REVOKE_ID_MASK) |
                        revoke_flags_from_id(id);
    spin_unlock_irqrestore(&ht->lock, flags);
    return A20_OK;
}

int64_t a20_handle_revoke(struct a20_ht_internal *ht, a20_handle_t h)
{
    if (!ht) return -A20_ERR_BAD_HANDLE;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (h >= ht_capacity(ht) || !slot_arena_is_used(&ht->slots, h)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_entry_t *e = ht_entry(ht, h);
    if (!e || e->object == NULL || e->state != A20_HS_ACTIVE) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    uint32_t id = revoke_id_from_flags(e->temporal_flags);
    if (id == 0) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_INVALID_ARGUMENT;
    }
    int r = revoke_token_mark_revoked(id);
    spin_unlock_irqrestore(&ht->lock, flags);
    return r < 0 ? -A20_ERR_ACCESS : A20_OK;
}

/*
 * a20_handle_set_label — raise a handle entry's Bell-LaPadula label.
 * Raising is the restricting direction (it can only remove readability /
 * writability for lower-label processes), so labels are raise-only.
 */
int64_t a20_handle_set_label(struct a20_ht_internal *ht, a20_handle_t h,
                             uint8_t label, uint16_t categories)
{
    if (label > MLS_LEVEL_MAX) return -A20_ERR_INVALID_ARGUMENT;

    uint64_t flags = spin_lock_irqsave(&ht->lock);
    if (h >= ht_capacity(ht) || !slot_arena_is_used(&ht->slots, h)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    a20_handle_entry_t *e = ht_entry(ht, h);
    if (!e) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
    int32_t rust_result = a20_rust_handle_slot_set_label(e, label, categories);
    spin_unlock_irqrestore(&ht->lock, flags);
    return rust_result;
#else
    if (e->object == NULL || e->state != A20_HS_ACTIVE) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_BAD_HANDLE;
    }
    if (!mls_dominates(label, categories, e->security_label,
                       e->security_categories)) {
        spin_unlock_irqrestore(&ht->lock, flags);
        return -A20_ERR_ACCESS;
    }
    e->security_label = label;
    e->security_categories = categories;
    spin_unlock_irqrestore(&ht->lock, flags);
    return A20_OK;
#endif
}

/* ---- Temporal sweeper docs/zh/native-abi/03-handle.md §3.1, §5) ---- */

#define A20_SWEEP_BATCH 16

void a20_temporal_sweep(struct a20_ht_internal *ht)
{
    if (!ht) return;

    /*
     * Expired entries are collected in batches so the object release
     * (channel peer_closed, eventq teardown, vfs_close) never runs under
     * the table lock.  AUTO_CLOSE entries are detached and freed; plain
     * expiry transitions to EXPIRED and is reaped by handle_close or
     * table destroy.
     */
    for (;;) {
        void *objs[A20_SWEEP_BATCH];
        uint16_t types[A20_SWEEP_BATCH];
        uint32_t rids[A20_SWEEP_BATCH] = {0};
        uint32_t n = 0;
        uint64_t now = timer_get_ticks();

        uint64_t flags = spin_lock_irqsave(&ht->lock);
        uint32_t cursor = 0;
        uint32_t slot = 0;
        while (n < A20_SWEEP_BATCH &&
               slot_arena_next_used(&ht->slots, &cursor, &slot)) {
            a20_handle_entry_t *e = ht_entry(ht, slot);
            if (!e)
                continue;
#ifdef CONFIG_HANDLE_SLOT_TRANSITIONS_RUST
            void *detached_object = NULL;
            uint16_t detached_type = A20_OBJ_INVALID;
            uint32_t rid = revoke_id_from_flags(e->temporal_flags);
            if (a20_rust_handle_slot_expire(e, now, &detached_object,
                                            &detached_type)) {
                objs[n] = detached_object;
                types[n] = detached_type;
                rids[n] = rid;
                n++;
                ht_free_slot(ht, slot);
                a20_objstat_add(&g_a20_objstats.handles, -1);
            }
#else
            if (e->object == NULL || e->state != A20_HS_ACTIVE)
                continue;

            int expired = 0;
            if ((e->temporal_flags & A20_TEMPORAL_EXPIRY_ABSOLUTE) &&
                e->expiry_tick > 0 && now >= e->expiry_tick)
                expired = 1;
            if ((e->temporal_flags & A20_TEMPORAL_OP_COUNT) &&
                e->remaining_ops == 0)
                expired = 1;
            if (!expired)
                continue;

            if (e->temporal_flags & A20_TEMPORAL_AUTO_CLOSE) {
                objs[n] = e->object;
                types[n] = e->type;
                rids[n] = revoke_id_from_flags(e->temporal_flags);
                n++;
                e->object = NULL;
                e->type = A20_OBJ_INVALID;
                e->rights = 0;
                e->state = A20_HS_FREE;
                ht_free_slot(ht, slot);
                a20_objstat_add(&g_a20_objstats.handles, -1);
            } else {
                e->state = A20_HS_EXPIRED;
                e->rights = 0;
            }
#endif
        }
        spin_unlock_irqrestore(&ht->lock, flags);

        for (uint32_t i = 0; i < n; i++) {
            if (rids[i])
                revoke_token_put(rids[i]);
#if !defined(CONFIG_MCU) && !defined(CONFIG_NATIVE_TASK_HANDLES_ONLY)
            if (types[i] == A20_OBJ_FILE) fs_locks_release_native(ht, objs[i]);
#endif
            a20_object_release(objs[i], types[i]);
        }

        if (n < A20_SWEEP_BATCH)
            break;
    }
}

/*
 * a20_temporal_sweep_all — periodic entry point, called from the scheduler
 * tick path (sched(), process context).  Registry is scanned with the
 * registry lock held; per-table sweeps take the per-table lock, which is
 * safe because the lock order registry → table is respected everywhere.
 */
void a20_temporal_sweep_all(void)
{
    uint64_t flags = spin_lock_irqsave(&g_a20_ht_registry_lock);
    struct a20_ht_internal *ht = g_a20_ht_registry;
    if (ht && !refcount_inc_not_zero(&ht->refcount))
        ht = NULL;
    spin_unlock_irqrestore(&g_a20_ht_registry_lock, flags);

    while (ht) {
        flags = spin_lock_irqsave(&g_a20_ht_registry_lock);
        struct a20_ht_internal *next = ht->registry_next;
        if (next && !refcount_inc_not_zero(&next->refcount))
            next = NULL;
        spin_unlock_irqrestore(&g_a20_ht_registry_lock, flags);

        a20_temporal_sweep(ht);
        a20_ht_put_ref(ht);
        ht = next;
    }
}

/* ------------------------------------------------------------------ */
/* Checkpoint-based signal simulation                                  */
/* ------------------------------------------------------------------ */

/* Queue signal @sig for a process (bitmap in its handle table). */
void a20_ht_sig_pend(struct a20_ht_internal *ht, int sig)
{
    if (!ht || sig <= 0 || sig >= 64)
        return;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    a20_signal_native_ht_pend_locked(&ht->sig_pending, sig);
    spin_unlock_irqrestore(&ht->lock, flags);
}

/* Return the deliverable signals (pending & ~blocked) and clear them.
 * Blocked signals stay pending until unblocked. */
uint64_t a20_ht_sig_take(struct a20_ht_internal *ht)
{
    if (!ht)
        return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint64_t deliver = a20_signal_native_ht_take_locked(&ht->sig_pending,
                                                        ht->sig_blocked);
    spin_unlock_irqrestore(&ht->lock, flags);
    return deliver;
}

uint64_t a20_ht_sig_blocked(struct a20_ht_internal *ht)
{
    if (!ht)
        return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint64_t m = ht->sig_blocked;
    spin_unlock_irqrestore(&ht->lock, flags);
    return m;
}

uint64_t a20_ht_sig_set_blocked(struct a20_ht_internal *ht, uint64_t mask)
{
    if (!ht)
        return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint64_t old = ht->sig_blocked;
    ht->sig_blocked = a20_signal_native_ht_mask(mask);
    spin_unlock_irqrestore(&ht->lock, flags);
    return old;
}

/* Thread checkpoints deliberately share the table lock, so taking a process
 * signal and a thread signal is one transaction. No scheduler lock is taken. */
void a20_thread_sig_pend(task_t *task, int sig) {
    struct a20_ht_internal *ht = task_get_a20_ht_ref(task);
    if (!ht)
        return;
    if (sig <= 0 || sig >= 64) {
        a20_ht_put_ref(ht);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    a20_signal_native_thread_pend_locked(&task->a20_signal_pending, sig);
    spin_unlock_irqrestore(&ht->lock, flags);
    a20_ht_put_ref(ht);
}

uint64_t a20_thread_sig_check(task_t *task, uint32_t mode, uint64_t selected) {
    struct a20_ht_internal *ht = task_get_a20_ht(task);
    if (!ht)
        return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    /* Rust owns the checkpoint select+consume transaction (thread
     * occurrence preferred, lowest-signum SELECT consume). */
    uint64_t deliver = a20_signal_native_thread_check_locked(
        &ht->sig_pending, &task->a20_signal_pending, task->a20_signal_blocked,
        mode, selected);
    spin_unlock_irqrestore(&ht->lock, flags);
    return deliver;
}

uint64_t a20_thread_sig_mask(task_t *task, uint64_t mask, int query) {
    struct a20_ht_internal *ht = task_get_a20_ht(task);
    if (!ht)
        return 0;
    uint64_t flags = spin_lock_irqsave(&ht->lock);
    uint64_t old = task->a20_signal_blocked;
    if (!query) {
        task->a20_signal_blocked = a20_signal_native_thread_mask(mask);
    }
    spin_unlock_irqrestore(&ht->lock, flags);
    return old;
}

#endif
