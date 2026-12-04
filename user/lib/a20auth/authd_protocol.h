#ifndef A20_LIB_A20AUTH_AUTHD_PROTOCOL_H
#define A20_LIB_A20AUTH_AUTHD_PROTOCOL_H

#include <stdint.h>

#include "a20auth/session_policy.h"

/*
 * Wire protocol between the authentication clients and a20-authd.
 *
 * The daemon is the only process that needs the shadow database and the
 * rate-limit state.  Requests carry a bounded user/password pair; the daemon
 * authenticates the caller with SO_PEERCRED, so the client cannot name a
 * different identity than the kernel observed at connect time.
 */
#define A20_AUTHD_MAGIC   0x41323044u  /* "A20D" */
/* Version 2 adds LOOKUP and an account-metadata response payload.  Version 3
 * adds SESSION_POLICY with cap_bounding/rlimits; version 4 adds the Landlock
 * directory baseline and MLS clearance ceiling. Version 5 returns identity and
 * policy from the verified account and supports checked password changes.
 * The daemon and every client
 * are built from this header; a version mismatch is rejected instead of
 * misreading the larger response. */
#define A20_AUTHD_VERSION 5u
#define A20_AUTHD_SOCKET  "/run/a20-authd.sock"
/* Created after listen(); clients and rcS use it to avoid connecting during
 * the bind/listen window. */
#define A20_AUTHD_READY   "/run/a20-authd.ready"

#define A20_AUTHD_USER_LEN 64
#define A20_AUTHD_PASS_LEN 256
#define A20_AUTHD_FIELD_LEN 256

/* CHANGE may require proof of the old password even for a login daemon.
 * SESSION_POLICY may require an active account for a passwordless self-su. */
#define A20_AUTHD_CHANGE_VERIFY_OLD 1u
#define A20_AUTHD_SESSION_REQUIRE_ACTIVE 1u

enum a20_authd_op {
    A20_AUTHD_OP_VERIFY = 1,
    A20_AUTHD_OP_CHANGE = 2,
    A20_AUTHD_OP_LOCK   = 3,
    A20_AUTHD_OP_ENROLL = 4,
    /* Return account metadata without the password hash.  This is what lets
     * login/su build a session without parsing /etc/shadow themselves. */
    A20_AUTHD_OP_LOOKUP = 5,
    /* Return the compiled session baseline (cap_bounding + rlimits) for a
     * user.  login and the session broker use the same answer. */
    A20_AUTHD_OP_SESSION_POLICY = 6,
};

typedef struct a20_authd_request {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t flags;
    char     user[A20_AUTHD_USER_LEN];
    char     password[A20_AUTHD_PASS_LEN];
    char     new_password[A20_AUTHD_PASS_LEN];
} a20_authd_request_t;

typedef struct a20_authd_response {
    uint32_t magic;
    uint32_t version;
    int32_t  status;
    uint32_t reserved;
    char     message[160];

    /* Account metadata for LOOKUP, SESSION_POLICY and successful VERIFY.
     * The password hash stays in the daemon. A caller gets the identity
     * and aging state needed to build a session, not the verifier. */
    int32_t  uid;
    int32_t  gid;
    int32_t  locked;
    int32_t  has_shadow;
    int32_t  has_password;
    int32_t  _pad;
    int64_t  last_change;
    int64_t  min_days;
    int64_t  max_days;
    int64_t  warn_days;
    int64_t  inactive_days;
    int64_t  expire_days;
    char     name[A20_AUTHD_USER_LEN];
    char     gecos[A20_AUTHD_FIELD_LEN];
    char     home[A20_AUTHD_FIELD_LEN];
    char     shell[A20_AUTHD_FIELD_LEN];

    /* Compiled baseline for SESSION_POLICY and successful VERIFY. */
    uint64_t session_cap_bounding;
    uint32_t session_cap_bounding_set;
    uint32_t session_rlimit_mask;
    uint64_t session_rlimit_soft[A20_SESSION_RLIMIT_COUNT];
    uint64_t session_rlimit_hard[A20_SESSION_RLIMIT_COUNT];
    uint64_t session_landlock_handled;
    uint32_t session_landlock_rule_count;
    uint32_t session_mls_ceiling;
    uint32_t session_mls_ceiling_set;
    uint32_t _pad_session;
    a20_session_landlock_rule_t
        session_landlock_rules[A20_SESSION_LANDLOCK_MAX_RULES];
} a20_authd_response_t;

#endif /* A20_LIB_A20AUTH_AUTHD_PROTOCOL_H */
