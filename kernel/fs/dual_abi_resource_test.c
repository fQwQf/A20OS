/*
 * Dual-ABI resource accounting, eventpoll capacity, chunked server, and quota
 * isolation boot-time acceptance tests.
 */
#if defined(CONFIG_DUAL_ABI_WAIT_TEST) && \
    (defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH))

#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/fcntl.h"
#include "core/errno.h"
#include "core/poll.h"
#include "core/consts.h"
#include "mm/slab.h"
#include "fs/file.h"
#include "fs/fdtable.h"
#include "fs/readiness.h"
#include "fs/eventpoll.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "ipc/handle_table.h"
#include "ipc/ipc.h"
#include "cg/cgroup_impl.h"
#include "mm/vmo.h"
#include "proc/proc.h"
#include "abi/native/errno.h"
#include "abi/native/rights.h"
#include "abi/native/types.h"

#define WAIT_TEST_NATIVE_HANDLE_A 0x3333u
#define WAIT_TEST_NATIVE_DATA_A   UINT64_C(0x3333)
#define WAIT_TEST_NATIVE_MASK A20_EVENT_MASK(A20_EVENT_READABLE)

extern void a20_dual_abi_share_test_task_init(task_t *t, int pid);

/*
 * Resource accounting: hit each independent limit, check the rejection code,
 * and count delivered/dropped/rejected work.  All limits are restored and
 * every temporary fd/object is released before returning.
 */
static int res_check_fd_limit(task_t *cur, const char **stage)
{
    int fd_fill[3] = { -1, -1, -1 }, fd_fill_n = 0, ok = 0;
    uint32_t saved_nofile = cur->limits.nofile;
    *stage = "fd";
    cur->limits.nofile = 6;
    for (int i = 0; i < 3; i++) {
        int fd = fdtable_dup_current(0, 0, 0);
        if (fd < 0) { *stage = "fd-fill"; goto out; }
        fd_fill[fd_fill_n++] = fd;
    }
    int denied = fdtable_dup_current(0, 0, 0) == -EMFILE;
    if (!denied) { *stage = "fd-deny"; goto out; }
    printf("[RES-FD] PASS denied=%d\n", denied);
    ok = 1;
out:
    cur->limits.nofile = saved_nofile;
    for (int i = 0; i < fd_fill_n; i++)
        if (fd_fill[i] >= 0) fdtable_close_current(fd_fill[i]);
    return ok;
}

static int res_check_handle_quota(task_t *cur, const char **stage)
{
    int owned_ht = 0, quota_changed = 0, ok = 0;
    uint32_t saved_quota = 0;
    *stage = "handle";
    struct a20_ht_internal *ht = task_get_a20_ht(cur);
    if (!ht) {
        ht = a20_ht_create();
        if (!ht) { *stage = "handle-table"; return 0; }
        cur->a20_ht = ht;
        owned_ht = 1;
    }
    saved_quota = a20_ht_get_quota(ht);
    if (a20_ht_set_quota(ht, 0) < 0) { *stage = "handle-quota"; goto out; }
    quota_changed = 1;
    vfile_t *vf = NULL;
    if (vfs_open_ref(NULL, "/", O_RDONLY | O_DIRECTORY, 0, 0, &vf) < 0) {
        *stage = "handle-open";
        goto out;
    }
    int64_t h = a20_handle_install(ht, vf, A20_OBJ_DIRECTORY,
                                   A20_RIGHT_READ | A20_RIGHT_STAT);
    int denied = h < 0;
    if (h >= 0) a20_handle_remove(ht, (a20_handle_t)h);
    vfs_put_file(vf);
    if (!denied) { *stage = "handle-deny"; goto out; }
    printf("[RES-HANDLE] PASS denied=%d\n", denied);
    ok = 1;
out:
    if (quota_changed) a20_ht_set_quota(ht, saved_quota);
    if (owned_ht) { cur->a20_ht = NULL; a20_ht_put_ref(ht); }
    return ok;
}

static int res_check_eventq_cap(const char **stage)
{
    a20_eventq_t *eq = NULL;
    vfile_t *rd = NULL, *wr = NULL;
    int ok = 0;
    *stage = "queue";
    eq = a20_eventq_create(2);
    if (!eq) { *stage = "queue-create"; goto out; }
    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0) { *stage = "queue-pipe"; goto out; }
    if (a20_eventq_watch(eq, WAIT_TEST_NATIVE_HANDLE_A, rd,
                         A20_OBJ_PIPE_ENDPOINT, WAIT_TEST_NATIVE_MASK,
                         WAIT_TEST_NATIVE_DATA_A, 0) < 0) {
        *stage = "queue-watch";
        goto out;
    }
    for (int i = 0; i < 3; i++)
        a20_event_notify(rd, A20_OBJ_PIPE_ENDPOINT, A20_EVENT_READABLE, (uint64_t)i, 0);
    a20_pending_event_t qev[2];
    if (a20_eventq_wait(eq, qev, 2, 0) != 2) { *stage = "queue-deliver"; goto out; }
    if (a20_eventq_wait(eq, qev, 1, 0) != -A20_ERR_WOULD_BLOCK) {
        *stage = "queue-drain";
        goto out;
    }
    printf("[RES-QUEUE] PASS delivered=%d dropped=%d\n", 2, 1);
    ok = 1;
out:
    if (eq) a20_eventq_release(eq);
    if (rd) vfs_put_file(rd);
    if (wr) vfs_put_file(wr);
    return ok;
}

static int res_check_epoll_reg(const char **stage)
{
    int *rfds = NULL, rfds_n = 0, epfd = -1, registered = 0, ok = 0;
    vfile_t *rrd = NULL, *rwr = NULL;
    *stage = "reg";
    rfds = kcalloc(EPOLL_MAX_FDS + 1, sizeof(*rfds));
    if (!rfds) { *stage = "reg-alloc"; goto out; }
    if (pipe_create_vfiles(&rrd, &rwr, O_NONBLOCK) < 0) { *stage = "reg-pipe"; goto out; }
    rfds[0] = fdtable_install_current_vfile(rrd, 0);
    if (rfds[0] < 0) { *stage = "reg-install"; goto out; }
    rrd = NULL;
    rfds_n = 1;
    for (int i = 1; i <= EPOLL_MAX_FDS; i++) {
        int fd = fdtable_dup_current(rfds[0], 0, 0);
        if (fd < 0) { *stage = "reg-dup"; goto out; }
        rfds[rfds_n++] = fd;
    }
    epfd = eventpoll_create(0);
    if (epfd < 0) { *stage = "reg-epoll"; goto out; }
    for (int i = 0; i < EPOLL_MAX_FDS; i++) {
        if (eventpoll_ctl(epfd, EPOLL_CTL_ADD, rfds[i], EPOLLIN, (uint64_t)i) < 0) {
            *stage = "reg-add";
            goto out;
        }
        registered++;
    }
    int denied = eventpoll_ctl(epfd, EPOLL_CTL_ADD, rfds[EPOLL_MAX_FDS],
                               EPOLLIN, 0) == -ENOSPC;
    if (!denied) { *stage = "reg-deny"; goto out; }
    printf("[RES-REG] PASS registered=%d denied=%d\n", registered, denied);
    ok = 1;
out:
    if (epfd >= 0) fdtable_close_current(epfd);
    if (rfds) {
        for (int i = 0; i < rfds_n; i++)
            if (rfds[i] >= 0) fdtable_close_current(rfds[i]);
        kfree(rfds);
    }
    if (rrd) vfs_put_file(rrd);
    if (rwr) vfs_put_file(rwr);
    return ok;
}

void a20_resource_accounting_test_run(void)
{
    task_t *cur = proc_current();
    const char *stage = "task";
    int ok = cur &&
             res_check_fd_limit(cur, &stage) &&
             res_check_handle_quota(cur, &stage) &&
             res_check_eventq_cap(&stage) &&
             res_check_epoll_reg(&stage);
    if (ok)
        printf("[RES-ACCOUNT] PASS\n");
    else
        printf("[RES-ACCOUNT] FAIL %s\n", stage);
}

/*
 * Extended resource accounting: domain memory exhaustion, all-or-nothing
 * grouped reservations, shared table/object charging, and in-flight transfer
 * lifetime across sender teardown and a failed receive reservation.
 */
static void res_cg_init(cg_node_t *cg)
{
    memset(cg, 0, sizeof(*cg));
    spin_init(&cg->lock);
    cg_mem_init(&cg->res.mem);
    cg->res.mem.limit = SIZE_MAX;
}

static int res_domain_once(void)
{
    cg_node_t cg;
    struct vmo *vmo = NULL;
    pfn_t pfn = PFN_NONE;
    int ok = 0;
    const char *stage = "init";

    res_cg_init(&cg);
    vmo = vmo_create(VMO_ANONYMOUS, PAGE_SIZE, 0);
    if (!vmo)
        goto out;
    stage = "deny";
    cg.res.mem.limit = 0;
    if (vmo_get_page_charged(vmo, 0, &cg, &pfn) != -ENOMEM) {
        stage = "deny-result";
        goto out;
    }
    if (cg.res.mem.failcnt != 1 || cg.res.mem.rss != 0) {
        stage = "deny-account";
        goto out;
    }
    stage = "allow";
    cg.res.mem.limit = 1;
    if (vmo_get_page_charged(vmo, 0, &cg, &pfn) != 0) {
        stage = "allow-result";
        goto out;
    }
    if (cg.res.mem.rss != 1) {
        stage = "allow-account";
        goto out;
    }
    ok = 1;

out:
    if (vmo)
        vmo_release(vmo);
    if (ok && cg.res.mem.rss != 0)
        ok = 0;
    if (ok) {
        printf("[RES-DOMAIN] PASS\n");
        return 0;
    }
    printf("[RES-DOMAIN] FAIL %s\n", stage);
    return -1;
}

static int res_batch_once(void)
{
    struct a20_ht_internal *ht = NULL;
    a20_handle_t handles[3];
    int ok = 0;
    const char *stage = "create";

    ht = a20_ht_create();
    if (!ht)
        goto out;
    stage = "quota";
    if (a20_ht_set_quota(ht, 2) < 0)
        goto out;
    stage = "too-many";
    if (a20_handle_reserve_many(ht, handles, 3) != -A20_ERR_NO_SPACE)
        goto out;
    stage = "after-failure";
    if (a20_handle_reserve_many(ht, handles, 2) < 0)
        goto out;
    a20_handle_abort_reserved(ht, handles, 2);
    stage = "after-abort";
    if (a20_handle_reserve_many(ht, handles, 2) < 0)
        goto out;
    a20_handle_abort_reserved(ht, handles, 2);
    ok = 1;

out:
    if (ht)
        a20_ht_put_ref(ht);
    if (ok) {
        printf("[RES-BATCH] PASS\n");
        return 0;
    }
    printf("[RES-BATCH] FAIL %s\n", stage);
    return -1;
}

static int res_share_once(void)
{
    const char *path = "/dual_abi_res_share_probe";
    task_t *src = NULL;
    task_t *copy = NULL;
    task_t *shared = NULL;
    vfile_t *vf = NULL;
    struct vmo *vmo = NULL;
    cg_node_t cg;
    cg_node_t other;
    int sfd = -1;
    int ok = 0;
    const char *stage = "alloc";

    src = kcalloc(1, sizeof(*src));
    copy = kcalloc(1, sizeof(*copy));
    shared = kcalloc(1, sizeof(*shared));
    if (!src || !copy || !shared)
        goto out;
    a20_dual_abi_share_test_task_init(src, 3101);
    a20_dual_abi_share_test_task_init(copy, 3102);
    a20_dual_abi_share_test_task_init(shared, 3103);
    fdtable_init(src);
    vfs_unlink(path);
    stage = "file";
    if (vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0,
                     &vf) < 0)
        goto out;
    sfd = fdtable_install_vfile(src, vf, 0);
    if (sfd < 0)
        goto out;
    vf = NULL;

    stage = "copy";
    if (fdtable_copy_checked(copy, src) < 0)
        goto out;
    if (copy->files == src->files || fdtable_get(copy, sfd) != sfd) {
        stage = "copy-table";
        goto out;
    }
    fdtable_release_files(copy);
    if (fdtable_get(src, sfd) != sfd) {
        stage = "copy-source";
        goto out;
    }

    stage = "share";
    fdtable_share(shared, src);
    if (shared->files != src->files) {
        stage = "share-table";
        goto out;
    }
    files_struct_t *files = (files_struct_t *)src->files;
    if (files->owners != 2) {
        stage = "share-owners";
        goto out;
    }
    fdtable_release_files(shared);
    if (fdtable_get(src, sfd) != sfd) {
        stage = "share-source";
        goto out;
    }

    /* A shared VMO charges its owning domain once; extra references do not
     * create a second page charge, and the last release returns it. */
    stage = "vmo";
    res_cg_init(&cg);
    res_cg_init(&other);
    cg.res.mem.limit = 1;
    other.res.mem.limit = 1;
    vmo = vmo_create(VMO_ANONYMOUS, PAGE_SIZE, 0);
    if (!vmo)
        goto out;
    pfn_t pfn = PFN_NONE;
    if (vmo_get_page_charged(vmo, 0, &cg, &pfn) != 0) {
        stage = "vmo-charge";
        goto out;
    }
    if (cg.res.mem.rss != 1 || other.res.mem.rss != 0) {
        stage = "vmo-charge-account";
        goto out;
    }
    vmo_ref(vmo);
    vmo_release(vmo);
    if (cg.res.mem.rss != 1 || other.res.mem.rss != 0) {
        stage = "vmo-shared-charge";
        goto out;
    }
    vmo_release(vmo);
    vmo = NULL;
    if (cg.res.mem.rss != 0 || other.res.mem.rss != 0) {
        stage = "vmo-release-account";
        goto out;
    }
    ok = 1;

out:
    if (vmo)
        vmo_release(vmo);
    if (shared)
        fdtable_release_files(shared);
    if (copy)
        fdtable_release_files(copy);
    if (src)
        fdtable_release_files(src);
    if (vf)
        vfs_put_file(vf);
    kfree(shared);
    kfree(copy);
    kfree(src);
    vfs_unlink(path);
    if (ok) {
        printf("[RES-SHARE] PASS\n");
        return 0;
    }
    printf("[RES-SHARE] FAIL %s\n", stage);
    return -1;
}

static int res_inflight_once(void)
{
    a20_channel_ep_t *tx = NULL;
    a20_channel_ep_t *rx = NULL;
    struct a20_ht_internal *sender = NULL;
    struct a20_ht_internal *receiver = NULL;
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    int64_t sh0 = -1, sh1 = -1;
    int rd_installed = 0, wr_installed = 0;
    a20_handle_t reserved[2] = {0};
    uint32_t nreserved = 0;
    int ok = 0;
    const char *stage = "setup";

    tx = a20_channel_create(0, NULL);
    if (!tx)
        goto out;
    rx = tx->peer;
    sender = a20_ht_create();
    receiver = a20_ht_create();
    if (!sender || !receiver)
        goto out;
    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;

    stage = "install";
    sh0 = a20_handle_install(sender, rd, A20_OBJ_PIPE_ENDPOINT,
                             A20_RIGHT_READ | A20_RIGHT_DUP |
                             A20_RIGHT_TRANSFER);
    if (sh0 < 0)
        goto out;
    rd_installed = 1;
    sh1 = a20_handle_install(sender, wr, A20_OBJ_PIPE_ENDPOINT,
                             A20_RIGHT_WRITE | A20_RIGHT_DUP |
                             A20_RIGHT_TRANSFER);
    if (sh1 < 0)
        goto out;
    wr_installed = 1;

    stage = "send";
    a20_ch_handle_info_t infos[2];
    memset(infos, 0, sizeof(infos));
    infos[0].object = rd;
    infos[0].type = A20_OBJ_PIPE_ENDPOINT;
    infos[0].transfer_rights = A20_RIGHT_READ | A20_RIGHT_DUP |
                               A20_RIGHT_TRANSFER;
    infos[1].object = wr;
    infos[1].type = A20_OBJ_PIPE_ENDPOINT;
    infos[1].transfer_rights = A20_RIGHT_WRITE | A20_RIGHT_DUP |
                               A20_RIGHT_TRANSFER;
    if (a20_channel_send(tx, "hi", 2, infos, 2, NULL, 0) < 0)
        goto out;

    /* Sender exit/exec retirement: the message owns the transferred refs. */
    stage = "sender-exit";
    (void)a20_handle_remove(sender, (a20_handle_t)sh0);
    (void)a20_handle_remove(sender, (a20_handle_t)sh1);
    sh0 = sh1 = -1;
    a20_ht_put_ref(sender);
    sender = NULL;

    stage = "recv-deny";
    if (a20_ht_set_quota(receiver, 1) < 0)
        goto out;
    uint32_t msg_len = 0, msg_handles = 0;
    if (a20_channel_recv_begin(rx, 0, &msg_len, &msg_handles) < 0)
        goto out;
    if (msg_handles != 2) {
        a20_channel_recv_abort(rx);
        stage = "recv-count";
        goto out;
    }
    if (a20_handle_reserve_many(receiver, reserved, msg_handles) !=
        -A20_ERR_NO_SPACE) {
        a20_channel_recv_abort(rx);
        stage = "recv-reserve";
        goto out;
    }
    a20_channel_recv_abort(rx);
    if (!a20_channel_readable(rx)) {
        stage = "recv-preserve";
        goto out;
    }

    stage = "recv";
    if (a20_ht_set_quota(receiver, 2) < 0)
        goto out;
    msg_len = 0;
    msg_handles = 0;
    if (a20_channel_recv_begin(rx, 0, &msg_len, &msg_handles) < 0)
        goto out;
    if (msg_handles != 2) {
        a20_channel_recv_abort(rx);
        stage = "recv-count2";
        goto out;
    }
    if (a20_handle_reserve_many(receiver, reserved, msg_handles) < 0) {
        a20_channel_recv_abort(rx);
        stage = "recv-reserve2";
        goto out;
    }
    nreserved = msg_handles;
    char data[8];
    uint32_t data_len = sizeof(data);
    a20_ch_handle_info_t out[2];
    uint32_t out_count = 2;
    memset(out, 0, sizeof(out));
    int64_t fr = a20_channel_recv_finish(rx, data, &data_len, out, &out_count);
    if (fr < 0 || data_len != 2 || out_count != 2) {
        stage = "recv-finish";
        goto out;
    }
    nreserved = 0;

    stage = "commit";
    uint32_t committed = 0;
    for (uint32_t i = 0; i < out_count; i++) {
        if (a20_handle_commit_reserved_temporal(
                receiver, reserved[i], out[i].object, out[i].type,
                out[i].transfer_rights, out[i].expiry_tick,
                out[i].remaining_ops, out[i].temporal_flags,
                out[i].security_label, out[i].security_categories) < 0)
            break;
        committed++;
    }
    if (committed != out_count) {
        for (uint32_t i = committed; i < out_count; i++)
            a20_object_release(out[i].object, out[i].type);
        stage = "commit-result";
        goto out;
    }
    a20_handle_entry_t entry;
    if (a20_handle_lookup_ref_internal(receiver, reserved[0],
                                       A20_OBJ_PIPE_ENDPOINT, 0,
                                       &entry) < 0 ||
        entry.object != rd) {
        stage = "commit-file0";
        goto out;
    }
    a20_object_release(entry.object, entry.type);
    if (a20_handle_lookup_ref_internal(receiver, reserved[1],
                                       A20_OBJ_PIPE_ENDPOINT, 0,
                                       &entry) < 0 ||
        entry.object != wr) {
        stage = "commit-file1";
        goto out;
    }
    a20_object_release(entry.object, entry.type);
    ok = 1;

out:
    if (sender) {
        if (sh0 >= 0)
            (void)a20_handle_remove(sender, (a20_handle_t)sh0);
        if (sh1 >= 0)
            (void)a20_handle_remove(sender, (a20_handle_t)sh1);
        a20_ht_put_ref(sender);
    }
    if (receiver) {
        if (nreserved)
            a20_handle_abort_reserved(receiver, reserved, nreserved);
        a20_ht_put_ref(receiver);
    }
    if (rx)
        a20_channel_ep_release(rx);
    if (tx)
        a20_channel_ep_release(tx);
    if (rd && !rd_installed)
        vfs_put_file(rd);
    if (wr && !wr_installed)
        vfs_put_file(wr);
    if (ok) {
        printf("[RES-INFLIGHT] PASS\n");
        return 0;
    }
    printf("[RES-INFLIGHT] FAIL %s\n", stage);
    return -1;
}

/* Exec-style teardown destroys the sender's handle table and then the
 * receiver endpoint.  The queued message's handle reference must be released
 * exactly once on each path; a retained test reference observes the drop. */
static int res_exec_cleanup_once(void)
{
    a20_channel_ep_t *tx = NULL;
    a20_channel_ep_t *rx = NULL;
    struct a20_ht_internal *sender = NULL;
    vfile_t *rd = NULL;
    vfile_t *wr = NULL;
    int64_t sh0 = -1;
    int rd_installed = 0;
    int ok = 0;
    const char *stage = "setup";

    tx = a20_channel_create(0, NULL);
    if (!tx)
        goto out;
    rx = tx->peer;
    sender = a20_ht_create();
    if (!sender)
        goto out;
    if (pipe_create_vfiles(&rd, &wr, O_NONBLOCK) < 0)
        goto out;
    vfile_get(rd); /* independent observer reference */
    sh0 = a20_handle_install(sender, rd, A20_OBJ_PIPE_ENDPOINT,
                             A20_RIGHT_READ | A20_RIGHT_DUP |
                             A20_RIGHT_TRANSFER);
    if (sh0 < 0)
        goto out;
    rd_installed = 1;
    a20_ch_handle_info_t info = {0};
    info.object = rd;
    info.type = A20_OBJ_PIPE_ENDPOINT;
    info.transfer_rights = A20_RIGHT_READ | A20_RIGHT_DUP |
                           A20_RIGHT_TRANSFER;
    stage = "send";
    if (a20_channel_send(tx, "x", 1, &info, 1, NULL, 0) < 0)
        goto out;

    /* Sender exec: retire the old handle table while the message owns a
     * reference to the transferred object. */
    stage = "sender-exec";
    a20_ht_put_ref(sender);
    sender = NULL;
    sh0 = -1;

    /* Receiver exec/close: retiring the endpoint frees the queued message
     * and its transferred reference. */
    stage = "receiver-close";
    a20_channel_ep_release(rx);
    rx = NULL;
    a20_channel_ep_release(tx);
    tx = NULL;
    if (vfile_ref_read(rd) != 1) {
        stage = "message-ref";
        goto out;
    }
    ok = 1;

out:
    if (sender) {
        if (sh0 >= 0)
            (void)a20_handle_remove(sender, (a20_handle_t)sh0);
        a20_ht_put_ref(sender);
    }
    if (rx)
        a20_channel_ep_release(rx);
    if (tx)
        a20_channel_ep_release(tx);
    if (rd) {
        vfs_put_file(rd);
        if (!rd_installed)
            vfs_put_file(rd);
    }
    if (wr)
        vfs_put_file(wr);
    if (ok) {
        printf("[RES-EXEC-CLEAN] PASS\n");
        return 0;
    }
    printf("[RES-EXEC-CLEAN] FAIL %s\n", stage);
    return -1;
}

void a20_eventpoll_capacity_test_run(void)
{
    const char *stage = "quota";
    int epfd = -1;
    int rfd[17];
    vfile_t *wr[17];
    int nfds = 0;
    int ok = 0;
    for (int i = 0; i < 17; i++) {
        rfd[i] = -1;
        wr[i] = NULL;
    }

    epfd = eventpoll_create_quota(0, 4);
    if (epfd < 0)
        goto out;
    uint32_t cap = 0, quota = 0;
    if (eventpoll_test_query(epfd, &cap, &quota) < 0 ||
        cap != 4 || quota != 4)
        goto out;
    for (int i = 0; i < 5; i++) {
        vfile_t *rd = NULL, *w = NULL;
        if (pipe_create_vfiles(&rd, &w, O_NONBLOCK) < 0)
            goto out;
        int fd = fdtable_install_current_vfile(rd, 0);
        if (fd < 0) {
            vfs_put_file(rd);
            vfs_put_file(w);
            goto out;
        }
        rfd[i] = fd;
        wr[i] = w;
        nfds = i + 1;
        int r = eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd, EPOLLIN, i);
        if (i < 4 && r != 0)
            goto out;
        if (i == 4 && r != -ENOSPC)
            goto out;
    }
    if (eventpoll_test_query(epfd, &cap, &quota) < 0 ||
        cap != 4 || quota != 4)
        goto out;
    printf("[RES-EPOLL-CAP] PASS capacity=4 quota=4\n");

    for (int i = 0; i < nfds; i++) {
        if (rfd[i] >= 0) {
            fdtable_close_current(rfd[i]);
            rfd[i] = -1;
        }
        if (wr[i]) {
            vfs_put_file(wr[i]);
            wr[i] = NULL;
        }
    }
    fdtable_close_current(epfd);
    epfd = -1;
    nfds = 0;

    stage = "growth";
    epfd = eventpoll_create_quota(0, 64);
    if (epfd < 0)
        goto out;
    if (eventpoll_test_query(epfd, &cap, &quota) < 0 ||
        cap != 16 || quota != 64)
        goto out;
    for (int i = 0; i < 17; i++) {
        vfile_t *rd = NULL, *w = NULL;
        if (pipe_create_vfiles(&rd, &w, O_NONBLOCK) < 0)
            goto out;
        int fd = fdtable_install_current_vfile(rd, 0);
        if (fd < 0) {
            vfs_put_file(rd);
            vfs_put_file(w);
            goto out;
        }
        rfd[i] = fd;
        wr[i] = w;
        nfds = i + 1;
        if (i == 16) {
            eventpoll_test_set_grow_fail(1);
            if (eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd, EPOLLIN, i) != -ENOMEM) {
                eventpoll_test_set_grow_fail(0);
                stage = "grow-fail";
                goto out;
            }
            eventpoll_test_set_grow_fail(0);
            if (eventpoll_test_query(epfd, &cap, &quota) < 0 ||
                cap != 16 || quota != 64) {
                stage = "grow-cap";
                goto out;
            }
            if (eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd, EPOLLIN, i) != 0) {
                stage = "grow-retry";
                goto out;
            }
        } else if (eventpoll_ctl(epfd, EPOLL_CTL_ADD, fd, EPOLLIN, i) != 0) {
            goto out;
        }
    }
    if (eventpoll_test_query(epfd, &cap, &quota) < 0 ||
        cap != 32 || quota != 64) {
        stage = "grown";
        goto out;
    }
    printf("[RES-EPOLL-MEM] PASS capacity=32 quota=64 grow_fail=ENOMEM\n");
    ok = 1;

out:
    eventpoll_test_set_grow_fail(0);
    for (int i = 0; i < 17; i++) {
        if (rfd[i] >= 0)
            fdtable_close_current(rfd[i]);
        if (wr[i])
            vfs_put_file(wr[i]);
    }
    if (epfd >= 0)
        fdtable_close_current(epfd);
    if (!ok)
        printf("[RES-EPOLL-CAP] FAIL %s\n", stage);
}

#ifdef CONFIG_FDTABLE_CHUNKED
static int chunk_seed(task_t *t, vfile_t **base, const char *path)
{
    vfile_t *vf = NULL;
    if (vfs_open_ref(NULL, path, O_CREAT | O_RDWR | O_TRUNC, 0644, 0,
                     &vf) < 0)
        return -1;
    int fd = fdtable_install_vfile(t, vf, 0);
    if (fd < 0) {
        vfs_put_file(vf);
        return -1;
    }
    *base = fdtable_get_file_ref(t, fd, NULL);
    return *base ? fd : -1;
}

void a20_server_chunk_test_run(void)
{
    const char *path = "/dual_abi_chunk_probe";
    const char *stage = "high";
    task_t *t = NULL;
    vfile_t *base = NULL;
    int seedfd = -1;
    int ok = 0;
    vfs_unlink(path);

    t = kcalloc(1, sizeof(*t));
    if (!t)
        goto out;
    a20_dual_abi_share_test_task_init(t, 3401);
    fdtable_init(t);
    seedfd = chunk_seed(t, &base, path);
    if (seedfd < 0)
        goto out;
    if (fdtable_dup_to(t, seedfd, 100000, 0) < 0)
        goto out;
    if (fdtable_get(t, 100000) != 100000 ||
        fdtable_get_cloexec(t, 100000) != 0)
        goto out;
    int next_fd = -1;
    vfile_t *next_vf = NULL;
    if (fdtable_next_open(t, 100000, &next_fd, &next_vf) != 1 ||
        next_fd != 100000 || !next_vf)
        goto out;
    vfs_put_file(next_vf);
    if (fdtable_close(t, 100000) < 0 || fdtable_get(t, 100000) != -EBADF)
        goto out;
    printf("[SERVER-CHUNK-HIGH] PASS fd=100000\n");
    vfs_put_file(base);
    base = NULL;
    fdtable_release_files(t);
    kfree(t);
    t = NULL;

    stage = "dense";
    t = kcalloc(1, sizeof(*t));
    if (!t)
        goto out;
    a20_dual_abi_share_test_task_init(t, 3402);
    fdtable_init(t);
    seedfd = chunk_seed(t, &base, path);
    if (seedfd < 0)
        goto out;
    for (int i = 0; i < 5000; i++) {
        vfile_get(base);
        int nfd = fdtable_install_vfile(t, base, 0);
        if (nfd < 0) {
            vfs_put_file(base);
            base = NULL;
            goto out;
        }
    }
    files_struct_t *files = (files_struct_t *)t->files;
    if (!files || slot_arena_used(&files->high) != 908 ||
        fdtable_get(t, 4096) != 4096 || fdtable_get(t, 5003) != 5003)
        goto out;
    printf("[SERVER-CHUNK-DENSE] PASS fds=5004 high=908\n");
    vfs_put_file(base);
    base = NULL;
    fdtable_release_files(t);
    kfree(t);
    t = NULL;

    stage = "memory";
    t = kcalloc(1, sizeof(*t));
    if (!t)
        goto out;
    a20_dual_abi_share_test_task_init(t, 3403);
    fdtable_init(t);
    seedfd = chunk_seed(t, &base, path);
    if (seedfd < 0)
        goto out;
    fdtable_test_set_chunk_fail(1);
    int rc = fdtable_dup_to(t, seedfd, 5000, 0);
    fdtable_test_set_chunk_fail(0);
    if (rc != -ENOMEM || fdtable_get(t, 5000) != -EBADF)
        goto out;
    if (fdtable_dup_to(t, seedfd, 5000, 0) < 0 ||
        fdtable_get(t, 5000) != 5000)
        goto out;
    printf("[SERVER-CHUNK-MEM] PASS grow_fail=ENOMEM\n");
    ok = 1;

out:
    fdtable_test_set_chunk_fail(0);
    if (base)
        vfs_put_file(base);
    if (t) {
        fdtable_release_files(t);
        kfree(t);
    }
    vfs_unlink(path);
    if (!ok)
        printf("[SERVER-CHUNK] FAIL %s\n", stage);
}
#endif

void a20_resource_ext_test_run(void)
{
    int ok = 1;
    ok &= res_domain_once() == 0;
    ok &= res_batch_once() == 0;
    ok &= res_share_once() == 0;
    ok &= res_inflight_once() == 0;
    ok &= res_exec_cleanup_once() == 0;
    if (!ok)
        printf("[RES-EXT] FAIL\n");
}

/*
 * Reverse quota isolation: with the Native capability quota at zero, a
 * Native handle publication must fail while the Linux fd table can still
 * allocate a descriptor.  The two tables share no capacity state.
 */
void a20_quota_isolation_test_run(void)
{
    task_t *cur = proc_current();
    int ok = 0;
    const char *stage = "task";
    struct a20_ht_internal *ht = NULL;
    int owned_ht = 0;
    uint32_t saved_quota = 0;

    if (!cur)
        goto out;

    stage = "table";
    ht = task_get_a20_ht(cur);
    if (!ht) {
        ht = a20_ht_create();
        if (!ht)
            goto out;
        cur->a20_ht = ht;
        owned_ht = 1;
    }

    saved_quota = a20_ht_get_quota(ht);
    if (a20_ht_set_quota(ht, 0) < 0) {
        stage = "quota";
        goto restore;
    }

    stage = "native-open";
    vfile_t *vf = NULL;
    if (vfs_open_ref(NULL, "/", O_RDONLY, 0, 0, &vf) < 0)
        goto restore;
    int64_t h = a20_handle_install(ht, vf, A20_OBJ_DIRECTORY,
                                   A20_RIGHT_READ | A20_RIGHT_STAT |
                                       A20_RIGHT_DUP);
    if (h >= 0) {
        /* Install consumed the reference; removal releases it. */
        a20_handle_remove(ht, (a20_handle_t)h);
        stage = "native-not-blocked";
        goto restore;
    }
    vfs_put_file(vf);

    stage = "linux-fd";
    int fd = vfs_open("/", O_RDONLY, 0);
    if (fd < 0)
        goto restore;
    vfs_close(fd);
    ok = 1;

restore:
    a20_ht_set_quota(ht, saved_quota);
    if (owned_ht) {
        cur->a20_ht = NULL;
        a20_ht_put_ref(ht);
    }

out:
    if (ok)
        printf("[QUOTA-ISOLATION] PASS\n");
    else
        printf("[QUOTA-ISOLATION] FAIL %s\n", stage);
}
#else

void a20_resource_accounting_test_run(void) {}
void a20_resource_ext_test_run(void) {}
void a20_eventpoll_capacity_test_run(void) {}
void a20_quota_isolation_test_run(void) {}

#endif
