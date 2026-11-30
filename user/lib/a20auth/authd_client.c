/*
 * Client side of the a20-authd protocol.  See authd_protocol.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/authd_client.h"
#include "a20auth/authd_protocol.h"
#include "a20auth/auth.h"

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
        ssize_t n = send(fd, p, len, 0);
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

int a20_authd_verify(const char *user, const char *password,
                     char *err, size_t err_cap)
{
    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_VERIFY;
    if (password)
        snprintf(req.password, sizeof(req.password), "%s", password);
    int rc = authd_call(&req, NULL, err, err_cap);
    wipe(&req, sizeof(req));
    return rc;
}

int a20_authd_change(const char *user, const char *old_password,
                     const char *new_password, char *err, size_t err_cap)
{
    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_CHANGE;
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
    req.op = A20_AUTHD_OP_ENROLL;
    if (new_password)
        snprintf(req.new_password, sizeof(req.new_password), "%s",
                 new_password);
    int rc = authd_call(&req, NULL, err, err_cap);
    wipe(&req, sizeof(req));
    return rc;
}

int a20_authd_lookup(const char *user, a20_account_t *out,
                     char *err, size_t err_cap)
{
    if (!out)
        return A20_AUTH_E_ERROR;
    memset(out, 0, sizeof(*out));

    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_LOOKUP;

    a20_authd_response_t resp;
    memset(&resp, 0, sizeof(resp));
    int rc = authd_call(&req, &resp, err, err_cap);
    if (rc == A20_AUTH_OK) {
        /* The daemon wrote bounded strings, but never trust a wire field to
         * be terminated before handing it to snprintf. */
        resp.name[sizeof(resp.name) - 1] = '\0';
        resp.gecos[sizeof(resp.gecos) - 1] = '\0';
        resp.home[sizeof(resp.home) - 1] = '\0';
        resp.shell[sizeof(resp.shell) - 1] = '\0';

        snprintf(out->name, sizeof(out->name), "%s", resp.name);
        out->uid = (uid_t)resp.uid;
        out->gid = (gid_t)resp.gid;
        snprintf(out->gecos, sizeof(out->gecos), "%s", resp.gecos);
        snprintf(out->home, sizeof(out->home), "%s", resp.home);
        snprintf(out->shell, sizeof(out->shell), "%s", resp.shell);
        out->has_shadow = resp.has_shadow;
        out->has_password = resp.has_password;
        out->locked = resp.locked;
        out->last_change = (long)resp.last_change;
        out->min_days = (long)resp.min_days;
        out->max_days = (long)resp.max_days;
        out->warn_days = (long)resp.warn_days;
        out->inactive_days = (long)resp.inactive_days;
        out->expire_days = (long)resp.expire_days;
        /* No verifier crosses the daemon boundary. */
        out->hash[0] = '\0';
    }
    wipe(&req, sizeof(req));
    wipe(&resp, sizeof(resp));
    return rc;
}

int a20_authd_session_policy(const char *user, a20_session_policy_t *out,
                             char *err, size_t err_cap)
{
    if (!out)
        return A20_AUTH_E_ERROR;
    memset(out, 0, sizeof(*out));

    a20_authd_request_t req;
    if (fill_identity(&req, user, err, err_cap) < 0)
        return A20_AUTH_E_ERROR;
    req.op = A20_AUTHD_OP_SESSION_POLICY;

    a20_authd_response_t resp;
    memset(&resp, 0, sizeof(resp));
    int rc = authd_call(&req, &resp, err, err_cap);
    if (rc == A20_AUTH_OK) {
        out->cap_bounding = resp.session_cap_bounding;
        out->cap_bounding_set = resp.session_cap_bounding_set;
        out->rlimit_mask = resp.session_rlimit_mask;
        for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
            out->rlimit_soft[i] = resp.session_rlimit_soft[i];
            out->rlimit_hard[i] = resp.session_rlimit_hard[i];
        }
        out->landlock_handled = resp.session_landlock_handled;
        out->landlock_rule_count = resp.session_landlock_rule_count;
        if (out->landlock_rule_count > A20_SESSION_LANDLOCK_MAX_RULES)
            out->landlock_rule_count = A20_SESSION_LANDLOCK_MAX_RULES;
        for (uint32_t i = 0; i < out->landlock_rule_count; i++)
            out->landlock_rules[i] = resp.session_landlock_rules[i];
        out->mls_ceiling = resp.session_mls_ceiling;
        out->mls_ceiling_set = resp.session_mls_ceiling_set;
    }
    wipe(&req, sizeof(req));
    wipe(&resp, sizeof(resp));
    return rc;
}
