/* Narrow Native SDK/syscall adapters for the Rust svcmgr state machine. */
#include "liba20rt/a20_sdk.h"
#include "a20_services_idl.h"
#include "svcmgr_manifest.h"
#include "svcmgr_mint.h"
#include "svcmgr_rust_abi.h"

/* Defined once by rust_peer_crt0.c, alongside the shared Rust Native CRT. */
a20_start_info_t *a20_get_start_info(void);

int64_t a20_svcmgr_startup(svcmgr_handle_t *out_stdout,
                           svcmgr_handle_t *out_root)
{
    if (!out_stdout || !out_root)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_start_info_t *info = a20_get_start_info();
    if (!info)
        return -A20_ERR_NOT_FOUND;
    /* Supervision consumes EXITED events, not the Native SIGCHLD queue. */
    a20_status_t status = a20_thread_signal_mask(1ULL << 17, 0, 0);
    if (status != A20_OK)
        return status;
    *out_stdout = info->stdout_handle;
    *out_root = info->root_dir;
    return A20_OK;
}

int64_t a20_svcmgr_registry_claim(void)
{
    return a20_registry_claim();
}

int64_t a20_svcmgr_event_queue_create(svcmgr_handle_t *out_queue)
{
    return a20_event_queue_create(out_queue);
}

int64_t a20_svcmgr_event_watch(svcmgr_handle_t queue, svcmgr_handle_t target,
                               uint64_t mask, uint64_t user_data)
{
    return a20_event_watch(queue, target, mask, user_data);
}

int64_t a20_svcmgr_event_cancel(svcmgr_handle_t queue,
                                svcmgr_handle_t target)
{
    return a20_event_cancel(queue, target);
}

int64_t a20_svcmgr_event_wait(svcmgr_handle_t queue, uint64_t timeout_ns,
                              svcmgr_event_t *out_event)
{
    if (!out_event)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_event_t event;
    a20_time_t timeout = {
        .secs = timeout_ns / 1000000000ULL,
        .nsecs = timeout_ns % 1000000000ULL,
    };
    a20_status_t status = a20_event_wait(queue, timeout, &event);
    if (status == -A20_ERR_TIMED_OUT)
        return 0;
    if (status < 0)
        return status;
    out_event->user_data = event.user_data;
    out_event->data0 = event.data0;
    return 1;
}

int64_t a20_svcmgr_channel_create(svcmgr_handle_t out_endpoints[2])
{
    if (!out_endpoints)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_channel_pair_t pair = {{A20_HANDLE_NULL, A20_HANDLE_NULL}};
    a20_status_t status = a20_channel_create(&pair);
    if (status >= 0) {
        out_endpoints[0] = pair.endpoints[0];
        out_endpoints[1] = pair.endpoints[1];
    }
    return status;
}

int64_t a20_svcmgr_path_open(const char *path, svcmgr_handle_t *out_image)
{
    if (!path || !out_image)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_path_open_args_t open_args = {0};
    open_args.size = sizeof(open_args);
    open_args.version = 1;
    open_args.dir = A20_HANDLE_NULL;
    open_args.rights = A20_RIGHT_READ | A20_RIGHT_EXEC;
    open_args.path = (uint64_t)(uintptr_t)path;
    open_args.path_len = (uint32_t)a20_strlen(path);
    open_args.out_handle = A20_HANDLE_NULL;
    a20_status_t status = a20_path_open(&open_args);
    if (status >= 0)
        *out_image = open_args.out_handle;
    return status;
}

int64_t a20_svcmgr_task_spawn(svcmgr_handle_t image, svcmgr_handle_t root,
                              const char *const *argv, uint32_t argc,
                              svcmgr_handle_t service_child,
                              uint32_t service_slot,
                              svcmgr_handle_t ping_child, uint32_t ping_slot,
                              svcmgr_handle_t stdout_handle,
                              uint32_t uid, uint32_t gid, uint64_t caps,
                              uint32_t max_handles, uint32_t max_memory_mb,
                              uint32_t max_nproc, uint32_t max_vmo_pages,
                              uint32_t cpu_quota_us, uint32_t cpu_period_us,
                              svcmgr_handle_t *out_task)
{
    if (!argv || argc == 0 || !out_task)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_spawn_handle_t handles[2] = {
        {.handle = service_child,
         .rights = A20_RIGHT_READ | A20_RIGHT_WRITE,
         .target_slot = service_slot, .flags = 0},
        {.handle = ping_child,
         .rights = A20_RIGHT_READ | A20_RIGHT_WRITE,
         .target_slot = ping_slot, .flags = 0},
    };
    a20_task_spawn_args_t spawn = {0};
    spawn.size = sizeof(spawn);
    spawn.version = (max_vmo_pages || cpu_quota_us || cpu_period_us) ? 9 : 8;
    spawn.image = image;
    spawn.root_dir = root;
    spawn.cwd_dir = A20_HANDLE_NULL;
    spawn.event_queue = A20_HANDLE_NULL;
    spawn.argv = (uint64_t)(uintptr_t)argv;
    spawn.argc = argc;
    spawn.handles = (uint64_t)(uintptr_t)handles;
    spawn.handle_count = 2;
    spawn.out_task = A20_HANDLE_NULL;
    spawn.stdin_handle = A20_HANDLE_NULL;
    spawn.stdout_handle = stdout_handle;
    spawn.stderr_handle = stdout_handle;
    /* The service principal: uid/gid plus exactly the capabilities the
     * manifest grants.  sys_a20_task_spawn verifies the caller owns them. */
    spawn.uid = (int32_t)uid;
    spawn.gid = (int32_t)gid;
    spawn.credential_flags = A20_SPAWN_SET_CREDENTIALS;
    spawn.cap_effective = caps;
    spawn.cap_permitted = caps;
    spawn.cap_bounding = caps;
    /* v8: apply the manifest's capability-table quota before the child runs. */
    spawn.handle_quota = max_handles;
    spawn.reserved4 = 0;
    /* v9: standalone service cgroup budgets applied before the child runs. */
    spawn.vmo_page_quota = max_vmo_pages;
    spawn.cpu_quota_us = cpu_quota_us;
    spawn.cpu_period_us = cpu_period_us;
    spawn.reserved5 = 0;
    if (max_memory_mb) {
        uint64_t bytes = (uint64_t)max_memory_mb * 1024ULL * 1024ULL;
        spawn.rlimit_mask |= A20_SPAWN_RLIMIT_BIT(A20_SPAWN_RLIMIT_AS);
        spawn.rlimit_soft[A20_SPAWN_RLIMIT_AS] = bytes;
        spawn.rlimit_hard[A20_SPAWN_RLIMIT_AS] = bytes;
    }
    if (max_nproc) {
        spawn.rlimit_mask |= A20_SPAWN_RLIMIT_BIT(A20_SPAWN_RLIMIT_NPROC);
        spawn.rlimit_soft[A20_SPAWN_RLIMIT_NPROC] = max_nproc;
        spawn.rlimit_hard[A20_SPAWN_RLIMIT_NPROC] = max_nproc;
    }
    a20_status_t status = a20_syscall6(A20_SYS_task_spawn,
                          (uint64_t)(uintptr_t)&spawn, 0, 0, 0, 0, 0);
    if (status >= 0)
        *out_task = spawn.out_task;
    return status;
}

int64_t a20_svcmgr_mint_handle(svcmgr_handle_t source, uint32_t rights,
                               uint32_t op_budget, uint32_t ttl_ms,
                               svcmgr_handle_t *out_minted,
                               uint32_t *out_rights)
{
    if (!out_minted || !out_rights)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_rights_t minted_rights = 0;
    a20_status_t st = svcmgr_mint_handle(source, rights, op_budget, ttl_ms,
                                         out_minted, &minted_rights);
    if (st >= 0)
        *out_rights = (uint32_t)minted_rights;
    return st;
}

int64_t a20_svcmgr_peer_creds(svcmgr_handle_t endpoint,
                              svcmgr_peer_creds_t *out)
{
    if (!out)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_peer_creds_args_t pc;
    a20_memset(&pc, 0, sizeof(pc));
    a20_status_t status = a20_channel_peer_creds(endpoint, &pc);
    if (a20_status_is_err(status))
        return status;
    out->valid = pc.valid;
    out->pid = pc.pid;
    out->uid = pc.uid;
    out->euid = pc.euid;
    out->gid = pc.gid;
    out->egid = pc.egid;
    out->ngroups = pc.ngroups > SVCMGR_PEER_MAX_GROUPS
                       ? SVCMGR_PEER_MAX_GROUPS : pc.ngroups;
    for (uint32_t i = 0; i < SVCMGR_PEER_MAX_GROUPS; i++)
        out->groups[i] = pc.groups[i];
    out->cap_effective = pc.cap_effective;
    out->cap_permitted = pc.cap_permitted;
    out->cap_ambient = pc.cap_ambient;
    return A20_OK;
}

int64_t a20_svcmgr_channel_send(svcmgr_handle_t endpoint,
                                const void *bytes, uint32_t length)
{
    return a20_channel_send_flags(endpoint, bytes, length, 0, 0,
                                  A20_MSG_NONBLOCK);
}

int64_t a20_svcmgr_registry_recv(svcmgr_handle_t endpoint, void *bytes,
                                 uint32_t capacity, uint32_t *out_length,
                                 svcmgr_handle_t *handles,
                                 uint32_t handle_capacity,
                                 uint32_t *out_handle_count)
{
    if (!out_length || !out_handle_count)
        return -A20_ERR_INVALID_ARGUMENT;
    uint32_t len = capacity;
    uint32_t count = handle_capacity;
    a20_status_t status = a20_channel_recv_flags(endpoint, bytes, &len,
        handles, &count, A20_MSG_NONBLOCK);
    if (status >= 0) {
        *out_length = len;
        *out_handle_count = count;
    }
    return status;
}

int64_t a20_svcmgr_registry_reply(svcmgr_handle_t endpoint, int64_t result,
                                  svcmgr_handle_t service_endpoint,
                                  uint32_t has_endpoint)
{
    return a20_channel_send_flags(endpoint, &result, sizeof(result),
                                  has_endpoint ? &service_endpoint : 0,
                                  has_endpoint ? 1 : 0, A20_MSG_NONBLOCK);
}

int64_t a20_svcmgr_registry_reply_to(svcmgr_handle_t reply_endpoint,
                                     int64_t result,
                                     svcmgr_handle_t service_endpoint,
                                     uint32_t has_endpoint)
{
    return a20_channel_send_flags(reply_endpoint, &result, sizeof(result),
                                  has_endpoint ? &service_endpoint : 0,
                                  has_endpoint ? 1 : 0, A20_MSG_NONBLOCK);
}

int64_t a20_svcmgr_registry_reply_rights_to(svcmgr_handle_t reply_endpoint,
                                            int64_t result,
                                            svcmgr_handle_t service_endpoint,
                                            uint32_t has_endpoint,
                                            uint32_t transfer_rights)
{
    if (!has_endpoint)
        return a20_channel_send_flags(reply_endpoint, &result, sizeof(result),
                                      0, 0, A20_MSG_NONBLOCK);
    a20_rights_t rights = (a20_rights_t)transfer_rights;
    a20_msg_send_args_t args;
    a20_memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.version = 1;
    args.channel = reply_endpoint;
    args.data = (uint64_t)(uintptr_t)&result;
    args.data_len = sizeof(result);
    args.flags = A20_MSG_NONBLOCK;
    args.handles = (uint64_t)(uintptr_t)&service_endpoint;
    args.handle_count = 1;
    args.transfer_rights = (uint64_t)(uintptr_t)&rights;
    return a20_syscall6(A20_SYS_channel_send, (uint64_t)(uintptr_t)&args,
                        0, 0, 0, 0, 0);
}

int64_t a20_svcmgr_close(svcmgr_handle_t handle)
{
    if (handle == A20_HANDLE_NULL)
        return A20_OK;
    return a20_hdl_close(handle);
}

int64_t a20_svcmgr_task_kill(svcmgr_handle_t task, uint32_t signal)
{
    return a20_task_kill(task, signal);
}

int64_t a20_svcmgr_task_wait(svcmgr_handle_t task, int32_t *out_exit_code)
{
    if (!out_exit_code)
        return -A20_ERR_INVALID_ARGUMENT;
    a20_task_status_t status = {0};
    status.size = sizeof(status);
    status.version = 1;
    a20_status_t rc = a20_task_wait(task, A20_TASK_WAIT_NONBLOCK, &status);
    if (rc == -A20_ERR_WOULD_BLOCK)
        return 0;
    if (rc < 0)
        return rc;
    *out_exit_code = status.exit_code;
    return 1;
}

uint64_t a20_svcmgr_now_ms(void)
{
    a20_time_ns_t now = 0;
    if (a20_status_is_err(a20_clock_get(A20_CLOCK_MONOTONIC, &now)))
        return 0;
    return now / 1000000ULL;
}

int64_t a20_svcmgr_sleep_ms(uint64_t milliseconds)
{
    a20_time_t duration = {
        .secs = milliseconds / 1000,
        .nsecs = (milliseconds % 1000) * 1000000ULL,
    };
    return a20_thread_sleep(duration);
}

void a20_svcmgr_write(svcmgr_handle_t output, const void *bytes,
                      uint32_t length)
{
    (void)a20_hdl_write_buf(output, bytes, length, 0);
}

void a20_svcmgr_panic_exit(int32_t code)
{
    a20_task_exit(code);
}

int64_t a20_svcmgr_read_cmdline(uint8_t *out_bytes, uint32_t capacity,
                                uint32_t *out_length)
{    if (!out_bytes || !capacity || !out_length)
        return -A20_ERR_INVALID_ARGUMENT;
    *out_length = 0;

    static const char path[] = "/proc/cmdline";
    a20_path_open_args_t open_args = {0};
    open_args.size = sizeof(open_args);
    open_args.version = 1;
    open_args.dir = A20_HANDLE_NULL;
    open_args.flags = A20_PATH_OPEN_RDONLY;
    open_args.rights = A20_RIGHT_READ;
    open_args.path = (uint64_t)(uintptr_t)path;
    open_args.path_len = sizeof(path) - 1;
    open_args.out_handle = A20_HANDLE_NULL;
    if (a20_path_open(&open_args) < 0)
        return A20_OK; /* retain the established default */

    uint64_t got = 0;
    a20_status_t status = a20_hdl_read_buf(open_args.out_handle, out_bytes,
                                            capacity, &got);
    a20_hdl_close(open_args.out_handle);
    if (status < 0)
        return A20_OK; /* same fallback as the C implementation */
    *out_length = got < capacity ? (uint32_t)got : capacity;
    return A20_OK;
}

int64_t a20_svcmgr_manifest_load(void *entries, uint32_t capacity,
                                 uint32_t ufsd_blk, uint32_t *out_count,
                                 char *err, uint32_t err_cap)
{
    if (!entries || !out_count || !capacity)
        return -A20_ERR_INVALID_ARGUMENT;
    return svcmgr_manifest_load((svcmgr_manifest_entry_t *)entries, capacity,
                                ufsd_blk, out_count, err, err_cap);
}

int64_t a20_svcmgr_spawn_linux(const char *path, svcmgr_handle_t root,
                               svcmgr_handle_t *out_task)
{
    if (!path || !out_task)
        return -A20_ERR_INVALID_ARGUMENT;

    a20_clone_args_t ca;
    a20_memset(&ca, 0, sizeof(ca));
    ca.size = sizeof(ca);
    ca.version = 1;
    ca.flags = A20_CLONE_COW_VM;
    ca.root_dir = root;
    ca.cwd_dir = A20_HANDLE_NULL;
    ca.stack = 0;
    ca.out_task = A20_HANDLE_NULL;
    ca.out_root = A20_HANDLE_NULL;
    ca.out_cwd = A20_HANDLE_NULL;
    ca.out_self = A20_HANDLE_NULL;

    a20_status_t pid = a20_task_clone(&ca);
    if (pid == 0) {
        char *argv[2] = { (char *)path, NULL };
        (void)a20_task_execve(path, argv, NULL, NULL);
        a20_task_exit(127);
    }
    if (pid < 0)
        return pid;
    *out_task = ca.out_task;
    return A20_OK;
}
