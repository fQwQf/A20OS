/*
 * a20-authd — privilege-separated local authentication service.
 *
 * The account tools keep the interactive prompts and the session transition;
 * this daemon owns the two assets that should not live in every setuid
 * binary: the shadow database and the rate-limit state.  A client is
 * identified by the kernel's SO_PEERCRED snapshot on its AF_UNIX connection,
 * so a request cannot claim another effective uid.
 *
 * The loop multiplexes every accepted connection instead of blocking in
 * read() on one client.  An idle or partial request therefore cannot stall
 * authentication for the whole machine; each connection has a short request
 * deadline and each effective uid may hold only a small number of slots.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"
#include "a20auth/authd_protocol.h"
#include "a20auth/authd_server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define A20_AUTHD_E_PERM (-7)

/* Bounds on the multiplexed accept loop.  Root tools (login/su) get more
 * slots than an ordinary user; the global cap keeps an unrelated uid flood
 * from exhausting the daemon's memory and poll set. */
#define A20_AUTHD_MAX_CONNS 32
#define A20_AUTHD_MAX_PER_UID 2
#define A20_AUTHD_MAX_ROOT 8
#define A20_AUTHD_REQUEST_TIMEOUT 5

struct authd_conn {
    int    fd;
    uid_t  euid;
    time_t deadline;
    uint32_t got;
    unsigned char buf[sizeof(a20_authd_request_t)];
};

static struct authd_conn g_conns[A20_AUTHD_MAX_CONNS];

static void copy_msg(char *dst, size_t cap, const char *src)
{
    if (cap == 0)
        return;
    snprintf(dst, cap, "%s", src ? src : "");
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
    __asm__ volatile("" ::: "memory");
}

static int write_all(int fd, const void *buf, size_t len)
{
    const unsigned char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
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

static int peer_euid(int fd, uid_t *euid_out)
{
    struct ucred uc;
    socklen_t len = sizeof(uc);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &len) < 0)
        return -1;
    if (len != sizeof(uc) || uc.pid <= 0 || uc.uid == (uid_t)-1)
        return -1;
    *euid_out = uc.uid;
    return 0;
}

static void conn_drop(int slot)
{
    struct authd_conn *c = &g_conns[slot];
    if (c->fd >= 0)
        close(c->fd);
    wipe(c, sizeof(*c));
    c->fd = -1;
}

static int conn_add(int fd, uid_t euid)
{
    int free_slot = -1;
    unsigned used = 0, same_uid = 0;
    for (unsigned i = 0; i < A20_AUTHD_MAX_CONNS; i++) {
        if (g_conns[i].fd < 0) {
            if (free_slot < 0)
                free_slot = (int)i;
            continue;
        }
        used++;
        if (g_conns[i].euid == euid)
            same_uid++;
    }
    unsigned uid_cap = euid == 0 ? A20_AUTHD_MAX_ROOT : A20_AUTHD_MAX_PER_UID;
    /* Reserve the last A20_AUTHD_MAX_ROOT slots for admin tools so a local
     * non-root connection flood cannot make setuid login/su unreachable. */
    unsigned global_cap = euid == 0 ? A20_AUTHD_MAX_CONNS
                                    : A20_AUTHD_MAX_CONNS - A20_AUTHD_MAX_ROOT;
    if (free_slot < 0 || used >= global_cap || same_uid >= uid_cap)
        return -1;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    struct authd_conn *c = &g_conns[free_slot];
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->euid = euid;
    c->deadline = now.tv_sec + A20_AUTHD_REQUEST_TIMEOUT;
    return 0;
}

static void account_response(const a20_account_t *acct, a20_authd_response_t *resp)
{
    resp->uid = (int32_t)acct->uid;
    resp->gid = (int32_t)acct->gid;
    resp->locked = acct->locked;
    resp->has_shadow = acct->has_shadow;
    resp->has_password = acct->has_password;
    resp->last_change = (int64_t)acct->last_change;
    resp->min_days = (int64_t)acct->min_days;
    resp->max_days = (int64_t)acct->max_days;
    resp->warn_days = (int64_t)acct->warn_days;
    resp->inactive_days = (int64_t)acct->inactive_days;
    resp->expire_days = (int64_t)acct->expire_days;
    copy_msg(resp->name, sizeof(resp->name), acct->name);
    copy_msg(resp->gecos, sizeof(resp->gecos), acct->gecos);
    copy_msg(resp->home, sizeof(resp->home), acct->home);
    copy_msg(resp->shell, sizeof(resp->shell), acct->shell);
}

static void policy_response(const a20_auth_policy_t *policy, const a20_account_t *acct,
                            a20_authd_response_t *resp)
{
    a20_session_policy_t compiled;
    a20_auth_session_policy_compile(policy, acct, &compiled);

    resp->session_cap_bounding = compiled.cap_bounding;
    resp->session_cap_bounding_set = compiled.cap_bounding_set;
    resp->session_rlimit_mask = compiled.rlimit_mask;
    for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
        resp->session_rlimit_soft[i] = compiled.rlimit_soft[i];
        resp->session_rlimit_hard[i] = compiled.rlimit_hard[i];
    }
    resp->session_landlock_handled = compiled.landlock_handled;
    resp->session_landlock_rule_count = compiled.landlock_rule_count;
    for (uint32_t i = 0; i < compiled.landlock_rule_count &&
                         i < A20_SESSION_LANDLOCK_MAX_RULES;
         i++)
        resp->session_landlock_rules[i] = compiled.landlock_rules[i];
    resp->session_mls_ceiling = compiled.mls_ceiling;
    resp->session_mls_ceiling_set = compiled.mls_ceiling_set;
}

/* The peer check, password check and response all use this same account. */
static int verify_request(const a20_authd_request_t *req, uid_t caller_euid,
                          a20_authd_response_t *resp)
{
    a20_account_t acct;
    int rc = a20_auth_lookup("", req->user, &acct);
    if (rc != A20_AUTH_OK) {
        if (req->op == A20_AUTHD_OP_VERIFY) {
            (void)a20_auth_check_password(NULL, req->password, NULL);
            return A20_AUTH_E_DENIED;
        }
        return caller_euid == 0 ? rc : A20_AUTH_E_DENIED;
    }
    if (caller_euid != 0 && caller_euid != acct.uid) {
        a20_auth_audit(req->user, "authd-denied", "foreign euid");
        return A20_AUTH_E_DENIED;
    }
    if (req->op == A20_AUTHD_OP_LOOKUP) {
        account_response(&acct, resp);
        return A20_AUTH_OK;
    }

    a20_auth_policy_t policy;
    if (a20_auth_policy_load("", &policy) < 0)
        return A20_AUTH_E_ERROR;
    if (req->op == A20_AUTHD_OP_VERIFY) {
        rc = a20_auth_rate_limit("", req->user, &policy, NULL);
        if (rc != A20_AUTH_OK)
            return rc;
        rc = a20_auth_check_password(&acct, req->password, &policy);
        if (rc != A20_AUTH_OK && rc != A20_AUTH_E_NEED_CHANGE) {
            if (a20_auth_record_failure("", req->user, &policy, NULL) != A20_AUTH_OK)
                return A20_AUTH_E_ERROR;
            return rc == A20_AUTH_E_LOCKED ? A20_AUTH_E_DENIED : rc;
        }
        a20_auth_record_success("", req->user);
        a20_auth_audit(req->user, "authd-verify-ok", "password");
    } else if (req->flags & A20_AUTHD_SESSION_REQUIRE_ACTIVE) {
        rc = a20_auth_account_status(&acct);
        if (rc != A20_AUTH_OK)
            return rc;
    }
    account_response(&acct, resp);
    policy_response(&policy, &acct, resp);
    return rc;
}

static int change_request(const a20_authd_request_t *req, uid_t caller_euid)
{
    a20_account_t acct;
    int rc = a20_auth_lookup("", req->user, &acct);
    if (rc != A20_AUTH_OK)
        return A20_AUTH_E_NO_ACCOUNT;
    int privileged = caller_euid == 0 && !(req->flags & A20_AUTHD_CHANGE_VERIFY_OLD);
    if (caller_euid != 0 && caller_euid != acct.uid) {
        a20_auth_audit(req->user, "authd-change-denied", "foreign euid");
        return A20_AUTHD_E_PERM;
    }

    a20_auth_policy_t policy;
    if (a20_auth_policy_load("", &policy) < 0)
        return A20_AUTH_E_ERROR;
    if (!privileged) {
        unsigned retry = 0;
        rc = a20_auth_rate_limit("", req->user, &policy, &retry);
        if (rc != A20_AUTH_OK)
            return rc;
    }

    char err[160];
    rc = a20_auth_change_password("", req->user, req->password,
                                  req->new_password, privileged, err,
                                  sizeof(err));
    if (rc == A20_AUTH_OK) {
        a20_auth_audit(req->user, "authd-password-changed",
                       privileged ? "administrator" : "owner");
    } else if (!privileged && rc == A20_AUTH_E_DENIED) {
        if (a20_auth_record_failure("", req->user, &policy, NULL) != A20_AUTH_OK)
            return A20_AUTH_E_ERROR;
    }
    return rc;
}

static int lock_request(const a20_authd_request_t *req, uid_t caller_euid)
{
    if (caller_euid != 0)
        return A20_AUTHD_E_PERM;
    char err[160];
    int rc = a20_auth_lock("", req->user, req->flags != 0, err, sizeof(err));
    if (rc == A20_AUTH_OK)
        a20_auth_audit(req->user,
                       req->flags ? "authd-account-locked"
                                  : "authd-account-unlocked",
                       "administrator");
    return rc;
}

static int enroll_request(const a20_authd_request_t *req, uid_t caller_euid)
{
    if (caller_euid != 0)
        return A20_AUTHD_E_PERM;
    if (strcmp(req->user, "root") != 0)
        return A20_AUTHD_E_PERM;
    struct stat st;
    if (lstat("/etc/a20/firstboot", &st) < 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != 0 || (st.st_mode & 0022))
        return A20_AUTH_E_ERROR;
    a20_account_t acct;
    if (a20_auth_lookup("", "root", &acct) != A20_AUTH_OK ||
        acct.uid != 0 || !acct.has_shadow ||
        (acct.hash[0] && strcmp(acct.hash, "!") != 0))
        return A20_AUTH_E_DENIED;
    char err[160];
    int rc = a20_auth_change_password("", "root", NULL, req->new_password, 1,
                                      err, sizeof(err));
    if (rc == A20_AUTH_OK) {
        if (unlink("/etc/a20/firstboot") < 0)
            a20_auth_audit("root", "authd-firstboot", "cannot remove enrollment marker");
        a20_auth_audit("root", "authd-firstboot", "root password enrolled");
    }
    return rc;
}

static void handle_request(a20_authd_request_t *req, uid_t euid,
                           a20_authd_response_t *resp)
{
    memset(resp, 0, sizeof(*resp));
    if (req->magic != A20_AUTHD_MAGIC || req->version != A20_AUTHD_VERSION) {
        resp->status = A20_AUTH_E_ERROR;
        copy_msg(resp->message, sizeof(resp->message), "protocol mismatch");
    } else if (req->user[sizeof(req->user) - 1] != 0 ||
               !a20_auth_valid_name(req->user)) {
        resp->status = A20_AUTH_E_ERROR;
        copy_msg(resp->message, sizeof(resp->message), "invalid account name");
    } else if (req->password[sizeof(req->password) - 1] ||
               req->new_password[sizeof(req->new_password) - 1]) {
        resp->status = A20_AUTH_E_ERROR;
        copy_msg(resp->message, sizeof(resp->message), "unterminated password");
    } else {
        int db_fd = a20_auth_db_lock("");
        if (db_fd < 0) {
            resp->status = A20_AUTH_E_ERROR;
        } else {
            switch (req->op) {
            case A20_AUTHD_OP_VERIFY:
            case A20_AUTHD_OP_LOOKUP:
            case A20_AUTHD_OP_SESSION_POLICY:
                resp->status = verify_request(req, euid, resp);
                break;
            case A20_AUTHD_OP_CHANGE:
                resp->status = change_request(req, euid);
                break;
            case A20_AUTHD_OP_LOCK:
                resp->status = lock_request(req, euid);
                break;
            case A20_AUTHD_OP_ENROLL:
                resp->status = enroll_request(req, euid);
                break;
            default:
                resp->status = A20_AUTH_E_ERROR;
                copy_msg(resp->message, sizeof(resp->message),
                         "unknown operation");
                break;
            }
            close(db_fd);
        }
    }
    if (resp->status != A20_AUTH_OK && resp->message[0] == 0)
        copy_msg(resp->message, sizeof(resp->message),
                 a20_auth_strerror(resp->status));
    resp->magic = A20_AUTHD_MAGIC;
    resp->version = A20_AUTHD_VERSION;
}

static void conn_process(int slot)
{
    struct authd_conn *c = &g_conns[slot];
    a20_authd_request_t req;
    a20_authd_response_t resp;
    memcpy(&req, c->buf, sizeof(req));
    handle_request(&req, c->euid, &resp);
    (void)write_all(c->fd, &resp, sizeof(resp));
    wipe(&req, sizeof(req));
    wipe(&resp, sizeof(resp));
    conn_drop(slot);
}

int a20_authd_server_main(void)
{
    if (geteuid() != 0) {
        fprintf(stderr, "a20-authd: must run as root to read /etc/shadow\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    umask(077);
    if (mkdir("/run/a20-auth", 0700) < 0 && errno != EEXIST) {
        fprintf(stderr, "a20-authd: cannot create /run/a20-auth: %s\n",
                strerror(errno));
        return 1;
    }
    struct stat st;
    if (lstat("/run/a20-auth", &st) < 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != 0 || (st.st_mode & 0077)) {
        fprintf(stderr, "a20-authd: unsafe authentication state directory\n");
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "a20-authd: socket: %s\n", strerror(errno));
        return 1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", A20_AUTHD_SOCKET);
    (void)unlink(A20_AUTHD_READY);
    (void)unlink(A20_AUTHD_SOCKET);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "a20-authd: bind %s: %s\n", A20_AUTHD_SOCKET,
                strerror(errno));
        close(fd);
        return 1;
    }
    /* Any local process may connect; authority is decided per request from
     * the kernel-attested peer credential, never from the path or payload. */
    if (chmod(A20_AUTHD_SOCKET, 0666) < 0) {
        close(fd);
        return 1;
    }
    if (listen(fd, 32) < 0) {
        fprintf(stderr, "a20-authd: listen: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    for (unsigned i = 0; i < A20_AUTHD_MAX_CONNS; i++)
        g_conns[i].fd = -1;
    /* Publish readiness only after listen() so a client cannot observe the
     * socket path in the window between bind() and the first accept(). */
    int ready = open(A20_AUTHD_READY, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                     0644);
    if (ready >= 0)
        close(ready);
    else
        fprintf(stderr, "a20-authd: warning: cannot create %s: %s\n",
                A20_AUTHD_READY, strerror(errno));
    fprintf(stderr, "a20-authd: listening on %s\n", A20_AUTHD_SOCKET);

    for (;;) {
        struct pollfd pfd[A20_AUTHD_MAX_CONNS + 1];
        int slot[A20_AUTHD_MAX_CONNS + 1];
        nfds_t n = 0;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
            break;
        for (unsigned i = 0; i < A20_AUTHD_MAX_CONNS; i++) {
            if (g_conns[i].fd >= 0 && now.tv_sec >= g_conns[i].deadline)
                conn_drop((int)i);
        }
        pfd[n].fd = fd;
        pfd[n].events = POLLIN;
        pfd[n].revents = 0;
        slot[n] = -1;
        n++;
        for (unsigned i = 0; i < A20_AUTHD_MAX_CONNS; i++) {
            if (g_conns[i].fd < 0)
                continue;
            pfd[n].fd = g_conns[i].fd;
            pfd[n].events = POLLIN;
            pfd[n].revents = 0;
            slot[n] = (int)i;
            n++;
        }

        int pr = poll(pfd, n, 1000);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "a20-authd: poll: %s\n", strerror(errno));
            break;
        }
        for (nfds_t k = 0; k < n && pr > 0; k++) {
            if (pfd[k].revents == 0)
                continue;
            pr--;
            if (slot[k] < 0) {
                int client = accept(fd, NULL, NULL);
                if (client < 0)
                    continue;
                (void)fcntl(client, F_SETFD, FD_CLOEXEC);
                struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
                (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv,
                                 sizeof(tv));
                uid_t euid;
                if (peer_euid(client, &euid) < 0 ||
                    conn_add(client, euid) < 0)
                    close(client);
                continue;
            }
            int i = slot[k];
            struct authd_conn *c = &g_conns[i];
            if (pfd[k].revents & POLLIN) {
                ssize_t r = read(c->fd, c->buf + c->got,
                                 sizeof(c->buf) - c->got);
                if (r > 0) {
                    c->got += (uint32_t)r;
                    if (c->got == sizeof(c->buf))
                        conn_process(i);
                } else if (r == 0) {
                    conn_drop(i);
                } else if (errno != EINTR && errno != EAGAIN &&
                           errno != EWOULDBLOCK) {
                    conn_drop(i);
                }
            } else if (pfd[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                conn_drop(i);
            }
        }
    }
    close(fd);
    return 1;
}
