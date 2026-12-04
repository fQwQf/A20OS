/*
 * a20-su — switch user through the privileged Native session broker.
 *
 * This binary is NOT setuid.  It prompts for the target password when needed,
 * sends a bounded request plus its stdin/stdout/stderr (SCM_RIGHTS) to
 * /run/a20-session.sock, and waits for the broker to report the session exit
 * status.  The broker authenticates via a20-authd, then uses Native
 * sys_a20_task_spawn v3 to create a task already dropped to the target
 * uid/gid; no credential transition happens in this process.
 *
 * Running it with a leftover setuid bit is refused: an old 04755 installation
 * must not regain the privilege this design removed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/auth_cli.h"
#include "a20auth/session_protocol.h"

#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_ATTEMPTS 3
#define FAIL_DELAY_SECS 2

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-l|-] [-c command] [-s shell] [--stdin] [user]\n",
            argv0);
}

static void delay_failure(void)
{
    struct timespec ts = { .tv_sec = FAIL_DELAY_SECS, .tv_nsec = 0 };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        ;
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

static int session_call(const a20_session_request_t *req,
                        a20_session_response_t *resp, char *err,
                        size_t err_cap)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, err_cap, "cannot create session socket");
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s",
             A20_SESSION_SOCKET);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        snprintf(err, err_cap, "session broker is not running");
        close(fd);
        return -1;
    }

    if (!a20_peer_is_root(fd)) {
        snprintf(err, err_cap, "untrusted session socket");
        close(fd);
        return -1;
    }

    struct iovec iov = {
        .iov_base = (void *)req,
        .iov_len = sizeof(*req),
    };
    char cbuf[CMSG_SPACE(3 * sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(3 * sizeof(int));
    int fds[3] = { STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO };
    memcpy(CMSG_DATA(cmsg), fds, sizeof(fds));

    if (sendmsg(fd, &msg, 0) != (ssize_t)sizeof(*req)) {
        snprintf(err, err_cap, "cannot send session request");
        close(fd);
        return -1;
    }

    memset(resp, 0, sizeof(*resp));
    if (recv_all(fd, resp, sizeof(*resp)) < 0) {
        snprintf(err, err_cap, "session broker did not answer");
        close(fd);
        return -1;
    }
    close(fd);
    if (resp->magic != A20_SESSION_MAGIC ||
        resp->version != A20_SESSION_VERSION) {
        snprintf(err, err_cap, "session protocol mismatch");
        return -1;
    }
    if (resp->status != A20_SESSION_OK)
        snprintf(err, err_cap, "%s", resp->message);
    return resp->status;
}

static int fill_request(a20_session_request_t *req, const char *user,
                        const char *password, const char *command,
                        const char *shell, int login)
{
    memset(req, 0, sizeof(*req));
    req->magic = A20_SESSION_MAGIC;
    req->version = A20_SESSION_VERSION;
    req->flags = login ? A20_SESSION_F_LOGIN : 0;
    if (!user || !a20_auth_valid_name(user) ||
        strlen(user) >= sizeof(req->user))
        return -1;
    snprintf(req->user, sizeof(req->user), "%s", user);
    if (password) {
        if (strlen(password) >= sizeof(req->password))
            return -1;
        snprintf(req->password, sizeof(req->password), "%s", password);
    }
    if ((command && strlen(command) >= sizeof(req->command)) ||
        (shell && (shell[0] != '/' || strlen(shell) >= sizeof(req->shell))))
        return -1;
    if (command)
        snprintf(req->command, sizeof(req->command), "%s", command);
    if (shell)
        snprintf(req->shell, sizeof(req->shell), "%s", shell);
    return 0;
}

int main(int argc, char **argv)
{
    int login_mode = 0;
    int use_stdin = 0;
    const char *command = NULL;
    const char *shell_override = NULL;
    const char *target_name = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(a, "-l") == 0 || strcmp(a, "-") == 0 ||
                   strcmp(a, "--login") == 0) {
            login_mode = 1;
        } else if (strcmp(a, "-c") == 0) {
            if (++i >= argc) {
                usage(argv[0]);
                return 2;
            }
            command = argv[i];
        } else if (strcmp(a, "-s") == 0) {
            if (++i >= argc) {
                usage(argv[0]);
                return 2;
            }
            shell_override = argv[i];
        } else if (strcmp(a, "--stdin") == 0) {
            use_stdin = 1;
        } else if (a[0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (!target_name) {
            target_name = a;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    /* The privilege this tool used to carry must not linger from an old
     * installation: a setuid a20-su can only be an image mistake. */
    if (geteuid() != getuid()) {
        fprintf(stderr, "a20-su: refusing to run with setuid privilege\n");
        return 1;
    }

    if (!target_name)
        target_name = "root";
    if (!a20_auth_valid_name(target_name)) {
        fprintf(stderr, "a20-su: unknown account\n");
        return 1;
    }
    if (shell_override && shell_override[0] != '/') {
        fprintf(stderr, "a20-su: -s requires an absolute shell path\n");
        return 1;
    }
    if (command && strlen(command) >= A20_SESSION_CMD_LEN) {
        fprintf(stderr, "a20-su: command too long\n");
        return 1;
    }
    if (shell_override && strlen(shell_override) >= A20_SESSION_SHELL_LEN) {
        fprintf(stderr, "a20-su: shell path too long\n");
        return 1;
    }

    int ttyfd = use_stdin ? STDIN_FILENO : a20_open_console();
    if (ttyfd < 0) {
        fprintf(stderr, "a20-su: no terminal: %s\n", strerror(-ttyfd));
        return 1;
    }
    if (!use_stdin && !a20_fd_is_console(ttyfd)) {
        fprintf(stderr, "a20-su: refusing a non-terminal password prompt\n");
        return 1;
    }

    /* Root and switching to the caller's own account do not need a password;
     * the broker independently confirms the peer euid before honoring that. */
    int need_password = 1;
    uid_t caller_uid = getuid();
    if (caller_uid == 0) {
        need_password = 0;
    } else {
        struct passwd *pw = getpwuid(caller_uid);
        if (pw && strcmp(pw->pw_name, target_name) == 0)
            need_password = 0;
    }

    for (int attempt = 0; attempt < MAX_ATTEMPTS; attempt++) {
        char password[A20_SESSION_PASS_LEN];
        password[0] = '\0';
        if (need_password) {
            int n;
            if (use_stdin) {
                n = a20_read_line_fd(STDIN_FILENO, "", 0, password,
                                     sizeof(password));
            } else {
                n = a20_read_line_fd(ttyfd, "Password: ", 0, password,
                                     sizeof(password));
            }
            if (n < 0) {
                explicit_bzero(password, sizeof(password));
                fprintf(stderr, "Authentication failed\n");
                return 1;
            }
        }

        a20_session_request_t req;
        if (fill_request(&req, target_name, password, command,
                         shell_override, login_mode) < 0) {
            explicit_bzero(&req, sizeof(req));
            explicit_bzero(password, sizeof(password));
            fprintf(stderr, "a20-su: invalid request\n");
            return 1;
        }
        explicit_bzero(password, sizeof(password));

        a20_session_response_t resp;
        char err[160] = "";
        int rc = session_call(&req, &resp, err, sizeof(err));
        explicit_bzero(&req, sizeof(req));
        if (rc == A20_SESSION_OK) {
            int code = resp.exit_code;
            memset(&resp, 0, sizeof(resp));
            return code;
        }
        if (rc == A20_SESSION_E_AUTH && need_password &&
            attempt + 1 < MAX_ATTEMPTS) {
            fprintf(stderr, "Authentication failed\n");
            delay_failure();
            continue;
        }
        fprintf(stderr, "a20-su: %s\n", err[0] ? err : "session failed");
        memset(&resp, 0, sizeof(resp));
        return 1;
    }
    fprintf(stderr, "a20-su: authentication attempts exhausted\n");
    return 1;
}
