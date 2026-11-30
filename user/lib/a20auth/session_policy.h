#ifndef A20_LIB_A20AUTH_SESSION_POLICY_H
#define A20_LIB_A20AUTH_SESSION_POLICY_H

#include <stdint.h>

/*
 * Compiled session baseline shared by a20-login and the Native session
 * broker.  The source is /etc/a20/auth.conf (global keys) plus per-account
 * defaults chosen by a20_auth_session_policy_compile().
 *
 * rlimit_soft/rlimit_hard use UINT64_MAX for RLIM_INFINITY.  The kernel
 * spawn-v4 path applies these values before the child becomes runnable; login
 * applies them with setrlimit() before dropping credentials.
 */
#define A20_SESSION_RLIMIT_NOFILE 0
#define A20_SESSION_RLIMIT_NPROC  1
#define A20_SESSION_RLIMIT_AS     2
#define A20_SESSION_RLIMIT_CORE   3
#define A20_SESSION_RLIMIT_STACK  4
#define A20_SESSION_RLIMIT_COUNT  5

#define A20_SESSION_RLIMIT_BIT(r)          (1u << (r))
#define A20_SESSION_RLIMIT_ALL             0x1Fu
#define A20_SESSION_RLIMIT_UNLIMITED       UINT64_MAX

/* Bits 0..40 are the Linux capability set A20OS implements. */
#define A20_SESSION_ALL_CAPS               ((1ULL << 41) - 1)

/* Landlock access bits, matching kernel/include/security/landlock.h. */
#define A20_SESSION_LL_EXECUTE       (1ULL << 0)
#define A20_SESSION_LL_WRITE_FILE    (1ULL << 1)
#define A20_SESSION_LL_READ_FILE     (1ULL << 2)
#define A20_SESSION_LL_READ_DIR      (1ULL << 3)
#define A20_SESSION_LL_REMOVE_DIR    (1ULL << 4)
#define A20_SESSION_LL_REMOVE_FILE   (1ULL << 5)
#define A20_SESSION_LL_MAKE_CHAR     (1ULL << 6)
#define A20_SESSION_LL_MAKE_DIR      (1ULL << 7)
#define A20_SESSION_LL_MAKE_REG      (1ULL << 8)
#define A20_SESSION_LL_MAKE_SOCK     (1ULL << 9)
#define A20_SESSION_LL_MAKE_FIFO     (1ULL << 10)
#define A20_SESSION_LL_MAKE_BLOCK    (1ULL << 11)
#define A20_SESSION_LL_MAKE_SYM      (1ULL << 12)
#define A20_SESSION_LL_REFER         (1ULL << 13)
#define A20_SESSION_LL_TRUNCATE      (1ULL << 14)
#define A20_SESSION_LL_IOCTL_DEV     (1ULL << 15)
#define A20_SESSION_LL_ALL           0xFFFFu

#define A20_SESSION_LANDLOCK_MAX_RULES 8
#define A20_SESSION_LANDLOCK_PATH_MAX  128

/* Packed MLS label: level in bits 0..2, categories in bits 8..23. */
#define A20_SESSION_MLS_LEVEL_MASK    0x7u
#define A20_SESSION_MLS_CATEGORY_MASK 0xFFFFu
#define A20_SESSION_MLS_PACK(level, cats) \
    ((uint32_t)(level) | ((uint32_t)(cats) << 8))
/* Ordinary Native sessions default to classification level 2 (the legacy
 * "confidential" level) with no categories.  Root sessions are exempt. */
#define A20_SESSION_MLS_CEILING_DEFAULT A20_SESSION_MLS_PACK(2, 0)

/* Linux ABI extension: one-way narrowing of the current task's ceiling.
 * Requires CAP_SYS_ADMIN; used by a20-login before dropping privileges. */
#define A20_SESSION_PR_MLS_CEILING 0xA211

typedef struct a20_session_landlock_rule {
    char     path[A20_SESSION_LANDLOCK_PATH_MAX];
    uint64_t access;
} a20_session_landlock_rule_t;

typedef struct a20_session_policy {
    uint64_t cap_bounding;
    uint32_t cap_bounding_set;
    uint32_t rlimit_mask;              /* A20_SESSION_RLIMIT_BIT() */
    uint64_t rlimit_soft[A20_SESSION_RLIMIT_COUNT];
    uint64_t rlimit_hard[A20_SESSION_RLIMIT_COUNT];

    /* Landlock baseline.  handled == 0 disables the ruleset. */
    uint64_t landlock_handled;
    uint32_t landlock_rule_count;
    uint32_t _landlock_pad;
    a20_session_landlock_rule_t landlock_rules[A20_SESSION_LANDLOCK_MAX_RULES];

    /* Fixed MLS clearance ceiling; only meaningful for Native sessions. */
    uint32_t mls_ceiling;
    uint32_t mls_ceiling_set;
} a20_session_policy_t;

#endif /* A20_LIB_A20AUTH_SESSION_POLICY_H */
