/*
 * a20-sessiond — privileged Native session broker front-end.
 *
 * Listens on /run/a20-session.sock.  Every accepted connection is handed to a
 * fresh /bin/a20-session-worker Native task (spawned with the connection
 * handle in its start table), so a long-lived interactive session cannot
 * block new su requests.  The worker owns authentication, credential dropping
 * and the session lifetime; this process only accepts, bounds concurrency and
 * reaps finished workers.
 */
#include "liba20rt/a20_sdk.h"
#include "liba20rt/crt0_a20.h"

#include "a20auth/session_protocol.h"

#define A20_SESSION_WORKER_PATH "/bin/a20-session-worker"
/* RAMFS embeds Native outputs under their architecture-tagged names. */
#define A20_SESSION_WORKER_NATIVE A20_NATIVE_BIN("session-worker")
#define A20_SESSION_MAX_WORKERS 32
#define A20_SESSION_MAX_PER_UID 2
#define A20_SESSION_MAX_ROOT 8

struct sockaddr_un_local {
    uint16_t sun_family;
    char     sun_path[108];
};

struct worker_slot {
    a20_handle_t task;
    int32_t euid;
};

static struct worker_slot g_workers[A20_SESSION_MAX_WORKERS];

static void reap_workers(void)
{
    for (unsigned i = 0; i < A20_SESSION_MAX_WORKERS; i++) {
        if (g_workers[i].task == A20_HANDLE_NULL)
            continue;
        a20_task_status_t status;
        a20_status_t r = a20_task_wait(g_workers[i].task,
                                       A20_TASK_WAIT_NONBLOCK, &status);
        if (r != -A20_ERR_WOULD_BLOCK) {
            (void)a20_hdl_close(g_workers[i].task);
            g_workers[i].task = A20_HANDLE_NULL;
            g_workers[i].euid = -1;
        }
    }
}

/* Reserve slots for root and cap each ordinary euid, mirroring authd's
 * connection policy: one user cannot occupy the whole broker with idle or
 * long-lived sessions and lock everyone else out of su. */
static int worker_slot_for(int32_t euid)
{
    unsigned used = 0, same_uid = 0;
    int free_slot = -1;
    for (unsigned i = 0; i < A20_SESSION_MAX_WORKERS; i++) {
        if (g_workers[i].task == A20_HANDLE_NULL) {
            if (free_slot < 0)
                free_slot = (int)i;
            continue;
        }
        used++;
        if (g_workers[i].euid == euid)
            same_uid++;
    }
    unsigned global_cap = euid == 0 ? A20_SESSION_MAX_WORKERS
                                    : A20_SESSION_MAX_WORKERS -
                                          A20_SESSION_MAX_ROOT;
    unsigned uid_cap = euid == 0 ? A20_SESSION_MAX_WORKERS
                                 : A20_SESSION_MAX_PER_UID;
    if (free_slot < 0 || used >= global_cap || same_uid >= uid_cap)
        return -1;
    return free_slot;
}

static void put_str(const char *s)
{
    a20_start_info_t *si = a20_get_start_info();
    if (!si || si->stdout_handle == A20_HANDLE_NULL)
        return;
    uint64_t wrote = 0;
    (void)a20_hdl_write_buf(si->stdout_handle, s, a20_strlen(s), &wrote);
}

static int spawn_worker(a20_handle_t conn, int32_t euid)
{
    a20_path_open_args_t oa;
    a20_memset(&oa, 0, sizeof(oa));
    oa.dir = A20_HANDLE_NULL;
    oa.flags = 0;
    oa.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    oa.path = (uint64_t)(uintptr_t)A20_SESSION_WORKER_PATH;
    oa.path_len = sizeof(A20_SESSION_WORKER_PATH) - 1;
    if (a20_path_open(&oa) != A20_OK) {
        oa.path = (uint64_t)(uintptr_t)A20_SESSION_WORKER_NATIVE;
        oa.path_len = sizeof(A20_SESSION_WORKER_NATIVE) - 1;
        if (a20_path_open(&oa) != A20_OK)
            return -1;
    }

    a20_spawn_handle_t sh;
    sh.handle = conn;
    sh.rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT |
                A20_RIGHT_CONTROL;
    sh.target_slot = A20_SESSION_CONN_SLOT;
    sh.flags = 0;

    char *argv[] = { (char *)A20_SESSION_WORKER_PATH, 0 };
    a20_start_info_t *si = a20_get_start_info();
    a20_task_spawn_args_t ta;
    a20_memset(&ta, 0, sizeof(ta));
    ta.size = sizeof(ta);
    ta.version = 1;
    ta.image = oa.out_handle;
    ta.root_dir = si ? si->root_dir : A20_HANDLE_NULL;
    ta.cwd_dir = A20_HANDLE_NULL;
    ta.argv = (uint64_t)(uintptr_t)argv;
    ta.argc = 1;
    ta.handles = (uint64_t)(uintptr_t)&sh;
    ta.handle_count = 1;
    ta.out_task = A20_HANDLE_NULL;
    ta.stdin_handle = A20_HANDLE_NULL;
    ta.stdout_handle = A20_HANDLE_NULL;
    ta.stderr_handle = A20_HANDLE_NULL;

    /* Raw syscall: task_spawn v1 suffices (the worker inherits root and the
     * v1 API would be equivalent, but keep the explicit call for clarity). */
    a20_status_t r = a20_syscall6(A20_SYS_task_spawn,
                                  (uint64_t)(uintptr_t)&ta, 0, 0, 0, 0, 0);
    (void)a20_hdl_close(oa.out_handle);
    if (r < 0)
        return -1;

    int slot = worker_slot_for(euid);
    if (slot < 0) {
        (void)a20_task_kill(ta.out_task, 9);
        (void)a20_hdl_close(ta.out_task);
        return -1;
    }
    g_workers[slot].task = ta.out_task;
    g_workers[slot].euid = euid;
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    for (unsigned i = 0; i < A20_SESSION_MAX_WORKERS; i++) {
        g_workers[i].task = A20_HANDLE_NULL;
        g_workers[i].euid = -1;
    }

    /* The client is an ordinary user; bind must not inherit umask 022 and
     * leave the socket unwritable. */
    (void)a20_umask(0);
    (void)a20_path_unlink(0, A20_SESSION_SOCKET,
                          sizeof(A20_SESSION_SOCKET) - 1);

    a20_handle_t listener = A20_HANDLE_NULL;
    /* a20_net_socket returns the new handle id, not A20_OK. */
    if (a20_net_socket(1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, 0,
                       &listener) < 0) {
        put_str("a20-sessiond: socket failed\n");
        return 1;
    }

    struct sockaddr_un_local addr;
    a20_memset(&addr, 0, sizeof(addr));
    addr.sun_family = 1;
    uint32_t path_len = sizeof(A20_SESSION_SOCKET) - 1;
    a20_strncpy(addr.sun_path, A20_SESSION_SOCKET,
                sizeof(addr.sun_path) - 1);
    (void)path_len;
    if (a20_net_bind(listener, (const a20_net_addr_t *)(const void *)&addr,
                     sizeof(addr)) != A20_OK) {
        put_str("a20-sessiond: bind failed\n");
        a20_hdl_close(listener);
        return 1;
    }
    if (a20_net_listen(listener, 16) != A20_OK) {
        put_str("a20-sessiond: listen failed\n");
        a20_hdl_close(listener);
        return 1;
    }
    put_str("a20-sessiond: listening on /run/a20-session.sock\n");

    for (;;) {
        reap_workers();
        a20_handle_t conn = A20_HANDLE_NULL;
        if (a20_net_accept(listener, 0, &conn, 0, 0) < 0) {
            a20_time_t nap = { .secs = 0, .nsecs = 20 * 1000 * 1000 };
            (void)a20_thread_sleep(nap);
            continue;
        }
        a20_net_peer_creds_args_t pc;
        a20_memset(&pc, 0, sizeof(pc));
        if (a20_net_peer_creds(conn, &pc) != A20_OK || !pc.valid) {
            a20_hdl_close(conn);
            continue;
        }
        if (spawn_worker(conn, pc.uid) < 0) {
            a20_hdl_close(conn);
            continue;
        }
        a20_hdl_close(conn);
    }
}
