/*
 * A20OS Native SDK — Types and constants.
 *
 * User-side copy of the kernel ABI type definitions.
 * Struct layouts MUST match the kernel's Native ABI headers exactly.
 *
 * Copied from:
 *   kernel/include/abi/native/types.h
 *   kernel/include/abi/native/rights.h
 *   kernel/include/abi/native/errno.h
 *   kernel/include/abi/native/startup.h
 *   kernel/include/abi/native/resource.h
 */
#ifndef _A20_TYPES_H
#define _A20_TYPES_H

#include <stdint.h>
#define A20_EXEC_STRUCT 0x4132304558454301ULL

#define A20_CHANNEL_BYTE_STREAM (1u << 0)
#define A20_CHANNEL_NONBLOCK    (1u << 1)
#define A20_MAP_SHARED  0x01u
#define A20_MAP_PRIVATE 0x02u
#include "a20_arch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Status codes (kernel/include/abi/native/errno.h)
 *
 * Error constants are positive values in the ABI.  Syscalls return them
 * as negative numbers in a20_status_t.  Use A20_IS_ERROR() to test.
 * ======================================================================== */

typedef int64_t a20_status_t;

#define A20_OK                       ((a20_status_t)0)
#define A20_ERR_PERM                 ((a20_status_t)1)
#define A20_ERR_NO_ENTRY             ((a20_status_t)2)
#define A20_ERR_INTERRUPTED          ((a20_status_t)3)
#define A20_ERR_IO                   ((a20_status_t)4)
#define A20_ERR_BAD_HANDLE           ((a20_status_t)5)
#define A20_ERR_NO_MEMORY            ((a20_status_t)6)
#define A20_ERR_ACCESS               ((a20_status_t)7)
#define A20_ERR_FAULT                ((a20_status_t)8)
#define A20_ERR_BUSY                 ((a20_status_t)9)
#define A20_ERR_EXISTS               ((a20_status_t)10)
#define A20_ERR_NOT_SUPPORTED        ((a20_status_t)11)
#define A20_ERR_INVALID_ARGUMENT     ((a20_status_t)12)
#define A20_ERR_NO_SPACE             ((a20_status_t)13)
#define A20_ERR_NOT_DIR              ((a20_status_t)14)
#define A20_ERR_IS_DIR               ((a20_status_t)15)
#define A20_ERR_NOT_EMPTY            ((a20_status_t)16)
#define A20_ERR_NAME_TOO_LONG        ((a20_status_t)17)
#define A20_ERR_WOULD_BLOCK          ((a20_status_t)18)
#define A20_ERR_TIMED_OUT            ((a20_status_t)19)
#define A20_ERR_CANCELED             ((a20_status_t)20)
#define A20_ERR_PROTOCOL             ((a20_status_t)21)
#define A20_ERR_RANGE                ((a20_status_t)22)
#define A20_ERR_TYPE_MISMATCH        ((a20_status_t)23)
#define A20_ERR_NOT_FOUND            ((a20_status_t)24)
#define A20_ERR_EXPIRED              ((a20_status_t)25)
#define A20_ERR_NODE_UNREACHABLE     ((a20_status_t)26)
#define A20_ERR_CLUSTER_TIMEOUT      ((a20_status_t)27)
#define A20_ERR_REMOTE_CLOSED        ((a20_status_t)28)
#define A20_ERR_CLUSTER_UNSUPPORTED  ((a20_status_t)29)

#define A20_IS_ERROR(status)   ((a20_status_t)(status) < 0)
#define A20_ABS_ERROR(status)  (-(a20_status_t)(status))

static inline int a20_status_is_ok(a20_status_t s) { return s >= 0; }
static inline int a20_status_is_err(a20_status_t s) { return s < 0; }


/* Indices accepted by feature_test and used in abi_info.feature_bits. */
#define A20_ABI_FEATURE_LINUX_EXEC 4u
#define A20_ABI_FEATURE_BYTE_STREAM 5u
#define A20_ABI_FEATURE_MAP_MODES 6u
#define A20_ABI_FEATURE_EXEC_BOOTSTRAP 7u
#define A20_ABI_FEATURE_FILE_FLAGS 8u
#define A20_ABI_FEATURE_THREAD_EXIT_CLEANUP 9u
#define A20_ABI_FEATURE_SOCKET_OPTIONS 10u
#define A20_ABI_FEATURE_TERMINAL_CONTROL 11u
#define A20_ABI_FEATURE_FILE_LOCKS 12u
#define A20_ABI_FEATURE_SIGNAL_EXIT 13u
#define A20_ABI_FEATURE_NET_MESSAGES_V2 14u
#define A20_ABI_FEATURE_THREAD_JOINABLE 15u

/* Extended I/O statuses: appended without changing existing ABI values. */
#define A20_ERR_BROKEN_PIPE               ((a20_status_t)30)
#define A20_ERR_NOT_SOCKET                ((a20_status_t)31)
#define A20_ERR_PROTOCOL_OPTION           ((a20_status_t)32)
#define A20_ERR_ADDRESS_IN_USE            ((a20_status_t)33)
#define A20_ERR_ADDRESS_NOT_AVAILABLE     ((a20_status_t)34)
#define A20_ERR_CONNECTION_REFUSED        ((a20_status_t)35)
#define A20_ERR_CONNECTION_RESET          ((a20_status_t)36)
#define A20_ERR_NOT_CONNECTED             ((a20_status_t)37)
#define A20_ERR_ALREADY_CONNECTED         ((a20_status_t)38)
#define A20_ERR_IN_PROGRESS               ((a20_status_t)39)
#define A20_ERR_ALREADY_IN_PROGRESS       ((a20_status_t)40)
#define A20_ERR_NETWORK_UNREACHABLE       ((a20_status_t)41)
#define A20_ERR_HOST_UNREACHABLE          ((a20_status_t)42)
#define A20_ERR_MESSAGE_TOO_LARGE         ((a20_status_t)43)
#define A20_ERR_ILLEGAL_SEEK              ((a20_status_t)44)
#define A20_ERR_NOT_TERMINAL              ((a20_status_t)45)
#define A20_ERR_OVERFLOW ((a20_status_t)46)
#define A20_ERR_NO_LOCKS ((a20_status_t)47)
#define A20_ERR_DEADLOCK ((a20_status_t)48)

/* ========================================================================
 * Fundamental types (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef uint32_t a20_handle_t;     /* Process-local handle index */
typedef uint64_t a20_rights_t;     /* 14-bit capability rights bitmask */
typedef uint64_t a20_flags_t;      /* Operation flag bitmask */
typedef uint64_t a20_time_ns_t;    /* Nanosecond timestamp */
typedef uint64_t a20_off_t;        /* File offset */
typedef uint64_t a20_size_t;       /* Size */
typedef uint64_t a20_vaddr_t;      /* Virtual address */

#define A20_HANDLE_NULL  ((a20_handle_t)0xFFFFFFFF)

/* ========================================================================
 * Capability rights (kernel/include/abi/native/rights.h)
 * ======================================================================== */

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
#define A20_RIGHT_CLUSTER_ADMIN (1ull << 14)

#define A20_RIGHTS_ALL  (A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_EXEC | \
                         A20_RIGHT_STAT | A20_RIGHT_SEEK | A20_RIGHT_DUP | \
                         A20_RIGHT_TRANSFER | A20_RIGHT_MAP | A20_RIGHT_WAIT | \
                         A20_RIGHT_CONNECT | A20_RIGHT_ACCEPT | A20_RIGHT_CONTROL | \
                         A20_RIGHT_ADMIN | A20_RIGHT_SIGNAL | \
                         A20_RIGHT_CLUSTER_ADMIN)

#define A20_RIGHTS_NONE  ((a20_rights_t)0)

/* ========================================================================
 * ABI header convention
 * ======================================================================== */

typedef struct a20_abi_header {
    uint32_t size;
    uint32_t version;
} a20_abi_header_t;

/* ========================================================================
 * Object types (kernel/include/abi/native/types.h)
 * ======================================================================== */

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
    A20_OBJ_MEMORY           = 10,  /* Shared memory (shm) */
    A20_OBJ_DEVICE           = 11,
    A20_OBJ_NAMESPACE        = 12,
    A20_OBJ_DEBUG            = 13,
} a20_object_type_t;

/* Legacy alias used by earlier SDK revisions. */
typedef a20_object_type_t a20_obj_type_t;

/* ========================================================================
 * Temporal capability flags (kernel/include/abi/native/types.h)
 * ======================================================================== */

#define A20_TEMPORAL_EXPIRY_ABSOLUTE  (1u << 0)  /* Use absolute expiry tick */
#define A20_TEMPORAL_OP_COUNT         (1u << 1)  /* Use operation count limit */
#define A20_TEMPORAL_AUTO_CLOSE       (1u << 2)  /* Auto-close on expiry */

/* ========================================================================
 * Handle states (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef enum a20_handle_state {
    A20_HS_FREE      = 0,
    A20_HS_ACTIVE    = 1,
    A20_HS_EXPIRED   = 2,
    A20_HS_CLOSING   = 3,
} a20_handle_state_t;

/* ========================================================================
 * Handle entry / table (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_handle_entry {
    void           *object;        /* Pointer to kernel object */
    uint16_t        type;          /* a20_object_type_t */
    uint16_t        _pad;
    a20_rights_t    rights;        /* Declared rights bitmask */
    uint64_t        expiry_tick;   /* Absolute expiry (kernel ticks), 0 = none */
    uint32_t        remaining_ops; /* Remaining ops; with A20_TEMPORAL_OP_COUNT
                                    * set, 0 = exhausted.  Flag clear = ignored
                                    * (unlimited). */
    uint32_t        temporal_flags;/* A20_TEMPORAL_* flags */
    uint8_t         security_label;/* L=0, M=1, H=2 (Bell-LaPadula) */
    uint8_t         state;         /* a20_handle_state_t */
    uint8_t         _pad2[6];
} a20_handle_entry_t;

#define A20_HT_INITIAL_CAP    256
#define A20_HT_MAX_CAP        (2u << 20)
#define A20_HT_GROWTH_FACTOR  2

typedef struct a20_handle_table {
    a20_handle_entry_t *entries;
    uint32_t            capacity;
    uint32_t            count;
    uint32_t            free_hint;
    /* lock omitted here — included in kernel-internal header */
    uint64_t           *free_bitmap;
    uint32_t            bitmap_size;
} a20_handle_table_t;

/* ========================================================================
 * ABI info (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_abi_info {
    uint32_t size;
    uint32_t version;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t abi_patch;
    uint32_t pointer_bits;
    uint32_t page_size;
    uint32_t handle_bits;
    uint64_t feature_bits[4];
    uint64_t syscall_bitmap_addr;
    uint64_t syscall_bitmap_size;
} a20_abi_info_t;

#define A20_ABI_MAJOR  1
#define A20_ABI_MINOR  1
#define A20_ABI_PATCH  0

/* ========================================================================
 * Startup info (kernel/include/abi/native/startup.h)
 * ======================================================================== */

/* Keep in sync with kernel/include/ipc/start_info.h. */
#define A20_START_INFO_VERSION 2u

typedef struct a20_start_info {
    uint32_t size;
    uint32_t version;

    uint32_t argc;
    uint32_t envc;
    uint32_t auxc;
    uint32_t reserved0; /* Native spawn fd mapping limit; zero for normal exec. */

    uint64_t argv;
    uint64_t envp;
    uint64_t auxv;

    a20_handle_t root_dir;
    a20_handle_t cwd_dir;
    a20_handle_t stdin_handle;
    a20_handle_t stdout_handle;
    a20_handle_t stderr_handle;
    a20_handle_t self_task;
    a20_handle_t main_thread;
    a20_handle_t default_event_queue;

    uint64_t page_size;
    uint64_t user_clock_freq;

    /* Well-known service-registry client endpoint (may be NULL). */
    a20_handle_t service_registry;
    uint32_t _pad_registry;

    uint64_t bootstrap_data;
    uint64_t bootstrap_size;

    /* Capability-bound device handle injected by driver_manager for a
     * hardware service; A20_HANDLE_NULL when the service must discover it. */
    a20_handle_t device_cap;
    uint32_t _pad_device_cap;
} a20_start_info_t;

#define A20_NATIVE_FD_HANDLE_BASE 64u

/* ========================================================================
 * Handle operation structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_handle_dup_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   source;
    uint32_t       flags;
    a20_rights_t   rights_mask;
    a20_handle_t   out_handle;
    uint32_t       reserved;
} a20_handle_dup_args_t;

typedef struct a20_handle_info {
    uint32_t       size;
    uint32_t       version;
    uint32_t       object_type;
    uint32_t       state;
    a20_rights_t   rights;
    uint64_t       object_id_hint;
    uint64_t       flags;
} a20_handle_info_t;

typedef struct a20_control_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   handle;
    uint32_t       namespace_id;
    uint32_t       command;
    uint64_t       in_ptr;
    uint64_t       in_size;
    uint64_t       out_ptr;
    uint64_t       out_size;
    uint64_t       out_actual;
} a20_control_args_t;

/* ---- handle_control commands (typed, versioned; no ioctl shim) ---- */

#define A20_HANDLE_CTRL_SET_TEMPORAL   2u  /* arg0 = a20_handle_temporal_args_t*  */
#define A20_HANDLE_CTRL_GET_TEMPORAL   3u  /* arg0 = a20_handle_temporal_args_t*  */
#define A20_HANDLE_CTRL_SET_LABEL      4u  /* arg0 = a20_ctl_int_args_t* (label)  */
#define A20_HANDLE_CTRL_CHDIR          5u  /* directory handle -> current cwd     */
#define A20_HANDLE_CTRL_GET_WINSIZE    6u  /* arg0 = a20_winsize_args_t* (out)    */
#define A20_HANDLE_CTRL_SET_WINSIZE    7u  /* arg0 = a20_winsize_args_t* (in)     */
#define A20_HANDLE_CTRL_TCFLUSH        8u  /* arg0 = a20_ctl_int_args_t* (queue)  */
#define A20_HANDLE_CTRL_SET_FLAGS      9u  /* arg0 = a20_ctl_flags_args_t*        */
#define A20_HANDLE_CTRL_GET_FLAGS     10u  /* arg0 = a20_ctl_flags_args_t* (out) */
#define A20_HANDLE_CTRL_GET_SOCKET_CONFIG 11u
#define A20_HANDLE_CTRL_SET_SOCKET_CONFIG 12u
#define A20_HANDLE_CTRL_GET_TERMINAL_CONFIG 13u
#define A20_HANDLE_CTRL_SET_TERMINAL_CONFIG 14u
#define A20_HANDLE_CTRL_FILE_LOCK 15u
#define A20_HANDLE_CTRL_MAKE_REVOCABLE 16u /* add handle to a new revocation group */
#define A20_HANDLE_CTRL_REVOKE 17u        /* revoke every handle in the group */

#define A20_RANGE_UNLOCK 0u
#define A20_RANGE_SHARED 1u
#define A20_RANGE_EXCLUSIVE 2u
/* Byte-range lock operation: 0=query, 1=set, 2=wait-and-set.
 * owner_kind: 0=current task container, 1=referenced open-file object.
 * owner_identity is diagnostic only: it never authorizes task operations.
 * origin: 0=start, 1=current position, 2=end; zero length extends to EOF. */
typedef struct a20_file_lock_args {
    uint32_t size, version, operation, owner_kind;
    int32_t type, whence;
    int64_t start, length;
    int32_t owner_identity;
    uint32_t reserved;
} a20_file_lock_args_t;

#define A20_TERMINAL_INPUT_CR_TO_NL (1u << 0)
#define A20_TERMINAL_INPUT_NL_TO_CR (1u << 1)
#define A20_TERMINAL_INPUT_DROP_CR (1u << 2)
#define A20_TERMINAL_INPUT_IGNORE_BREAK (1u << 3)
#define A20_TERMINAL_INPUT_BREAK_NOTIFY (1u << 4)
#define A20_TERMINAL_INPUT_IGNORE_PARITY (1u << 5)
#define A20_TERMINAL_INPUT_MARK_PARITY (1u << 6)
#define A20_TERMINAL_INPUT_CHECK_PARITY (1u << 7)
#define A20_TERMINAL_INPUT_STRIP_HIGH (1u << 8)
#define A20_TERMINAL_INPUT_LOWERCASE (1u << 9)
#define A20_TERMINAL_INPUT_OUTPUT_FLOW (1u << 10)
#define A20_TERMINAL_INPUT_ANY_RESUME (1u << 11)
#define A20_TERMINAL_INPUT_INPUT_FLOW (1u << 12)
#define A20_TERMINAL_INPUT_OVERFLOW_BELL (1u << 13)
#define A20_TERMINAL_INPUT_UTF8 (1u << 14)
#define A20_TERMINAL_OUTPUT_PROCESS (1u << 0)
#define A20_TERMINAL_OUTPUT_NL_TO_CRNL (1u << 1)
#define A20_TERMINAL_OUTPUT_CR_TO_NL (1u << 2)
#define A20_TERMINAL_OUTPUT_DROP_COLUMN0_CR (1u << 3)
#define A20_TERMINAL_OUTPUT_NL_COLUMN0 (1u << 4)
#define A20_TERMINAL_OUTPUT_UPPERCASE (1u << 5)
#define A20_TERMINAL_OUTPUT_FILL (1u << 6)
#define A20_TERMINAL_OUTPUT_DELETE_FILL (1u << 7)
#define A20_TERMINAL_LOCAL_LINE_INPUT (1u << 0)
#define A20_TERMINAL_LOCAL_CONTROL_KEYS (1u << 1)
#define A20_TERMINAL_LOCAL_ECHO (1u << 2)
#define A20_TERMINAL_LOCAL_ECHO_ERASE (1u << 3)
#define A20_TERMINAL_LOCAL_ECHO_KILL (1u << 4)
#define A20_TERMINAL_LOCAL_ECHO_NL (1u << 5)
#define A20_TERMINAL_LOCAL_ECHO_CONTROL (1u << 6)
#define A20_TERMINAL_LOCAL_ECHO_PRINT (1u << 7)
#define A20_TERMINAL_LOCAL_ECHO_ALL_ERASE (1u << 8)
#define A20_TERMINAL_LOCAL_NO_FLUSH (1u << 9)
#define A20_TERMINAL_LOCAL_BACKGROUND_WRITE (1u << 10)
#define A20_TERMINAL_LOCAL_EXTENDED (1u << 11)
#define A20_TERMINAL_LOCAL_DISCARD_OUTPUT (1u << 12)
#define A20_TERMINAL_LOCAL_REINPUT (1u << 13)
#define A20_TERMINAL_LOCAL_EXTERNAL (1u << 14)
#define A20_TERMINAL_LOCAL_CASE_MAPPING (1u << 15)
#define A20_TERMINAL_RECEIVE 1u
#define A20_TERMINAL_HANGUP_ON_CLOSE 2u
#define A20_TERMINAL_LOCAL_LINK 4u
#define A20_TERMINAL_RTS_FLOW 8u
/* Terminal protocol uses A20 modes and named control characters. Baud is
 * bits/second, data_bits is 5..8, stop_bits is 1/2, parity is none/odd/even/mark/space.
 * action: 0=immediate, 1=after output drain, 2=drain then flush input. */
typedef struct a20_terminal_config {
    uint32_t size, version, action, reserved;
    uint32_t input_modes, output_modes, local_modes, device_modes, baud_rate;
    uint8_t data_bits, stop_bits, parity, reserved_byte;
    uint8_t interrupt_char;
    uint8_t quit_char;
    uint8_t erase_char;
    uint8_t kill_char;
    uint8_t eof_char;
    uint8_t start_char;
    uint8_t stop_char;
    uint8_t suspend_char;
    uint8_t eol_char;
    uint8_t reprint_char;
    uint8_t discard_char;
    uint8_t word_erase_char;
    uint8_t literal_next_char;
    uint8_t eol2_char;
    uint8_t minimum_bytes;
    uint8_t timeout_deciseconds;
    uint8_t switch_char;
    uint8_t reserved_tail[3];
} a20_terminal_config_t;

#define A20_SOCKET_OPTIONS 1u
#define A20_SOCKET_TX_CAPACITY 2u
#define A20_SOCKET_RX_CAPACITY 4u
#define A20_SOCKET_RX_TIMEOUT 8u
#define A20_SOCKET_TX_TIMEOUT 16u
#define A20_SOCKET_KEEPALIVE 32u
#define A20_SOCKET_HOP_LIMIT 64u
#define A20_SOCKET_IDENTITY 128u
#define A20_SOCKET_FAILURE 256u
#define A20_SOCKET_REUSE_ADDRESS 1u
#define A20_SOCKET_REUSE_PORT 2u
#define A20_SOCKET_KEEP_ALIVE 4u
#define A20_SOCKET_NO_DELAY 8u
#define A20_SOCKET_FAMILY_LOCAL 1u
#define A20_SOCKET_FAMILY_IPV4 2u
#define A20_SOCKET_FAMILY_IPV6 3u
#define A20_SOCKET_TYPE_STREAM 1u
#define A20_SOCKET_TYPE_DATAGRAM 2u
#define A20_SOCKET_TYPE_SEQUENCE 3u
#define A20_SOCKET_TRANSPORT_LOCAL 0u
#define A20_SOCKET_TRANSPORT_TCP 1u
#define A20_SOCKET_TRANSPORT_UDP 2u

/* Fixed socket configuration. No level/optname namespace or user payload
 * pointer crosses the ABI. Exactly one field group is selected per call. */
typedef struct a20_socket_config {
    uint32_t size, version, fields, reserved;
    uint32_t option_mask, options, transmit_capacity, receive_capacity;
    uint64_t receive_timeout_ns, transmit_timeout_ns;
    uint32_t keep_idle_seconds, keep_interval_seconds, keep_probe_count, hop_limit;
    uint32_t family, transport, type, failure;
} a20_socket_config_t;


/* Typed control argument structs (versioned; E-APPEND evolution). */
typedef struct a20_winsize_args {
    uint32_t       size;
    uint32_t       version;
    uint16_t       ws_row;
    uint16_t       ws_col;
    uint16_t       ws_xpixel;
    uint16_t       ws_ypixel;
} a20_winsize_args_t;

typedef struct a20_ctl_int_args {
    uint32_t       size;
    uint32_t       version;
    int32_t        value;
    uint32_t       reserved;
} a20_ctl_int_args_t;

typedef struct a20_ctl_flags_args {
    uint32_t       size;
    uint32_t       version;
    int32_t        valid_mask;
    int32_t        flags;
} a20_ctl_flags_args_t;

/* Temporal capability control.  SET is strengthening-only
 * (non-refreshability, docs/zh/native-abi/06-security.md §6.4). */
typedef struct a20_handle_temporal_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       expiry_ns;      /* absolute CLOCK_MONOTONIC ns; 0 = no expiry */
    uint32_t       remaining_ops;  /* operation budget when OP_COUNT flag set   */
    uint32_t       temporal_flags; /* A20_TEMPORAL_*                            */
} a20_handle_temporal_args_t;

/* ========================================================================
 * I/O structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_iovec {
    uint64_t base;
    uint64_t len;
} a20_iovec_t;

#define A20_OFFSET_CURRENT  ((uint64_t)-1)

typedef struct a20_io_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   handle;
    uint32_t       _pad0;
    uint64_t       iov;
    uint32_t       iov_count;
    uint32_t       _pad1;
    uint64_t       offset;
    uint64_t       out_count;
} a20_io_args_t;

typedef struct a20_stat {
    uint32_t       size;
    uint32_t       version;
    uint64_t       dev;
    uint64_t       ino;
    uint32_t       mode;
    uint32_t       nlink;
    uint32_t       uid;
    uint32_t       gid;
    uint64_t       size_bytes;
    uint64_t       blocks;
    uint64_t       atime_ns;
    uint64_t       mtime_ns;
    uint64_t       ctime_ns;
} a20_stat_t;

/* ========================================================================
 * Set meta flags / args (kernel/include/abi/native/types.h)
 * ======================================================================== */

#define A20_SET_META_MODE      (1u << 0)
#define A20_SET_META_OWNER     (1u << 1)
#define A20_SET_META_ATIME     (1u << 2)
#define A20_SET_META_MTIME     (1u << 3)
#define A20_SET_META_CTIME     (1u << 4)
#define A20_SET_META_TRUNCATE  (1u << 5)
#define A20_SET_META_ALLOCATE  (1u << 6)

typedef struct a20_set_meta_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   handle;
    uint32_t       flags;
    uint32_t       mode;
    uint32_t       uid;
    uint32_t       gid;
    uint64_t       atime_ns;
    uint64_t       mtime_ns;
    uint64_t       ctime_ns;
    uint64_t       truncate_size;
    uint64_t       allocate_size;
} a20_set_meta_args_t;

typedef struct a20_xattr_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   handle;
    uint32_t       _pad;
    uint64_t       name;
    uint32_t       name_len;
    uint32_t       _pad2;
    uint64_t       value;
    uint64_t       value_len;
    uint32_t       flags;
} a20_xattr_args_t;

typedef struct a20_xattr_list_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   handle;
    uint32_t       _pad;
    uint64_t       buf;
    uint64_t       buf_len;
    uint64_t       out_len;
} a20_xattr_list_args_t;

/* ========================================================================
 * Transfer (splice) (kernel/include/abi/native/types.h)
 * ======================================================================== */

#define A20_TRANSFER_PEEK  (1u << 0)  /* tee semantics (don't consume source) */

typedef struct a20_transfer_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   source;
    a20_handle_t   dest;
    uint32_t       flags;
    uint64_t       source_offset;
    uint64_t       dest_offset;
    uint64_t       length;
    uint64_t       out_transferred;
} a20_transfer_args_t;

/* ========================================================================
 * Spawn handle (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_spawn_handle {
    a20_handle_t   handle;
    a20_rights_t   rights;
    uint32_t       target_slot;
    uint32_t       flags;
} a20_spawn_handle_t;

/* ========================================================================
 * Task / Thread structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

/* Kill this child when its spawning parent exits. */
#define A20_SPAWN_PARENT_BOUND (1u << 0)
/* Version 3: apply uid/gid/capability fields to the child. */
#define A20_SPAWN_SET_CREDENTIALS (1u << 1)

typedef struct a20_task_spawn_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   image;
    a20_handle_t   root_dir;
    a20_handle_t   cwd_dir;
    a20_handle_t   event_queue;
    uint64_t       argv;
    uint64_t       envp;
    uint32_t       argc;
    uint32_t       envc;
    uint64_t       handles;
    uint32_t       handle_count;
    uint32_t       flags;
    a20_handle_t   out_task;
    /* ---- version 2: child start_info stdio handles (NULL = not inherited) ---- */
    a20_handle_t   stdin_handle;
    a20_handle_t   stdout_handle;
    a20_handle_t   stderr_handle;
    uint32_t       reserved;
    /* ---- version 3: service-principal credentials ---- */
    int32_t        uid;
    int32_t        gid;
    uint32_t       credential_flags;
    uint32_t       reserved2;
    uint64_t       cap_effective;
    uint64_t       cap_permitted;
    uint64_t       cap_bounding;
    /* ---- version 4: session rlimit baseline (indices match
     * a20auth/session_policy.h) ---- */
    uint32_t       rlimit_mask;
    uint32_t       reserved3;
    uint64_t       rlimit_soft[5];
    uint64_t       rlimit_hard[5];
    /* ---- version 5: fixed MLS clearance ceiling (packed label). ---- */
    uint32_t       clearance_ceiling;
    uint32_t       clearance_flags;
    /* ---- version 6: Landlock directory baseline ---- */
    uint64_t       landlock_rules;
    uint32_t       landlock_rule_count;
    uint32_t       landlock_handled_access;
    /* ---- version 7: Biba integrity (0..3) ---- */
    uint32_t       integrity;
    uint32_t       integrity_flags;
    /* ---- version 8: Native capability-table quota (0 = default) ---- */
    uint32_t       handle_quota;
    uint32_t       reserved4;
    /* ---- appended in version 9: service resource-group quotas.  0 keeps
     * the corresponding resource unlimited.  The kernel creates a standalone
     * cgroup for the child, applies materialized VMO-page and CPU bandwidth
     * limits before the child is runnable, and reaps it with the child. ---- */
    uint32_t       vmo_page_quota;
    uint32_t       cpu_quota_us;
    uint32_t       cpu_period_us;
    uint32_t       reserved5;
} a20_task_spawn_args_t;

/* Spawn v4 rlimit indices, matching kernel/include/abi/native/types.h. */
#define A20_SPAWN_RLIMIT_NOFILE 0
#define A20_SPAWN_RLIMIT_NPROC  1
#define A20_SPAWN_RLIMIT_AS     2
#define A20_SPAWN_RLIMIT_CORE   3
#define A20_SPAWN_RLIMIT_STACK  4
#define A20_SPAWN_RLIMIT_COUNT  5
#define A20_SPAWN_RLIMIT_BIT(r) (1u << (r))

#define A20_SPAWN_SET_INTEGRITY (1u << 0)
#define A20_SPAWN_INTEGRITY_MAX 3u

#define A20_SPAWN_LANDLOCK_MAX_RULES 8
typedef struct a20_spawn_landlock_rule {
    uint64_t path;
    uint32_t path_len;
    uint32_t reserved;
    uint64_t allowed_access;
} a20_spawn_landlock_rule_t;

#define A20_SPAWN_SET_CLEARANCE_CEILING (1u << 0)
#define A20_SPAWN_CLEARANCE_VALID       0x00FFFF07u

/* Explicit continuation manifest, shared with task_clone. No handles other
 * than this manifest, root/cwd and self are inherited by the child. */
#define A20_CLONE_COW_VM (1u << 0)
#define A20_CLONE_STACK (1u << 1)
#define A20_CLONE_MANIFEST_MAX 1024u
typedef struct a20_clone_handle {
    a20_handle_t parent_handle;
    a20_rights_t child_rights;
    a20_handle_t child_handle;
} a20_clone_handle_t;
typedef struct a20_clone_args {
    uint32_t size, version, flags, reserved;
    uint64_t handles;
    uint32_t handle_count, reserved1;
    a20_handle_t root_dir, cwd_dir;
    uint64_t stack;
    a20_handle_t out_task, out_root, out_cwd, out_self;
} a20_clone_args_t;

#define A20_EXEC_BOOTSTRAP_MAX 65536u
#define A20_EXEC_CLOSE_MAX 4096u
typedef struct a20_exec_bootstrap_args {
    uint32_t size, version;
    uint64_t path, argv, envp;
    uint64_t data, data_size, close_handles;
    uint32_t close_count, reserved;
} a20_exec_bootstrap_args_t;

typedef struct a20_task_status {
    uint32_t       size;
    uint32_t       version;
    int32_t        exit_code;
    uint32_t       exit_reason;
    uint64_t       utime_ns;
    uint64_t       stime_ns;
} a20_task_status_t;

typedef struct a20_task_info {
    uint32_t       size;
    uint32_t       version;
    int32_t        pid;
    int32_t        ppid;
    int32_t        thread_count;
    int32_t        _pad;
    uint64_t       vm_size;
    uint64_t       vm_rss;
    uint64_t       user_time_ns;
    uint64_t       sys_time_ns;
} a20_task_info_t;

typedef struct a20_thread_create_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       entry;
    uint64_t       arg;
    uint64_t       stack_base;
    uint64_t       stack_size;
    uint64_t       tls_base;
    uint32_t       flags;
    a20_handle_t   out_thread;
    uint32_t       sched_flags;
    int32_t        sched_policy;
    int32_t        sched_priority;
    uint32_t       reserved0;
} a20_thread_create_args_t;

#define A20_THREAD_CREATE_V1_SIZE 56U

typedef struct a20_sched_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   task;
    uint32_t       flags;
    int32_t        policy;
    int32_t        priority;
    int32_t        nice;
    uint64_t       affinity;
    uint64_t       affinity_size;
} a20_sched_args_t;

#define A20_SCHED_POLICY   (1U << 0)
#define A20_SCHED_PRIORITY (1U << 1)
#define A20_SCHED_AFFINITY (1U << 2)
#define A20_SCHED_NICE     (1U << 3)
#define A20_SCHED_DONATE   (1U << 4)
#define A20_SCHED_UNDONATE (1U << 5)
#define A20_SCHED_LOCK_ACQUIRE 0
#define A20_SCHED_LOCK_RELEASE 1
#define A20_SCHED_LOCK_RESTORE 2

#define A20_SCHED_NORMAL   0
#define A20_SCHED_FIFO     1
#define A20_SCHED_RR       2

typedef struct a20_rlimit_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   task;
    uint32_t       resource;
    uint64_t       cur;
    uint64_t       max;
} a20_rlimit_args_t;

typedef struct a20_rusage {
    uint64_t       user_time_ns;
    uint64_t       sys_time_ns;
    uint64_t       max_rss;
    uint64_t       page_faults;
    uint64_t       io_read;
    uint64_t       io_write;
} a20_rusage_t;

/* ========================================================================
 * Memory structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_vm_alloc_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       addr_hint;
    uint64_t       length;
    uint32_t       prot;
    uint32_t       flags;
    uint64_t       out_addr;
} a20_vm_alloc_args_t;

typedef struct a20_vm_map_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   source;
    uint32_t       _pad;
    uint64_t       addr_hint;
    uint64_t       length;
    uint64_t       offset;
    uint32_t       prot;
    uint32_t       flags;
    uint64_t       out_addr;
    /* v1.1 E-APPEND: map through a VMAR reservation. */
    a20_handle_t   vmar;
} a20_vm_map_args_t;

/* Sub-allocate an address-range reservation under a parent VMAR
 * (04-memory §3); parent = A20_HANDLE_NULL creates a root window. */
typedef struct a20_vm_create_vmar_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   parent;
    uint32_t       _pad;
    uint64_t       base;
    uint64_t       length;
    uint64_t       flags;    /* A20_VMAR_CAN_MAP_* ceiling */
    a20_handle_t   out_vmar;
} a20_vm_create_vmar_args_t;

typedef struct a20_vm_share_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       addr;
    uint64_t       length;
    a20_rights_t   rights;
    a20_handle_t   out_handle;
} a20_vm_share_args_t;

typedef struct a20_vm_remap_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       old_addr;
    uint64_t       old_size;
    uint64_t       new_addr_hint;
    uint64_t       new_size;
    uint32_t       flags;
    uint64_t       out_addr;
} a20_vm_remap_args_t;

typedef struct a20_vm_object_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       size_bytes;
    uint32_t       flags;
    a20_handle_t   out_handle;
} a20_vm_object_args_t;

/* ---- Protection bits ---- */
#define A20_PROT_READ    (1u << 0)
#define A20_PROT_WRITE   (1u << 1)
#define A20_PROT_EXEC    (1u << 2)
#define A20_PROT_NONE    0

/* ---- VMAR flags ---- */
#define A20_VMAR_CAN_MAP_READ     (1u << 0)
#define A20_VMAR_CAN_MAP_WRITE    (1u << 1)
#define A20_VMAR_CAN_MAP_EXEC     (1u << 2)
#define A20_VMAR_CAN_MAP_SPECIFIC (1u << 3)

/* ---- Flush flags ---- */
#define A20_FLUSH_CLEAN       (1u << 0)
#define A20_FLUSH_INVALIDATE  (1u << 1)
#define A20_FLUSH_SYNC        (1u << 2)

/* ---- VMO types ---- */
#define A20_VMO_ANONYMOUS  0
#define A20_VMO_PHYSICAL   1
#define A20_VMO_PAGED      2

/* ---- Pager structures (docs/zh/native-abi/09-native-abi-deepening.md §2) ---- */

typedef struct a20_pager_create_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       flags;
    uint32_t       reserved;
    a20_handle_t   out_pager;
    a20_handle_t   out_requests;
} a20_pager_create_args_t;

typedef struct a20_pager_vmo_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   pager;
    a20_handle_t   vmo;
} a20_pager_vmo_args_t;

typedef struct a20_pager_supply_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   pager;
    a20_handle_t   vmo;
    a20_handle_t   source;
    uint64_t       vmo_offset;
    uint64_t       source_offset;
    uint64_t       len;
    uint64_t       out_supplied;
} a20_pager_supply_args_t;

/* ---- Monitor structures (docs/zh/native-abi/09-native-abi-deepening.md §3) ---- */

#define A20_MONITOR_TASK_CPU_TIME     1
#define A20_MONITOR_TASK_SYS_TIME     2
#define A20_MONITOR_TASK_PAGE_FAULTS  3
#define A20_MONITOR_TASK_CTX_SWITCH   4
#define A20_MONITOR_TASK_MIGRATIONS   5
#define A20_MONITOR_SYS_PAGE_FAULTS   6
#define A20_MONITOR_SYS_CTX_SWITCH    7

typedef struct a20_monitor_create_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   target;
    uint32_t       kind;
    uint32_t       flags;
    a20_handle_t   queue;
    uint64_t       period_ns;
    a20_handle_t   out_monitor;
} a20_monitor_create_args_t;

typedef struct a20_monitor_value {
    uint32_t       size;
    uint32_t       version;
    uint32_t       kind;
    uint32_t       flags;
    uint64_t       count;
    uint64_t       time_active_ns;
    uint64_t       prev;
} a20_monitor_value_t;

/* ---- Task memory structures (docs/zh/native-abi/09-native-abi-deepening.md §4) ---- */

typedef struct a20_task_mem_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   task;
    uint32_t       flags;
    uint64_t       local_iov;
    uint32_t       local_iov_count;
    uint32_t       _pad;
    uint64_t       remote_iov;
    uint32_t       remote_iov_count;
    uint32_t       _pad2;
    uint64_t       out_transferred;
} a20_task_mem_args_t;
#define A20_VMO_PAGED      2

/* ========================================================================
 * Path / Filesystem structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_path_open_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   dir;
    uint32_t       flags;
    a20_rights_t   rights;
    uint64_t       path;
    uint32_t       path_len;
    uint32_t       mode;
    a20_handle_t   out_handle;
} a20_path_open_args_t;

typedef struct a20_path_create_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   dir;
    uint32_t       type;       /* file, dir, device, ... */
    uint32_t       mode;
    uint64_t       path;
    uint32_t       path_len;
    uint64_t       dev;        /* device node major:minor */
    a20_handle_t   out_handle;
} a20_path_create_args_t;

typedef struct a20_path_unlink_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   dir;
    uint32_t       flags;
    uint64_t       path;
    uint32_t       path_len;
    uint32_t       _pad;
} a20_path_unlink_args_t;

typedef struct a20_path_rename_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   old_dir;
    a20_handle_t   new_dir;
    uint64_t       old_path;
    uint32_t       old_path_len;
    uint32_t       _pad0;
    uint64_t       new_path;
    uint32_t       new_path_len;
    uint32_t       flags;
} a20_path_rename_args_t;

typedef struct a20_path_link_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   old_dir;
    a20_handle_t   new_dir;
    uint64_t       old_path;
    uint32_t       old_path_len;
    uint64_t       new_path;
    uint32_t       new_path_len;
    uint32_t       flags;
} a20_path_link_args_t;

typedef struct a20_path_symlink_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   dir;
    uint64_t       target;
    uint32_t       target_len;
    uint64_t       linkpath;
    uint32_t       linkpath_len;
} a20_path_symlink_args_t;

typedef struct a20_path_readlink_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   dir;
    uint64_t       path;
    uint32_t       path_len;
    uint64_t       buf;
    uint64_t       buf_len;
    uint64_t       out_len;
} a20_path_readlink_args_t;

typedef struct a20_path_resolve_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   dir;
    uint64_t       path;
    uint32_t       path_len;
    uint32_t       flags;
    uint64_t       out_path;
    uint64_t       out_path_len;
} a20_path_resolve_args_t;

typedef struct a20_fs_stat {
    uint64_t       block_size;
    uint64_t       total_blocks;
    uint64_t       free_blocks;
    uint64_t       available_blocks;
    uint64_t       total_files;
    uint64_t       free_files;
    uint64_t       fs_id;
} a20_fs_stat_t;

typedef struct a20_dirent {
    uint32_t       type;
    uint32_t       name_len;
    char           name[256];
} a20_dirent_t;

typedef struct a20_fs_mount_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       source;
    uint32_t       source_len;
    uint32_t       _pad;
    uint64_t       target;
    uint32_t       target_len;
    uint32_t       _pad2;
    uint64_t       fs_type;
    uint32_t       fs_type_len;
    uint32_t       flags;
} a20_fs_mount_args_t;

/* ========================================================================
 * IPC / Event structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_event_queue_create_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       capacity_hint;
    uint32_t       flags;
    a20_handle_t   out_queue;
} a20_event_queue_create_args_t;

typedef struct a20_event_watch_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   queue;
    a20_handle_t   target;
    uint64_t       event_mask;
    uint64_t       user_data;
    /* v1.1 E-APPEND: watch delivery mode flags (A20_WATCH_*). */
    uint64_t       flags;
} a20_event_watch_args_t;

#define A20_WATCH_LEVEL   0x1ull

typedef struct a20_pending_event {
    a20_handle_t   source;
    uint32_t       type;
    uint64_t       events;
    uint64_t       user_data;
    uint64_t       data0, data1, data2;
    char           fs_name[32];   /* FS watch: changed entry name (NUL-padded) */
} a20_pending_event_t;

/* ---- Observable event types (docs/zh/native-abi/05-ipc.md §3.3) ---- */

#define A20_EVENT_READABLE        0u
#define A20_EVENT_WRITABLE        1u
#define A20_EVENT_ERROR           2u
#define A20_EVENT_CLOSED          3u
#define A20_EVENT_CONNECTION      4u
#define A20_EVENT_ACCEPT_READY    5u
#define A20_EVENT_EXPIRED         6u
#define A20_EVENT_EXITED          7u
#define A20_EVENT_MESSAGE_READY   8u
#define A20_EVENT_PEER_CLOSED     9u
#define A20_EVENT_SIGNALED       10u

/* Filesystem watch events (docs/zh/native-abi/09-native-abi-deepening.md §6). */
#define A20_EVENT_FS_CREATE      16u
#define A20_EVENT_FS_DELETE      17u
#define A20_EVENT_FS_MODIFY      18u
#define A20_EVENT_FS_RENAME      19u

#define A20_EVENT_MASK(ev)        (1ull << (ev))

typedef struct a20_event_wait_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   queue;
    uint32_t       _pad;
    uint64_t       events;
    uint32_t       max_events;
    uint32_t       _pad2;
    uint64_t       timeout_ns;
    uint32_t       flags;
    uint32_t       out_count;
} a20_event_wait_args_t;

typedef struct a20_event_watch_fs_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   queue;
    a20_handle_t   dir;
    uint64_t       path;
    uint32_t       path_len;
    uint32_t       event_mask;
    uint64_t       user_data;
} a20_event_watch_fs_args_t;

/* ========================================================================
 * Channel structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

#define A20_CH_MAX_DATA    65536
#define A20_CH_MAX_HANDLES 8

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

/* Channel type bit definitions (aligned with a20_object_type_t) */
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

#define A20_NS_FILESYSTEM 0
#define A20_NS_NETWORK    1
#define A20_NS_PID        2
#define A20_NS_DEVICE     3
/* Whole mnt + pid-for-children + user bundle.  Optional flags create fresh
 * namespaces instead of snapshotting the caller's current ones. */
#define A20_NS_PROXY      4
#define A20_NS_PROXY_NEW_MNT  (1u << 0)
#define A20_NS_PROXY_NEW_PID  (1u << 1)
#define A20_NS_PROXY_NEW_USER (1u << 2)
#define A20_NS_PROXY_VALID_FLAGS \
    (A20_NS_PROXY_NEW_MNT | A20_NS_PROXY_NEW_PID | A20_NS_PROXY_NEW_USER)

typedef struct a20_channel_create_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       msg_capacity;
    uint32_t       flags;
    uint64_t       type;            /* a20_channel_type_t* or 0 */
    a20_handle_t   out_endpoints[2];
} a20_channel_create_args_t;

/* Kernel-attested sender identity of the last message received on a channel.
 * valid == 0 means nothing has been dequeued yet. */
#define A20_PEER_CREDS_MAX_GROUPS 32

typedef struct a20_peer_creds_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   channel;
    uint32_t       valid;
    int32_t        pid;
    int32_t        uid;
    int32_t        euid;
    int32_t        gid;
    int32_t        egid;
    uint32_t       ngroups;
    uint32_t       _reserved;
    uint32_t       groups[A20_PEER_CREDS_MAX_GROUPS];
    uint64_t       cap_effective;
    uint64_t       cap_permitted;
    uint64_t       cap_ambient;
} a20_peer_creds_args_t;

typedef struct a20_audit_event {
    uint64_t seq;
    uint64_t timestamp;
    uint32_t type;
    int32_t  result;
    int32_t  pid;
    uint32_t uid;
    uint32_t euid;
    uint32_t loginuid;
    uint32_t _pad;
    uint64_t cap_effective;
    uint64_t arg0;
    uint64_t arg1;
} a20_audit_event_t;

typedef struct a20_audit_read_args {
    uint32_t size;
    uint32_t version;
    uint64_t events;
    uint32_t max_events;
    uint32_t flags;
    uint64_t after_seq;
    uint32_t count;
    uint32_t lost;
} a20_audit_read_args_t;

typedef struct a20_msg_send_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   channel;
    uint32_t       _pad;
    uint64_t       data;
    uint32_t       data_len;
    uint32_t       flags;
    uint64_t       handles;         /* a20_handle_t[] */
    uint32_t       handle_count;
    uint64_t       transfer_rights; /* a20_rights_t[] per-handle, or 0 */
} a20_msg_send_args_t;

typedef struct a20_msg_recv_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   channel;
    uint32_t       _pad;
    uint64_t       data_buf;
    uint32_t       data_buf_len;
    uint32_t       _pad2;
    uint64_t       handle_buf;      /* a20_handle_t[] */
    uint32_t       handle_buf_count;
    uint32_t       flags;           /* A20_MSG_* (was _pad3) */
    uint64_t       out_data_len;
    uint32_t       out_handle_count;
    uint64_t       out_rights_buf;
} a20_msg_recv_args_t;

/* Fused RPC args (mirror of kernel/include/abi/native/types.h). */
typedef struct a20_channel_call_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   channel;
    uint32_t       flags;           /* A20_MSG_* */
    uint64_t       data;
    uint32_t       data_len;
    uint32_t       _pad;
    uint64_t       handles;         /* a20_handle_t[] */
    uint32_t       handle_count;
    uint64_t       transfer_rights; /* a20_rights_t[] per-handle, or 0 */
    uint64_t       reply_buf;
    uint32_t       reply_buf_len;
    uint32_t       _pad2;
    uint64_t       reply_handle_buf;      /* a20_handle_t[] */
    uint32_t       reply_handle_buf_count;
    uint64_t       reply_rights_buf;      /* a20_rights_t[] out, or 0 */
    uint32_t       out_reply_len;         /* out: reply bytes */
    uint32_t       out_reply_handles;     /* out: reply handle count */
} a20_channel_call_args_t;

/* ---- User-space driver (udriver) structures ---- */

typedef struct a20_device_map_mmio_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       prot;            /* bit0 = read, bit1 = write */
    uint32_t       _pad;
    uint64_t       phys_base;
    uint64_t       length;
    uint64_t       out_addr;
} a20_device_map_mmio_args_t;

typedef struct a20_device_irq_listen_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       irq;
    a20_handle_t   queue;
    uint64_t       user_data;
} a20_device_irq_listen_args_t;

typedef struct a20_device_vmo_phys_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   vmo;
    uint32_t       _pad;
    uint64_t       out_paddrs;      /* u64[] */
    uint32_t       max_pages;
    uint32_t       out_count;
} a20_device_vmo_phys_args_t;

#define A20_DEVICE_INFO_F_IOMMU   (1u << 0)
#define A20_DEVICE_INFO_F_BLOCKED (1u << 1)

typedef struct a20_device_info_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       bus;
    uint32_t       vendor;
    uint32_t       device;
    uint32_t       index;
    uint32_t       out_flags;
    uint32_t       out_devid;
    uint32_t       out_irq;
    uint32_t       out_fault_cause;
    uint64_t       out_mmio_base;
    uint64_t       out_mmio_size;
    uint64_t       out_fault_count;
    uint64_t       out_fault_iova;
} a20_device_info_args_t;

/* ---- Capability-bound device handles ---- */

#define A20_DEVICE_BUS_PCI  0U
#define A20_DEVICE_BUS_MMIO 1U

/* Matches kernel enum resource_type for a20_device_get_resource(). */
#define A20_DEVICE_RES_IRQ    1U
#define A20_DEVICE_RES_MMIO   2U
#define A20_DEVICE_RES_DMA    3U
#define A20_DEVICE_RES_MEM    4U
#define A20_DEVICE_RES_IOPORT 5U

#define A20_DEVICE_RIGHT_MMIO (1U << 0)
#define A20_DEVICE_RIGHT_IRQ  (1U << 1)
#define A20_DEVICE_RIGHT_DMA  (1U << 2)
#define A20_DEVICE_RIGHT_CFG  (1U << 3)
#define A20_DEVICE_RIGHT_ALL  (A20_DEVICE_RIGHT_MMIO | A20_DEVICE_RIGHT_IRQ | \
                               A20_DEVICE_RIGHT_DMA | A20_DEVICE_RIGHT_CFG)

typedef struct a20_device_open_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       bus;
    uint32_t       rights;
    uint32_t       vendor;
    uint32_t       device;
    uint32_t       index;
    uint32_t       segment;
    uint64_t       phys_base;
    uint64_t       length;
    a20_handle_t   out_handle;
    uint32_t       _pad2;
} a20_device_open_args_t;

typedef struct a20_device_resource_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   device;
    uint32_t       type;
    uint32_t       index;
    uint32_t       out_type;
    uint32_t       out_flags;
    uint64_t       out_start;
    uint64_t       out_size;
    uint64_t       _pad;
} a20_device_resource_args_t;

typedef struct a20_device_map_resource_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   device;
    uint32_t       index;
    uint32_t       prot;
    uint64_t       out_addr;
} a20_device_map_resource_args_t;

typedef struct a20_device_bind_irq_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   device;
    a20_handle_t   queue;
    uint32_t       index;
    uint32_t       _pad;
    uint64_t       user_data;
} a20_device_bind_irq_args_t;

typedef struct a20_device_map_dma_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   device;
    a20_handle_t   vmo;
    uint32_t       flags;
    uint32_t       out_npages;
    uint64_t       out_iova;
} a20_device_map_dma_args_t;

typedef struct a20_device_block_attach_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   ring_vmo;
    uint32_t       _pad;
    uint64_t       capacity;
    uint64_t       out_doorbell;
    uint32_t       out_instance;
    uint32_t       _pad2;
    a20_handle_t   device_cap;
    uint32_t       flags;
} a20_device_block_attach_args_t;

/* ---- Message flags (channel_send / channel_recv) ---- */

#define A20_MSG_NONBLOCK   (1u << 0)  /* fail with WOULD_BLOCK instead of sleeping */
/* Opt out of per-call private reply routing for channel_call; the legacy
 * shared-endpoint reply path is kept for compatibility and protocol tests. */
#define A20_MSG_LEGACY_REPLY (1u << 1)

/* ========================================================================
 * Network structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

/* Native endpoint record. Port is host-order; scope is an interface index.
 * length is 4/16 for IP or 0..108 local name bytes (including any leading NUL).
 * The kernel interprets no POSIX sockaddr layout in message ABI v2. */
typedef struct a20_net_endpoint {
    uint32_t size, version, family, length;
    uint16_t port, reserved;
    uint32_t scope;
    uint8_t address[16], local_name[108];
} a20_net_endpoint_t;
#define A20_NET_NONBLOCK 1u
#define A20_NET_PEEK 2u
#define A20_NET_WAIT_ALL 4u
#define A20_NET_FULL_LENGTH 8u
#define A20_NET_DATA_TRUNCATED 1u
#define A20_NET_METADATA_TRUNCATED 2u

typedef struct a20_net_addr {
    uint16_t family;    /* AF_INET, AF_INET6 */
    uint16_t port;
    uint32_t _pad;
    uint8_t  addr[16];  /* IPv4 uses first 4 bytes */
} a20_net_addr_t;

typedef struct a20_net_socket_args {
    uint32_t       size;
    uint32_t       version;
    int32_t        domain;
    int32_t        type;
    int32_t        protocol;
    a20_rights_t   rights;
    a20_handle_t   out_socket;
} a20_net_socket_args_t;

typedef struct a20_net_sendmsg_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   socket;
    uint64_t       iov;
    uint32_t       iov_count;
    uint32_t       flags;
    uint64_t       addr;            /* a20_net_addr_t* or 0 */
    uint64_t       control;
    uint32_t       control_len;
    uint64_t       out_sent;
    uint32_t addr_length; /* v2: sizeof(a20_net_endpoint) */
    uint32_t reserved;
} a20_net_sendmsg_args_t;

typedef struct a20_net_recvmsg_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   socket;
    uint64_t       iov;
    uint32_t       iov_count;
    uint32_t       flags;
    uint64_t       addr;            /* a20_net_addr_t* output */
    uint64_t       control;
    uint32_t       control_len;
    uint64_t       out_received;
    uint32_t       out_addr_len;
    uint32_t _v1_tail_padding; /* old v1 tail padding remains untouched */
    uint32_t addr_capacity; /* v2 input; out_addr_len reports full size */
    uint32_t out_flags;     /* v2: A20_NET_*_TRUNCATED */
} a20_net_recvmsg_args_t;

/* Native receive-side SCM_RIGHTS: the kernel installs received files as
 * A20_OBJ_FILE handles and reports their ids in this control buffer. */
#define A20_NET_SCM_MAX_FDS 8
#define A20_NET_SCM_RIGHTS_MAGIC 0x53434d48u /* "SCMH" */

typedef struct a20_net_scm_rights {
    uint32_t magic;
    uint32_t count;
    int32_t  handles[A20_NET_SCM_MAX_FDS];
} a20_net_scm_rights_t;

/* Peer credentials captured by the kernel at connect/accept. */
typedef struct a20_net_peer_creds_args {
    uint32_t size;
    uint32_t version;
    int32_t  pid;
    int32_t  uid;
    int32_t  gid;
    uint32_t valid;
    uint32_t reserved;
} a20_net_peer_creds_args_t;

typedef struct a20_net_socketpair_args {
    uint32_t       size;
    uint32_t       version;
    int32_t        domain;
    int32_t        type;
    int32_t        protocol;
    a20_handle_t   out_sockets[2];
} a20_net_socketpair_args_t;

/* ========================================================================
 * Timer structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_timer_create_args {
    uint32_t       size;
    uint32_t       version;
    a20_handle_t   event_queue;
    uint64_t       user_data;
    uint32_t       flags;
    a20_handle_t   out_timer;
} a20_timer_create_args_t;

/* ========================================================================
 * Security structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_security_context {
    uint32_t       size;
    uint32_t       version;
    int32_t        uid;
    int32_t        euid;
    int32_t        gid;
    int32_t        egid;
    int32_t        ngroups;
    int32_t        _pad;
    uint64_t       groups;          /* int[] */
    uint64_t       cap_effective;
    uint64_t       namespace_mask;
    a20_rights_t   effective_rights;
    uint32_t       flags;
    uint32_t       label;           /* Security label: 0=L, 1=M, 2=H */
} a20_security_context_t;

/* ========================================================================
 * Debug structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_regs {
    uint64_t       regs[32];
    uint64_t       pc;
    uint64_t       sp;
    uint64_t       sr;
} a20_regs_t;

/* Stop kinds reported by debug_wait / debug_event. */
#define A20_DEBUG_STOP_SIGNAL        1
#define A20_DEBUG_STOP_EVENT         2
#define A20_DEBUG_STOP_SYSCALL_ENTRY 3
#define A20_DEBUG_STOP_SYSCALL_EXIT  4
#define A20_DEBUG_EVENT_EXEC         4
#define A20_DEBUG_EVENT_EXIT         6
#define A20_DEBUG_RESUME_CONT        0
#define A20_DEBUG_RESUME_SYSCALL     1

typedef struct a20_debug_event_info {
    uint32_t       size;        /* sizeof(a20_debug_event_info_t) */
    uint32_t       version;     /* 1 */
    uint32_t       kind;        /* A20_DEBUG_STOP_* */
    uint32_t       sig;         /* stop signal (0 when kind != SIGNAL) */
    uint32_t       event;       /* A20_DEBUG_EVENT_* (0 when kind != EVENT) */
    uint32_t       reserved;
    uint64_t       event_msg;   /* event payload (e.g. exit code) */
} a20_debug_event_info_t;

/* Kernel extension point info (kernel/include/abi/native/types.h). */
typedef struct a20_ext_point_info {
    uint32_t       size;        /* sizeof(a20_ext_point_info_t) */
    uint32_t       version;     /* 1 */
    uint32_t       id;
    uint32_t       nwords;      /* context size in 64-bit words */
    char           name[32];
} a20_ext_point_info_t;

/* ========================================================================
 * Sync structures (kernel/include/abi/native/types.h)
 * ======================================================================== */

#define A20_TIMEOUT_INFINITE  ((uint64_t)-1)

/* 32-bit user atomics: sequentially consistent on every execution domain.
 * The kernel pins the mapping and uses its configured atomic provider. */
#define A20_ATOMIC32_LOAD 0u
#define A20_ATOMIC32_STORE 1u
#define A20_ATOMIC32_EXCHANGE 2u
#define A20_ATOMIC32_COMPARE_EXCHANGE 3u
typedef struct a20_atomic32_args {
    uint32_t size, version;
    uint64_t addr;
    uint32_t operation, expected, desired, flags;
    uint32_t observed, exchanged;
} a20_atomic32_args_t;

typedef struct a20_futex_wait_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       addr;
    uint32_t       expected;
    uint32_t       flags;
    uint64_t       timeout_ns;
} a20_futex_wait_args_t;

typedef struct a20_futex_wake_args {
    uint32_t       size;
    uint32_t       version;
    uint64_t       addr;
    uint32_t       count;
    uint32_t       flags;
    uint32_t       out_woken;
    uint32_t       reserved;
} a20_futex_wake_args_t;

/* ========================================================================
 * System info (kernel/include/abi/native/types.h)
 * ======================================================================== */

typedef struct a20_system_info {
    uint32_t       size;
    uint32_t       struct_version;
    char           sysname[64];
    char           nodename[64];
    char           release[64];
    char           version[64];
    char           machine[64];
    uint64_t       total_ram;
    uint64_t       free_ram;
    uint64_t       total_swap;
    uint64_t       free_swap;
    uint16_t       num_procs;
    uint16_t       _pad;
    uint32_t       configured_cpus;
    uint32_t       online_cpus;
    uint32_t       current_cpu;
    uint32_t       page_size;
    uint64_t       uptime_ns;
} a20_system_info_t;

/* ========================================================================
 * Cluster (kernel/include/abi/native/types.h, docs/zh/cluster/01-abi.md)
 * ======================================================================== */

typedef struct a20_node_id {
    uint8_t bytes[16];
} a20_node_id_t;

#define A20_CLUSTER_CAP_RELAY     (1u << 0)
#define A20_CLUSTER_CAP_RELIABLE  (1u << 1)
#define A20_CLUSTER_CAP_LEAF      (1u << 2)
#define A20_CLUSTER_CAP_ONEWAY    (1u << 4) /* opt-in reliable business SEND */
#define A20_CLUSTER_CAPS_ALL      (A20_CLUSTER_CAP_RELAY | \
                                   A20_CLUSTER_CAP_RELIABLE | \
                                   A20_CLUSTER_CAP_LEAF | A20_CLUSTER_CAP_ONEWAY)

#define A20_EXPORT_REPLACE      (1u << 0)
#define A20_EXPORT_LOCAL_ONLY   (1u << 1)
#define A20_EXPORT_WORK         (1u << 2) /* service speaks CW/1 */
#define A20_EXPORT_ONEWAY       (1u << 3) /* receive only; no business replies */
#define A20_EXPORT_FLAGS_ALL    (A20_EXPORT_REPLACE | A20_EXPORT_LOCAL_ONLY | \
                                  A20_EXPORT_WORK | A20_EXPORT_ONEWAY)

#define A20_CONNECT_RELIABLE    (1u << 0)
#define A20_CONNECT_ONEWAY      (1u << 1) /* requires RELIABLE; write-only handle */
#define A20_CONNECT_FLAGS_ALL   (A20_CONNECT_RELIABLE | A20_CONNECT_ONEWAY)

#define A20_ROUTE_ADD       0u
#define A20_ROUTE_DEL       1u
#define A20_ROUTE_REPLACE   2u
#define A20_ROUTE_DEL_MATCH 3u /* Delete only an exact route tuple. */
#define A20_ROUTE_LEARN     4u /* Upsert only absent or dynamic routes. */
#define A20_ROUTE_DYNAMIC  0x80000000u

#define A20_CLX_EVENT_LINK_UP        (1u << 0)
#define A20_CLX_EVENT_LINK_DOWN      (1u << 1)
#define A20_CLX_EVENT_ROUTE_LOST     (1u << 2)
#define A20_CLX_EVENT_EXPORT_DROPPED (1u << 3)
#define A20_CLX_EVENT_MASK_ALL       0xFu

#define A20_CLX_LINK_DOWN     0u
#define A20_CLX_LINK_SUSPECT  1u
#define A20_CLX_LINK_UP       2u

#define A20_CLX_TRANSPORT_LOOPBACK 0u
#define A20_CLX_TRANSPORT_UDP      1u
#define A20_CLX_TRANSPORT_UART     2u

#define A20_CLUSTER_SERVICE_NAME_MAX 64

typedef struct a20_cluster_set_self_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       caps;
    uint32_t       _pad;
    a20_node_id_t  node_id;
    uint64_t       reserved[2];
} a20_cluster_set_self_args_t;

typedef struct a20_cluster_export_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       flags;
    uint32_t       _pad;
    a20_handle_t   channel;
    const char    *service_name;
    uint32_t       name_len;
    uint32_t       reserved;
} a20_cluster_export_args_t;

typedef struct a20_cluster_connect_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       flags;
    uint32_t       slot;
    a20_node_id_t  node_id;
    const char    *service_name;
    uint32_t       name_len;
    uint32_t       timeout_ms;
    uint32_t       reserved;
} a20_cluster_connect_args_t;

/* Version 2 appends a mandatory expected boot epoch. Version 1 is unchanged. */
typedef struct a20_cluster_connect_args_v2 {
    a20_cluster_connect_args_t base;
    uint64_t expected_boot_epoch;
} a20_cluster_connect_args_v2_t;

typedef struct a20_cluster_route_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       op;
    uint32_t       transport_id;
    a20_node_id_t  node_id;
    uint8_t        next_hop[16];
    uint32_t       next_hop_len;
    uint32_t       metric;
    uint32_t       reserved;
} a20_cluster_route_args_t;

typedef struct a20_cluster_event_subscribe_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       mask;
    uint32_t       reserved;
} a20_cluster_event_subscribe_args_t;

typedef struct a20_cluster_link_status_args {
    uint32_t       size;
    uint32_t       version;
    uint32_t       reserved;
    uint32_t       _pad;
    a20_node_id_t  node_id;
    uint32_t       state;
    uint32_t       rtt_us;
    uint64_t       tx_frames;
    uint64_t       rx_frames;
    uint64_t       tx_drops;
    uint64_t       rx_drops;
    uint64_t       retransmits;
    uint64_t       last_hello_age_ms;
} a20_cluster_link_status_args_t;

/* ========================================================================
 * Resource limits (kernel/include/abi/native/resource.h)
 * ======================================================================== */

typedef struct a20_resource_limits {
    uint32_t max_handles;          /* max handle table entries (default 4096) */
    uint32_t max_channels;         /* max active channel endpoints (default 256) */
    uint32_t max_event_queues;     /* max active event queues (default 64) */
    uint32_t max_channel_depth;    /* max messages per channel endpoint (default 1024) */
    uint32_t max_event_capacity;   /* max events in ring buffer (default 256) */
    uint32_t max_vmo_count;        /* max VMOs per task (default 512) */
    uint64_t max_memory_bytes;     /* max address-space/VMO bytes, 0 = unlimited */
    uint32_t max_threads;          /* max threads per process, 0 = unlimited */
    uint32_t max_pending_ops;      /* max pending async operations (default 64) */
} a20_resource_limits_t;

/* Default limits */
#define A20_LIMIT_HANDLES_DEFAULT         (4096 + 64)
#define A20_LIMIT_CHANNELS_DEFAULT         256
#define A20_LIMIT_EVENT_QUEUES_DEFAULT      64
#define A20_LIMIT_CHANNEL_DEPTH_DEFAULT   1024
#define A20_LIMIT_EVENT_CAPACITY_DEFAULT   256
#define A20_LIMIT_VMO_COUNT_DEFAULT        512
#define A20_LIMIT_MEMORY_DEFAULT    (1ULL << 30)  /* 1 GB */
#define A20_LIMIT_THREADS_DEFAULT            128
#define A20_LIMIT_PENDING_OPS_DEFAULT         64

/* Absolute maximums (hard caps, not configurable) */
#define A20_LIMIT_HANDLES_ABSOLUTE         (2u << 20)
#define A20_LIMIT_CHANNELS_ABSOLUTE         4096
#define A20_LIMIT_EVENT_QUEUES_ABSOLUTE     1024
#define A20_LIMIT_CHANNEL_DEPTH_ABSOLUTE     8192
#define A20_LIMIT_EVENT_CAPACITY_ABSOLUTE    4096
#define A20_LIMIT_VMO_COUNT_ABSOLUTE         8192
#define A20_LIMIT_MEMORY_ABSOLUTE     (4ULL << 30)  /* 4 GB */
#define A20_LIMIT_THREADS_ABSOLUTE          4096
#define A20_LIMIT_PENDING_OPS_ABSOLUTE       512
#define A20_LIMIT_VMO_PAGES_ABSOLUTE       (1u << 20)
#define A20_LIMIT_CPU_QUOTA_US_MAX         1000000000u
#define A20_LIMIT_CPU_PERIOD_US_MIN          1000u
#define A20_LIMIT_CPU_PERIOD_US_MAX        1000000000u
#define A20_CPU_PERIOD_US_DEFAULT          100000u

/* Cascading depth limit (docs/zh/native-abi/03-handle.md §3.3) */
#define A20_CASCADE_DEPTH_MAX              2

static inline void a20_resource_limits_init_default(a20_resource_limits_t *l)
{
    l->max_handles        = A20_LIMIT_HANDLES_DEFAULT;
    l->max_channels       = A20_LIMIT_CHANNELS_DEFAULT;
    l->max_event_queues   = A20_LIMIT_EVENT_QUEUES_DEFAULT;
    l->max_channel_depth  = A20_LIMIT_CHANNEL_DEPTH_DEFAULT;
    l->max_event_capacity = A20_LIMIT_EVENT_CAPACITY_DEFAULT;
    l->max_vmo_count      = A20_LIMIT_VMO_COUNT_DEFAULT;
    l->max_memory_bytes   = A20_LIMIT_MEMORY_DEFAULT;
    l->max_threads        = A20_LIMIT_THREADS_DEFAULT;
    l->max_pending_ops    = A20_LIMIT_PENDING_OPS_DEFAULT;
}

static inline int a20_limit_handles(uint32_t count, uint32_t limit)
{
    return count >= limit ? -1 : 0;
}

static inline int a20_limit_channel_depth(uint32_t depth, uint32_t limit)
{
    return depth > limit ? -1 : 0;
}

static inline int a20_limit_event_capacity(uint32_t cap, uint32_t limit)
{
    return cap > limit ? -1 : 0;
}

static inline int a20_limit_memory(uint64_t current, uint64_t requested, uint64_t limit)
{
    if (limit == 0) return 0;
    return (current + requested) > limit ? -1 : 0;
}

/* ========================================================================
 * Userspace convenience constants (not part of the kernel ABI numbers)
 * ======================================================================== */

#define A20_SEEK_START   0
#define A20_SEEK_CURRENT 1
#define A20_SEEK_END     2

/* High-level time value used by the SDK clock/timer helpers. */
typedef struct {
    uint64_t secs;
    uint64_t nsecs;
} a20_time_t;

#ifdef __cplusplus
}
#endif

#endif /* _A20_TYPES_H */
