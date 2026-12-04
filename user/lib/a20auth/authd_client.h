#ifndef A20_LIB_A20AUTH_AUTHD_CLIENT_H
#define A20_LIB_A20AUTH_AUTHD_CLIENT_H

#include <stddef.h>

#include "a20auth/auth.h"

/* True when the privilege-separated authentication daemon is reachable. */
int a20_authd_available(void);

/*
 * All calls return A20_AUTH_OK or a negative A20_AUTH_E_* / A20_AUTHD_E_*
 * status.  @err receives the daemon's human-readable reason on failure.
 * The daemon performs rate limiting and success/failure recording itself.
 */
int a20_authd_verify(const char *user, const char *password,
                     char *err, size_t err_cap);
/* NULL password selects the metadata-only path for a real-root forced login. */
int a20_authd_login_session(const char *user, const char *password,
                            a20_account_t *acct, a20_session_policy_t *policy,
                            char *err, size_t err_cap);
int a20_authd_change(const char *user, const char *old_password,
                     const char *new_password, char *err, size_t err_cap);
int a20_authd_lock(const char *user, int locked, char *err, size_t err_cap);
int a20_authd_enroll_root(const char *new_password, char *err, size_t err_cap);

/*
 * Fetch the account identity/aging metadata needed to build a session.
 * The daemon returns no password hash; @out->hash is always empty.  A
 * non-root caller may only look up its own account, mirroring VERIFY.
 */
int a20_authd_lookup(const char *user, a20_account_t *out,
                     char *err, size_t err_cap);

/*
 * Fetch the compiled session baseline for @user.  authd owns the parser, so
 * login and the session broker apply exactly the same cap_bounding/rlimit
 * values.
 */
int a20_authd_session_policy(const char *user, a20_session_policy_t *out,
                             char *err, size_t err_cap);

#endif /* A20_LIB_A20AUTH_AUTHD_CLIENT_H */
