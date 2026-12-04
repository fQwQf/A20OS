/*
 * a20-session-worker — per-connection privileged side of the session broker.
 *
 * sessiond accepts an AF_UNIX connection and spawns this Native task with the
 * connection handle at A20_SESSION_CONN_SLOT.  The worker:
 *   - receives the request plus the caller's stdio handles (SCM_RIGHTS),
 *   - reads the kernel-attested peer euid,
 *   - queries the session policy and, for a switch to a different uid by a
 *     non-root peer, uses the identity and policy returned with VERIFY,
 *   - spawns /bin/a20-session-exec with sys_a20_task_spawn v6, already
 *     dropped to the target uid/gid and with an empty capability set,
 *   - waits for the session and returns its exit status.
 *
 * The session child itself is Native until session-exec switches to the Linux
 * ABI for the target shell, so the credential drop happens in the kernel
 * before any user code of the target identity runs.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#include "a20auth/session_protocol.h"
#include "a20auth/authd_protocol.h"

#define A20_SESSION_EXEC_PATH   "/bin/a20-session-exec"
#define A20_SESSION_EXEC_NATIVE A20_NATIVE_BIN("session-exec")
#define A20_SESSION_MAX_PATH    256

struct sockaddr_un_local {
    uint16_t sun_family;
    char     sun_path[108];
};

static uint32_t bounded_len(const char *s, uint32_t cap)
{
    uint32_t n = 0;
    if (!s)
        return 0;
    while (n < cap && s[n])
        n++;
    return n;
}

static int contains_str(const char *haystack, const char *needle)
{
    if (!haystack || !needle)
        return 0;
    for (const char *p = haystack; *p; p++) {
        const char *a = p;
        const char *b = needle;
        while (*a && *b && *a == *b) {
            a++;
            b++;
        }
        if (!*b)
            return 1;
    }
    return 0;
}

static void copy_str(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0;
    if (!dst || !cap)
        return;
    if (src) {
        while (src[i] && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int send_all(a20_handle_t sock, const void *buf, uint32_t len)
{
    a20_iovec_t iov = { .base = (uint64_t)(uintptr_t)buf, .len = len };
    a20_net_sendmsg_args_t args;
    a20_memset(&args, 0, sizeof(args));
    args.socket = sock;
    args.iov = (uint64_t)(uintptr_t)&iov;
    args.iov_count = 1;
    a20_status_t r = a20_net_send_message(&args);
    return (r >= 0 && args.out_sent == len) ? 0 : -1;
}

static int recv_all(a20_handle_t sock, void *buf, uint32_t len,
                    void *control, uint32_t control_len,
                    uint32_t *out_control_len, a20_status_t *out_status,
                    uint32_t *out_received)
{
    a20_iovec_t iov = { .base = (uint64_t)(uintptr_t)buf, .len = len };
    a20_net_recvmsg_args_t args;
    a20_memset(&args, 0, sizeof(args));
    args.socket = sock;
    args.iov = (uint64_t)(uintptr_t)&iov;
    args.iov_count = 1;
    args.flags = A20_NET_WAIT_ALL;
    args.control = (uint64_t)(uintptr_t)control;
    args.control_len = control_len;
    a20_status_t r = a20_net_receive_message(&args);
    if (out_control_len)
        *out_control_len = args.control_len;
    if (out_status)
        *out_status = r;
    if (out_received)
        *out_received = (uint32_t)args.out_received;
    return (r >= 0 && args.out_received == len) ? 0 : -1;
}

static void append_text(char *dst, uint32_t cap, const char *text)
{
    uint32_t used = 0;
    while (dst[used] && used + 1 < cap)
        used++;
    while (text && *text && used + 1 < cap)
        dst[used++] = *text++;
    dst[used] = '\0';
}

static void append_i64(char *dst, uint32_t cap, int64_t value)
{
    uint32_t used = 0;
    while (dst[used] && used + 1 < cap)
        used++;
    if (used + 1 >= cap)
        return;
    uint64_t v = value < 0 ? (uint64_t)(-value) : (uint64_t)value;
    char tmp[24];
    uint32_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v && n < sizeof(tmp));
    if (value < 0 && used + 1 < cap)
        dst[used++] = '-';
    while (n && used + 1 < cap)
        dst[used++] = tmp[--n];
    dst[used] = '\0';
}

static int authd_call(uint32_t op, uint32_t flags, const char *user, const char *password,
                      a20_authd_response_t *out)
{
    a20_handle_t sock = A20_HANDLE_NULL;
    /* The wrapper returns the new handle id; negative means failure. */
    if (a20_net_socket(1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, 0,
                       &sock) < 0)
        return -1;

    struct sockaddr_un_local addr;
    a20_memset(&addr, 0, sizeof(addr));
    addr.sun_family = 1;
    copy_str(addr.sun_path, sizeof(addr.sun_path), A20_AUTHD_SOCKET);
    if (a20_net_connect(sock, (const a20_net_addr_t *)(const void *)&addr,
                        sizeof(addr)) != A20_OK) {
        a20_hdl_close(sock);
        return -1;
    }

    a20_net_peer_creds_args_t peer = {0};
    if (a20_net_peer_creds(sock, &peer) != A20_OK || !peer.valid || peer.uid != 0) {
        a20_hdl_close(sock);
        return -1;
    }

    a20_authd_request_t req;
    a20_memset(&req, 0, sizeof(req));
    req.magic = A20_AUTHD_MAGIC;
    req.version = A20_AUTHD_VERSION;
    req.op = op;
    req.flags = flags;
    copy_str(req.user, sizeof(req.user), user);
    if (password)
        copy_str(req.password, sizeof(req.password), password);

    a20_memset(out, 0, sizeof(*out));
    int ok = send_all(sock, &req, sizeof(req)) == 0 &&
             recv_all(sock, out, sizeof(*out), 0, 0, 0, 0, 0) == 0;
    a20_memset(&req, 0, sizeof(req));
    a20_hdl_close(sock);
    if (!ok || out->magic != A20_AUTHD_MAGIC ||
        out->version != A20_AUTHD_VERSION)
        return -1;
    return out->status;
}

static void finish(a20_handle_t conn, int32_t status, int32_t exit_code,
                   const char *message)
{
    a20_session_response_t resp;
    a20_memset(&resp, 0, sizeof(resp));
    resp.magic = A20_SESSION_MAGIC;
    resp.version = A20_SESSION_VERSION;
    resp.status = status;
    resp.exit_code = exit_code;
    copy_str(resp.message, sizeof(resp.message), message ? message : "");
    (void)send_all(conn, &resp, sizeof(resp));
    a20_task_exit(0);
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    a20_handle_t conn = (a20_handle_t)A20_SESSION_CONN_SLOT;

    /* Bound the time an idle/partial request may occupy this worker. */
    a20_socket_config_t timeout_cfg;
    a20_memset(&timeout_cfg, 0, sizeof(timeout_cfg));
    timeout_cfg.fields = A20_SOCKET_RX_TIMEOUT;
    timeout_cfg.receive_timeout_ns = 5ull * 1000ull * 1000ull * 1000ull;
    if (a20_hdl_socket_config(conn, 1, &timeout_cfg) != A20_OK)
        finish(conn, A20_SESSION_E_INTERNAL, 0, "cannot set request timeout");

    a20_session_request_t req;
    a20_net_scm_rights_t scm;
    uint32_t scm_len = 0;
    a20_status_t recv_status = 0;
    uint32_t received = 0;
    a20_memset(&req, 0, sizeof(req));
    a20_memset(&scm, 0, sizeof(scm));
    if (recv_all(conn, &req, sizeof(req), &scm, sizeof(scm), &scm_len,
                 &recv_status, &received) < 0) {
        char msg[96] = "session recv err=";
        append_i64(msg, sizeof(msg), recv_status);
        append_text(msg, sizeof(msg), " got=");
        append_i64(msg, sizeof(msg), received);
        finish(conn, A20_SESSION_E_PROTO, 0, msg);
    }

    if (req.magic != A20_SESSION_MAGIC || req.version != A20_SESSION_VERSION)
        finish(conn, A20_SESSION_E_PROTO, 0, "session protocol mismatch");
    if (scm_len < sizeof(scm) || scm.magic != A20_NET_SCM_RIGHTS_MAGIC ||
        scm.count < 3)
        finish(conn, A20_SESSION_E_PROTO, 0, "stdio handles missing");
    if (bounded_len(req.user, sizeof(req.user)) >= sizeof(req.user) ||
        bounded_len(req.password, sizeof(req.password)) >= sizeof(req.password) ||
        bounded_len(req.command, sizeof(req.command)) >= sizeof(req.command) ||
        bounded_len(req.shell, sizeof(req.shell)) >= sizeof(req.shell))
        finish(conn, A20_SESSION_E_PROTO, 0, "unterminated request field");

    a20_net_peer_creds_args_t pc;
    a20_memset(&pc, 0, sizeof(pc));
    if (a20_net_peer_creds(conn, &pc) != A20_OK || !pc.valid)
        finish(conn, A20_SESSION_E_PERM, 0, "peer credentials unavailable");
    int caller_root = pc.uid == 0;

    a20_authd_response_t account;
    uint32_t flags = caller_root ? 0 : A20_AUTHD_SESSION_REQUIRE_ACTIVE;
    if (authd_call(A20_AUTHD_OP_SESSION_POLICY, flags, req.user, 0, &account) != 0)
        finish(conn, A20_SESSION_E_ACCOUNT, 0, "account unavailable");

    if (!caller_root && pc.uid != account.uid) {
        /* Use the identity and policy returned with this password check. */
        if (authd_call(A20_AUTHD_OP_VERIFY, 0, req.user, req.password, &account) != 0)
            finish(conn, A20_SESSION_E_AUTH, 0, "authentication failed");
    }
    a20_memset(req.password, 0, sizeof(req.password));
    a20_session_policy_t policy;
    a20_memset(&policy, 0, sizeof(policy));
    policy.cap_bounding = account.session_cap_bounding;
    policy.cap_bounding_set = account.session_cap_bounding_set;
    policy.rlimit_mask = account.session_rlimit_mask;
    for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
        policy.rlimit_soft[i] = account.session_rlimit_soft[i];
        policy.rlimit_hard[i] = account.session_rlimit_hard[i];
    }
    policy.landlock_handled = account.session_landlock_handled;
    policy.landlock_rule_count = account.session_landlock_rule_count;
    if (policy.landlock_rule_count > A20_SESSION_LANDLOCK_MAX_RULES)
        finish(conn, A20_SESSION_E_PROTO, 0, "invalid Landlock rule count");
    for (uint32_t i = 0; i < policy.landlock_rule_count; i++)
        policy.landlock_rules[i] = account.session_landlock_rules[i];
    policy.mls_ceiling = account.session_mls_ceiling;
    policy.mls_ceiling_set = account.session_mls_ceiling_set;

    if (bounded_len(account.home, sizeof(account.home)) >= sizeof(account.home) ||
        bounded_len(account.name, sizeof(account.name)) >= sizeof(account.name) ||
        bounded_len(account.shell, sizeof(account.shell)) >= sizeof(account.shell))
        finish(conn, A20_SESSION_E_INTERNAL, 0, "unterminated account metadata");
    if (account.shell[0] != '/')
        finish(conn, A20_SESSION_E_ACCOUNT, 0, "invalid account shell");
    const char *acct_shell = account.shell;
    const char *acct_base = acct_shell;
    for (const char *p = acct_shell; *p; p++)
        if (*p == '/')
            acct_base = p + 1;
    if (!caller_root && (contains_str(acct_base, "nologin") ||
                         a20_strcmp(acct_base, "false") == 0))
        finish(conn, A20_SESSION_E_ACCOUNT, 0, "account shell is disabled");

    const char *shell = req.shell[0] == '/' ? req.shell : acct_shell;
    if (bounded_len(shell, A20_SESSION_MAX_PATH) >= A20_SESSION_MAX_PATH)
        finish(conn, A20_SESSION_E_INTERNAL, 0, "target shell path too long");
    const char *shell_base = shell;
    for (const char *p = shell; *p; p++)
        if (*p == '/')
            shell_base = p + 1;
    if (contains_str(shell_base, "nologin") ||
        a20_strcmp(shell_base, "false") == 0)
        finish(conn, A20_SESSION_E_ACCOUNT, 0, "account shell is disabled");

    /* The target shell must be a regular executable without setuid/setgid
     * or group/world write.  a20_start_session enforced this when su ran as
     * root; the broker must keep the same invariant before spawning. */
    a20_path_open_args_t so;
    a20_memset(&so, 0, sizeof(so));
    so.dir = A20_HANDLE_NULL;
    so.rights = A20_RIGHT_READ | A20_RIGHT_EXEC | A20_RIGHT_STAT;
    so.path = (uint64_t)(uintptr_t)shell;
    so.path_len = (uint32_t)a20_strlen(shell);
    if (a20_path_open(&so) != A20_OK)
        finish(conn, A20_SESSION_E_ACCOUNT, 0, "target shell is not executable");
    a20_stat_t shell_st;
    a20_memset(&shell_st, 0, sizeof(shell_st));
    a20_status_t st_rc = a20_hdl_stat(so.out_handle, &shell_st);
    a20_hdl_close(so.out_handle);
    if (st_rc != A20_OK ||
        (shell_st.mode & 0170000u) != 0100000u ||
        (shell_st.mode & 0111u) == 0 ||
        (shell_st.mode & 06000u) != 0 ||
        (shell_st.mode & 0022u) != 0)
        finish(conn, A20_SESSION_E_ACCOUNT, 0, "target shell is not safe");

    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.dir = A20_HANDLE_NULL;
    oa.flags = 0;
    oa.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    oa.path = (uint64_t)(uintptr_t)A20_SESSION_EXEC_PATH;
    oa.path_len = sizeof(A20_SESSION_EXEC_PATH) - 1;
    if (a20_path_open(&oa) != A20_OK) {
        oa.path = (uint64_t)(uintptr_t)A20_SESSION_EXEC_NATIVE;
        oa.path_len = sizeof(A20_SESSION_EXEC_NATIVE) - 1;
        if (a20_path_open(&oa) != A20_OK)
            finish(conn, A20_SESSION_E_SPAWN, 0,
                   "cannot open session exec image");
    }

    char login_arg[2] = { (req.flags & A20_SESSION_F_LOGIN) ? '1' : '0', 0 };
    char *spawn_argv[] = {
        (char *)(oa.path ? (const char *)(uintptr_t)oa.path
                         : A20_SESSION_EXEC_PATH),
        (char *)shell,
        account.home,
        account.name,
        login_arg,
        (char *)req.command,
        0,
    };

    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 6;
    ta.image = oa.out_handle;
    ta.root_dir = a20_get_start_info() ? a20_get_start_info()->root_dir
                                       : A20_HANDLE_NULL;
    ta.cwd_dir = A20_HANDLE_NULL;
    ta.envp = 0;
    ta.envc = 0;
    ta.argv = (uint64_t)(uintptr_t)spawn_argv;
    ta.argc = 6;
    ta.handles = 0;
    ta.handle_count = 0;
    ta.stdin_handle = (a20_handle_t)scm.handles[0];
    ta.stdout_handle = (a20_handle_t)scm.handles[1];
    ta.stderr_handle = (a20_handle_t)scm.handles[2];
    ta.uid = account.uid;
    ta.gid = account.gid;
    ta.credential_flags = A20_SPAWN_SET_CREDENTIALS;
    ta.cap_effective = 0;
    ta.cap_permitted = 0;
    ta.cap_bounding = policy.cap_bounding_set ? policy.cap_bounding : 0;
    ta.rlimit_mask = policy.rlimit_mask;
    for (int i = 0; i < A20_SESSION_RLIMIT_COUNT; i++) {
        ta.rlimit_soft[i] = policy.rlimit_soft[i];
        ta.rlimit_hard[i] = policy.rlimit_hard[i];
    }
    if (policy.mls_ceiling_set) {
        ta.clearance_ceiling = policy.mls_ceiling;
        ta.clearance_flags = A20_SPAWN_SET_CLEARANCE_CEILING;
    }
    a20_spawn_landlock_rule_t ll_rules[A20_SESSION_LANDLOCK_MAX_RULES];
    a20_memset(ll_rules, 0, sizeof(ll_rules));
    uint32_t ll_count = policy.landlock_rule_count;
    if (policy.landlock_handled) {
        if (!ll_count)
            finish(conn, A20_SESSION_E_ACCOUNT, 0, "Landlock baseline has no allowed directories");
        for (uint32_t i = 0; i < ll_count; i++) {
            ll_rules[i].path = (uint64_t)(uintptr_t)
                policy.landlock_rules[i].path;
            ll_rules[i].path_len =
                bounded_len(policy.landlock_rules[i].path, A20_SESSION_LANDLOCK_PATH_MAX);
            if (ll_rules[i].path_len == A20_SESSION_LANDLOCK_PATH_MAX)
                finish(conn, A20_SESSION_E_PROTO, 0, "unterminated Landlock path");
            ll_rules[i].allowed_access = policy.landlock_rules[i].access;
        }
        ta.landlock_rules = (uint64_t)(uintptr_t)ll_rules;
        ta.landlock_rule_count = ll_count;
        ta.landlock_handled_access = (uint32_t)policy.landlock_handled;
    }
    ta.out_task = A20_HANDLE_NULL;

    /* Raw syscall: the a20_task_spawn() convenience wrapper forces version 1
     * and would silently drop the v3 credential fields. */
    if (a20_syscall6(A20_SYS_task_spawn, (uint64_t)(uintptr_t)&ta,
                     0, 0, 0, 0, 0) < 0) {
        a20_hdl_close(oa.out_handle);
        finish(conn, A20_SESSION_E_SPAWN, 0, "cannot create session process");
    }
    a20_hdl_close(oa.out_handle);
    a20_hdl_close((a20_handle_t)scm.handles[0]);
    a20_hdl_close((a20_handle_t)scm.handles[1]);
    a20_hdl_close((a20_handle_t)scm.handles[2]);

    a20_task_status_t status;
    a20_status_t wr;
    do {
        a20_memset(&status, 0, sizeof(status));
        wr = a20_task_wait(ta.out_task, 0, &status);
    } while (wr == -A20_ERR_INTERRUPTED);
    a20_hdl_close(ta.out_task);
    if (wr != A20_OK)
        finish(conn, A20_SESSION_E_INTERNAL, 0, "session wait failed");

    finish(conn, A20_SESSION_OK, status.exit_code, "");
}
