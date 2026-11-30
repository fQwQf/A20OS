/*
 * a20-authd peer-authorization regression probe.
 *
 * Run as root after the daemon is listening.  The three cases pin the
 * security boundary that finding 1/2 exercised:
 *
 *   - real uid 0, effective uid 1234: must NOT be treated as root merely
 *     because it kept uid 0 saved (the kernel reports euid, and VERIFY for a
 *     foreign account is refused);
 *   - real uid 1000, effective uid 0: must be allowed, which is the setuid
 *     login/su path;
 *   - real and effective uid 1000: must not be allowed to verify root, even
 *     with the correct password, because non-root VERIFY is self-only.
 *
 * The child exits with a code so the parent prints one deterministic line.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "a20auth/auth.h"
#include "a20auth/authd_protocol.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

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

static int authd_connect(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1000;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", A20_AUTHD_SOCKET);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1001;
    }
    return fd;
}

static int authd_verify(const char *user, const char *password)
{
    int fd = authd_connect();
    if (fd < 0)
        return fd;

    a20_authd_request_t req;
    memset(&req, 0, sizeof(req));
    req.magic = A20_AUTHD_MAGIC;
    req.version = A20_AUTHD_VERSION;
    req.op = A20_AUTHD_OP_VERIFY;
    snprintf(req.user, sizeof(req.user), "%s", user);
    snprintf(req.password, sizeof(req.password), "%s", password);

    a20_authd_response_t resp;
    memset(&resp, 0, sizeof(resp));
    if (send_all(fd, &req, sizeof(req)) < 0 ||
        recv_all(fd, &resp, sizeof(resp)) < 0) {
        close(fd);
        return -1002;
    }
    close(fd);
    if (resp.magic != A20_AUTHD_MAGIC || resp.version != A20_AUTHD_VERSION)
        return -1003;
    return resp.status;
}

static void child_case(uid_t rgid, uid_t egid, uid_t sgid, uid_t ruid,
                       uid_t euid, uid_t suid, const char *password,
                       int expected, int code)
{
    if (setresgid(rgid, egid, sgid) != 0 ||
        setresuid(ruid, euid, suid) != 0)
        _exit(code);
    int rc = authd_verify("root", password);
    _exit(rc == expected ? 0 : code);
}

static int run_case(const char *label, uid_t rgid, uid_t egid, uid_t sgid,
                    uid_t ruid, uid_t euid, uid_t suid,
                    const char *password, int expected)
{
    pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (pid == 0)
        child_case(rgid, egid, sgid, ruid, euid, suid, password, expected, 10);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        return 1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "AUTHD_CRED_PROBE: %s failed status=%d\n", label,
                status);
        return 1;
    }
    printf("AUTHD_CRED_PROBE: %s ok\n", label);
    return 0;
}

static int idle_connections_test(const char *password)
{
    /* Two clients that connect and never send a byte must not stop an
     * unrelated setuid-root verification.  The old blocking accept/read
     * loop is parked in the first such connection and fails this test. */
    int idle1 = authd_connect();
    int idle2 = authd_connect();
    if (idle1 < 0 || idle2 < 0) {
        if (idle1 >= 0)
            close(idle1);
        if (idle2 >= 0)
            close(idle2);
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (setresgid(1000, 0, 0) != 0 || setresuid(1000, 0, 0) != 0)
            _exit(1);
        _exit(authd_verify("root", password) == A20_AUTH_OK ? 0 : 2);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid)
        status = -1;
    close(idle1);
    close(idle2);
    if (status < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "AUTHD_CRED_PROBE: idle-loop status=%d\n", status);
        return 1;
    }
    puts("AUTHD_CRED_PROBE: idle-loop ok");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <root-password>\n", argv[0]);
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "AUTHD_CRED_PROBE: must start as root\n");
        return 77;
    }

    /* Real id 0 kept saved, effective id unprivileged: foreign VERIFY. */
    if (run_case("foreign-euid", 0, 1234, 0, 0, 1234, 0, argv[1],
                 A20_AUTH_E_DENIED))
        return 4;
    /* Setuid-root tool: real id 1000, effective id 0. */
    if (run_case("setuid-tool", 1000, 0, 0, 1000, 0, 0, argv[1],
                 A20_AUTH_OK))
        return 5;
    /* Plain user: correct root password must still be refused for VERIFY. */
    if (run_case("self-only", 1000, 1000, 1000, 1000, 1000, 1000, argv[1],
                 A20_AUTH_E_DENIED))
        return 6;
    if (idle_connections_test(argv[1]))
        return 7;

    puts("AUTHD_CRED_PROBE: PASS");
    return 0;
}
