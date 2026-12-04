/*
 * Client side of the a20-authd protocol.  See authd_protocol.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/authd_client.h"
#include "a20auth/authd_protocol.h"
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static void copy_err(char *err, size_t cap, const char *msg)
{
    if (!err || cap == 0)
        return;
    snprintf(err, cap, "%s", msg ? msg : "authentication daemon error");
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
    __asm__ volatile("" ::: "memory");
}

static int send_all(int fd, const void *buf, size_t len)
{
    const unsigned char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *buf, size_t len)
{
    unsigned char *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

int a20_authd_available(void)
{
    /* The ready marker is published after listen(), so a caller cannot race
     * the bind-to-listen window and treat a connect() failure as an auth
     * failure.  A stale pair after a crash still fails at connect(), which
     * every caller already reports as "daemon did not answer". */
    /* AT_EACCESS matters here: a20-login/a20-su run with euid 0 but a
     * non-root real uid, and plain access() would evaluate /run with the
     * real identity.  F_OK needs only path traversal, but that traversal
     * must still use the credential that will actually connect. */
    return faccessat(AT_FDCWD, A20_AUTHD_SOCKET, F_OK, AT_EACCESS) == 0 &&
           faccessat(AT_FDCWD, A20_AUTHD_READY, F_OK, AT_EACCESS) == 0;
}

static int authd_call(a20_authd_request_t *req, a20_authd_response_t *out,
                      char *err, size_t err_cap)
{
    int rc = A20_AUTH_E_ERROR;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        copy_err(err, err_cap, "cannot create authentication socket");
        return rc;
    }
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", A20_AUTHD_SOCKET);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        copy_err(err, err_cap, "authentication daemon is not running");
        close(fd);
        return rc;
    }

    if (!a20_peer_is_root(fd)) {
        copy_err(err, err_cap, "untrusted authentication socket");
        close(fd);
        return rc;
    }

    req->magic = A20_AUTHD_MAGIC;
    req->version = A20_AUTHD_VERSION;
    a20_authd_response_t resp;
    memset(&resp, 0, sizeof(resp));
    if (send_all(fd, req, sizeof(*req)) < 0 ||
        recv_all(fd, &resp, sizeof(resp)) < 0) {
        copy_err(err, err_cap, "authentication daemon did not answer");
        close(fd);
        return rc;
    }
    close(fd);

    if (resp.magic != A20_AUTHD_MAGIC || resp.version != A20_AUTHD_VERSION) {
        copy_err(err, err_cap, "authentication protocol mismatch");
        return rc;
    }
    resp.message[sizeof(resp.message) - 1] = '\0';
    if (resp.status != A20_AUTH_OK)
        copy_err(err, err_cap, resp.message);
    rc = resp.status;
    if (out)
        *out = resp;
    wipe(&resp, sizeof(resp));
    return rc;
}

static int fill_identity(a20_authd_request_t *req, const char *user,
                         char *err, size_t err_cap)
{
    memset(req, 0, sizeof(*req));
    if (!user || !a20_auth_valid_name(user) ||
        strlen(user) >= sizeof(req->user)) {
        copy_err(err, err_cap, "invalid account name");
        return -1;
    }
    snprintf(req->user, sizeof(req->user), "%s", user);
    return 0;
}

static int passwords_fit(const char *old, const char *newpw, char *err, size_t cap)
{
    if ((old && strlen(old) >= A20_AUTHD_PASS_LEN) ||
        (newpw && strlen(newpw) >= A20_AUTHD_PASS_LEN)) {
        copy_err(err, cap, "password exceeds protocol limit");
        return 0;
    }
    return 1;
}

int a20_authd_change(const char *user, const char *old_password,
                     const char *new_password, char *err, size_t err_cap)
{
    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    if (!passwords_fit(old_password, new_password, err, err_cap))
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_CHANGE;
    req.flags = old_password ? A20_AUTHD_CHANGE_VERIFY_OLD : 0;
    if (old_password)
        snprintf(req.password, sizeof(req.password), "%s", old_password);
    if (new_password)
        snprintf(req.new_password, sizeof(req.new_password), "%s",
                 new_password);
    int rc = authd_call(&req, NULL, err, err_cap);
    wipe(&req, sizeof(req));
    return rc;
}

int a20_authd_lock(const char *user, int locked, char *err, size_t err_cap)
{
    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_LOCK;
    req.flags = locked ? 1u : 0u;
    int rc = authd_call(&req, NULL, err, err_cap);
    wipe(&req, sizeof(req));
    return rc;
}

int a20_authd_enroll_root(const char *new_password, char *err, size_t err_cap)
{
    a20_authd_request_t req;
    if (fill_identity(&req, "root", err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    if (!passwords_fit(NULL, new_password, err, err_cap))
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_ENROLL;
    if (new_password)
        snprintf(req.new_password, sizeof(req.new_password), "%s",
                 new_password);
    int rc = authd_call(&req, NULL, err, err_cap);
    wipe(&req, sizeof(req));
    return rc;
}

static int account_query(unsigned op, const char *user, const char *password,
                         a20_account_t *acct, a20_session_policy_t *policy,
                         char *err, size_t err_cap)
{
    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0 ||
        !passwords_fit(password, NULL, err, err_cap))
        return A20_AUTH_E_ERROR;
    req.op = op;
    if (password)
        memcpy(req.password, password, strlen(password) + 1);

    a20_authd_response_t resp;
    int rc = authd_call(&req, &resp, err, err_cap);
    wipe(&req, sizeof(req));
    if (rc != A20_AUTH_OK && !(op == A20_AUTHD_OP_VERIFY && rc == A20_AUTH_E_NEED_CHANGE))
        return rc;
    if (strnlen(resp.name, sizeof(resp.name)) >= sizeof(acct->name) ||
        strcmp(resp.name, user) != 0 ||
        !memchr(resp.gecos, 0, sizeof(resp.gecos)) ||
        !memchr(resp.shell, 0, sizeof(resp.shell)) ||
        !memchr(resp.home, 0, sizeof(resp.home)) ||
        resp.session_landlock_rule_count > A20_SESSION_LANDLOCK_MAX_RULES) {
        copy_err(err, err_cap, "invalid authentication response");
        return A20_AUTH_E_ERROR;
    }
    if (acct) {
        memset(acct, 0, sizeof(*acct));
        memcpy(acct->name, resp.name, strlen(resp.name) + 1);
        acct->uid = (uid_t)resp.uid;
        acct->gid = (gid_t)resp.gid;
        snprintf(acct->gecos, sizeof(acct->gecos), "%s", resp.gecos);
        snprintf(acct->home, sizeof(acct->home), "%s", resp.home);
        snprintf(acct->shell, sizeof(acct->shell), "%s", resp.shell);
        acct->has_shadow = resp.has_shadow;
        acct->has_password = resp.has_password;
        acct->locked = resp.locked;
        acct->last_change = (long)resp.last_change;
        acct->min_days = (long)resp.min_days;
        acct->max_days = (long)resp.max_days;
        acct->warn_days = (long)resp.warn_days;
        acct->inactive_days = (long)resp.inactive_days;
        acct->expire_days = (long)resp.expire_days;
    }
    if (policy) {
        memset(policy, 0, sizeof(*policy));
        policy->cap_bounding = resp.session_cap_bounding;
        policy->cap_bounding_set = resp.session_cap_bounding_set;
        policy->rlimit_mask = resp.session_rlimit_mask;
        for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
            policy->rlimit_soft[i] = resp.session_rlimit_soft[i];
            policy->rlimit_hard[i] = resp.session_rlimit_hard[i];
        }
        policy->landlock_handled = resp.session_landlock_handled;
        policy->landlock_rule_count = resp.session_landlock_rule_count;
        for (uint32_t i = 0; i < policy->landlock_rule_count; i++)
            policy->landlock_rules[i] = resp.session_landlock_rules[i];
        policy->mls_ceiling = resp.session_mls_ceiling;
        policy->mls_ceiling_set = resp.session_mls_ceiling_set;
    }
    return rc;
}

int a20_authd_lookup(const char *user, a20_account_t *out,
                     char *err, size_t err_cap)
{
    if (!out)
        return A20_AUTH_E_ERROR;
    memset(out, 0, sizeof(*out));
    return account_query(A20_AUTHD_OP_LOOKUP, user, NULL, out, NULL, err, err_cap);
}

int a20_authd_verify(const char *user, const char *password,
                     char *err, size_t err_cap)
{
    return account_query(A20_AUTHD_OP_VERIFY, user, password, NULL, NULL, err, err_cap);
}

int a20_authd_session_policy(const char *user, a20_session_policy_t *out,
                             char *err, size_t err_cap)
{
    if (!out)
        return A20_AUTH_E_ERROR;
    memset(out, 0, sizeof(*out));
    return account_query(A20_AUTHD_OP_SESSION_POLICY, user, NULL, NULL, out, err, err_cap);
}

int a20_authd_login_session(const char *user, const char *password,
                            a20_account_t *acct, a20_session_policy_t *policy,
                            char *err, size_t err_cap)
{
    return account_query(password ? A20_AUTHD_OP_VERIFY : A20_AUTHD_OP_SESSION_POLICY,
                         user, password, acct, policy, err, err_cap);
}
