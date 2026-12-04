/*
 * A20OS userland account and authentication library.
 *
 * This is deliberately a small, auditable implementation of the parts of a
 * Unix identity system the kernel does not provide: account lookup, shadow
 * verification, password quality, login-defs policy, session credential
 * drop, and account file maintenance.  It is shared by a20-login, a20-su,
 * a20-passwd and the account administration helpers so that every path uses
 * the same parser, the same hashing parameters and the same DAC checks.
 *
 * The library never trusts a path from the environment when it runs inside a
 * setuid binary.  The `root` argument is a test/chroot helper: normal tools
 * pass "" and read the live /etc tree.  A root prefix is only supplied by
 * programs that are already root and intentionally operate on another tree.
 */
#ifndef A20_AUTH_H
#define A20_AUTH_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "a20auth/session_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A20_AUTH_NAME_LEN 32
#define A20_AUTH_FIELD_LEN 256
#define A20_AUTH_HASH_LEN 256
#define A20_AUTH_MAX_GROUPS 32
#define A20_AUTH_MAX_FILE (1024u * 1024u)

/* Linux's audit loginuid has this value until a session establishes it. */
#define A20_LOGINUID_UNSET 0xFFFFFFFFu

/* Result codes.  Zero is success; the negative values are stable ABI for the
 * command-line tools and for the host tests. */
#define A20_AUTH_OK             0
#define A20_AUTH_E_DENIED      (-1)  /* password mismatch */
#define A20_AUTH_E_LOCKED      (-2)  /* rate-limit lockout */
#define A20_AUTH_E_EXPIRED     (-3)  /* account or password expired */
#define A20_AUTH_E_NEED_CHANGE (-4)  /* password change required at login */
#define A20_AUTH_E_NO_ACCOUNT  (-5)  /* unknown account */
#define A20_AUTH_E_ERROR       (-6)  /* malformed database or I/O error */

typedef struct a20_auth_policy {
    unsigned min_password_len;
    unsigned max_failures;          /* 0 disables the lockout */
    unsigned failure_window_secs;
    unsigned lockout_secs;
    unsigned hash_rounds;           /* SHA-512 crypt rounds */
    int      root_lockout;          /* 0: rate-limit root, never lock it */
    int      allow_empty_password;  /* must stay 0 for normal systems */
    uid_t    uid_min;
    uid_t    uid_max;
    gid_t    gid_min;
    gid_t    gid_max;
    mode_t   home_mode;
    mode_t   umask;
    /* Raw [session] keys from auth.conf.  Use
     * a20_auth_session_policy_compile() to add per-account defaults. */
    a20_session_policy_t session;
} a20_auth_policy_t;

typedef struct a20_account {
    char  name[A20_AUTH_NAME_LEN + 1];
    uid_t uid;
    gid_t gid;
    char  gecos[A20_AUTH_FIELD_LEN];
    char  home[A20_AUTH_FIELD_LEN];
    char  shell[A20_AUTH_FIELD_LEN];

    /* Shadow state.  `hash` is the crypt(3) setting, including the leading
     * $6$...$ salt; it is empty when the account has no shadow entry. */
    char  hash[A20_AUTH_HASH_LEN];
    int   has_shadow;
    int   has_password;        /* a non-locked hash is present */
    int   locked;              /* leading ! or * */
    long  last_change;         /* days since 1970-01-01, -1 if unset */
    long  min_days;
    long  max_days;
    long  warn_days;
    long  inactive_days;
    long  expire_days;
} a20_account_t;

/* ---- account database ------------------------------------------------ */

/* Hold this fd across a daemon request or an administrative read/modify/write
 * operation. close() releases it. Returns a negative errno on failure. */
int a20_auth_db_lock(const char *root);
int a20_auth_root_tty_allowed(const char *root, const char *tty);

/* Account/group names are restricted to [A-Za-z0-9_][A-Za-z0-9_.-]*, at most
 * A20_AUTH_NAME_LEN bytes.  This is the one validator used before a name is
 * placed in a /etc line or in a /run state-file name. */
int a20_auth_valid_name(const char *name);
int a20_auth_policy_defaults(a20_auth_policy_t *policy);
int a20_auth_policy_load(const char *root, a20_auth_policy_t *policy);
/* Compile the configured raw session keys plus per-account defaults into the
 * baseline that both login and the session broker apply. */
void a20_auth_session_policy_compile(const a20_auth_policy_t *policy,
                                     const a20_account_t *acct,
                                     a20_session_policy_t *out);

int a20_auth_lookup(const char *root, const char *name, a20_account_t *out);
int a20_auth_lookup_uid(const char *root, uid_t uid, a20_account_t *out);
int a20_auth_group_gid(const char *root, const char *name, gid_t *gid);
int a20_auth_gid_exists(const char *root, gid_t gid);
/* Fills out[0..] with the primary gid and every supplementary membership.
 * Returns the count, or a negative A20_AUTH_E_* value. */
int a20_auth_groups_for(const char *root, const a20_account_t *acct,
                        gid_t *out, size_t cap);

/* ---- password verification and policy -------------------------------- */

/* Verifies `password` for `name`.  On A20_AUTH_E_NEED_CHANGE the password was
 * correct but its aging policy requires a change; the caller should run the
 * change flow before starting the session.  `out` may be NULL. */
int a20_auth_verify_password(const char *root, const char *name,
                             const char *password, a20_account_t *out);
/* Check the same account snapshot used for authorization and session setup. */
int a20_auth_account_status(const a20_account_t *acct);
int a20_auth_check_password(const a20_account_t *acct, const char *password,
                            const a20_auth_policy_t *policy);
int a20_auth_verify_hash(const char *password, const char *hash);
int a20_auth_make_hash(const char *password, unsigned rounds,
                       char *out, size_t cap);
int a20_auth_check_quality(const a20_auth_policy_t *policy,
                           const char *name, const char *password,
                           char *why, size_t why_cap);

/* Rate limiting for an existing account.  A successful authentication clears
 * the record.  `retry_after`/`locked_for` are seconds and may be NULL. */
int a20_auth_rate_limit(const char *root, const char *name,
                        const a20_auth_policy_t *policy,
                        unsigned *retry_after);
int a20_auth_record_failure(const char *root, const char *name,
                            const a20_auth_policy_t *policy,
                            unsigned *locked_for);
void a20_auth_record_success(const char *root, const char *name);

/* ---- credential and session transitions ------------------------------ */

/* Drops supplementary groups, gid and uid to the account's ids.  The caller
 * must already be root (or hold CAP_SETUID/CAP_SETGID).  The real, effective
 * and saved ids are all replaced, so the process cannot regain its previous
 * identity.  This does not chdir or exec. */
int a20_auth_drop_privileges(const char *root, const a20_account_t *acct,
                             char *err, size_t err_cap);

/* ---- password and account maintenance -------------------------------- */

/* Changes a password.  When `privileged` is zero the current password must
 * verify.  The shadow file is rewritten atomically with mode 0600 and root
 * ownership. */
int a20_auth_change_password(const char *root, const char *name,
                             const char *old_password, const char *new_password,
                             int privileged, char *err, size_t err_cap);
int a20_auth_lock(const char *root, const char *name, int locked,
                  char *err, size_t err_cap);

typedef struct a20_useradd_opts {
    uid_t uid;
    gid_t gid;
    int   have_uid;
    int   have_gid;
    const char *gecos;
    const char *home;
    const char *shell;
    const char *groups;      /* comma-separated supplementary groups */
    int   create_home;
    int   system_account;    /* use the SYS_UID range, never above uid_max */
} a20_useradd_opts_t;

int a20_auth_useradd(const char *root, const char *name,
                     const a20_useradd_opts_t *opts,
                     char *err, size_t err_cap);
int a20_auth_userdel(const char *root, const char *name, int remove_home,
                     char *err, size_t err_cap);
int a20_auth_groupadd(const char *root, const char *name, gid_t gid,
                      int have_gid, char *err, size_t err_cap);
int a20_auth_usermod_groups(const char *root, const char *name,
                            const char *groups, int append,
                            char *err, size_t err_cap);
/* Update the passwd shell and/or home fields.  Pass NULL to leave a field
 * unchanged.  The new path must be absolute and must not contain ':' or a
 * newline; the account's gecos and ids are preserved. */
int a20_auth_usermod_fields(const char *root, const char *name,
                            const char *new_shell, const char *new_home,
                            char *err, size_t err_cap);

/* Convenience for callers that only need a human-readable errno. */
const char *a20_auth_strerror(int rc);

#ifdef __cplusplus
}
#endif

#endif /* A20_AUTH_H */
