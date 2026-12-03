/*
 * Server capacity benchmark: 100k effective Linux epoll registrations, 100k
 * Native EventQ watches and both observing the same 1000 pipe endpoints.
 *
 * This is a kernel-internal benchmark.  It deliberately bypasses the syscall
 * and Native handle-table layers so the measurement isolates the shared
 * eventpoll/eventq structures and their resize, registration, scan and
 * delivery paths.  FD publication still goes through the real chunked fd
 * table; every watch target is a real vfile.
 *
 * The boot-time acceptance suite owns the user-visible ABI checks.  This
 * image is built only with DUAL_ABI_BENCH_100K=1 and prints one
 * [A100K-...] line per measured dimension.
 */
#if defined(CONFIG_DUAL_ABI_BENCH_100K) && defined(CONFIG_DUAL_ABI_WAIT_TEST) && \
    defined(CONFIG_FDTABLE_CHUNKED)

#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/fcntl.h"
#include "core/consts.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "mm/frame.h"
#include "fs/fdtable.h"
#include "fs/pipe.h"
#include "fs/eventpoll.h"
#include "fs/vfs.h"
#include "ipc/ipc.h"
#include "ipc/handle_table.h"
#include "proc/proc.h"

#define BENCH_TARGETS       1000
#define BENCH_ALIASES       100
#define BENCH_LINUX_REGS    (BENCH_TARGETS * BENCH_ALIASES)
#define BENCH_QUEUES        100
#define BENCH_NATIVE_WATCH  (BENCH_QUEUES * BENCH_TARGETS)
#define BENCH_READY_TARGETS 10
#define BENCH_LINUX_READY   (BENCH_READY_TARGETS * BENCH_ALIASES)
#define BENCH_NATIVE_READY  (BENCH_READY_TARGETS * BENCH_QUEUES)
#define BENCH_SAMPLE_MAX    4096
#define BENCH_LINUX_WAITS   5
#define BENCH_NATIVE_WAIT_CAP 16

static uint64_t bench_ticks_to_ns(uint64_t ticks, uint64_t freq)
{
    return freq ? ticks * 1000000000ULL / freq : 0;
}

static uint64_t bench_rate(uint64_t count, uint64_t ticks, uint64_t freq)
{
    return ticks ? count * freq / ticks : 0;
}

typedef struct bench_stats {
    uint64_t min_ns;
    uint64_t max_ns;
    uint64_t mean_ns;
    uint64_t p50_ub_ns;
    uint64_t p99_ub_ns;
} bench_stats_t;

static uint64_t bench_absdiff_pages(size_t before, size_t after)
{
    return before >= after ? before - after : after - before;
}

static unsigned bench_log2_bucket(uint64_t ns)
{
    if (ns == 0)
        return 0;
    unsigned bucket = 0;
    while (ns >>= 1)
        bucket++;
    return bucket;
}

static uint64_t bench_bucket_upper(unsigned bucket)
{
    if (bucket >= 63)
        return UINT64_MAX;
    return (1ULL << (bucket + 1)) - 1;
}

static void bench_compute_stats(const uint64_t *ticks, size_t count,
                                uint64_t freq, bench_stats_t *out)
{
    uint64_t buckets[64] = {0};
    uint64_t sum = 0;
    out->min_ns = UINT64_MAX;
    out->max_ns = 0;
    out->p50_ub_ns = 0;
    out->p99_ub_ns = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t ns = bench_ticks_to_ns(ticks[i], freq);
        if (ns < out->min_ns)
            out->min_ns = ns;
        if (ns > out->max_ns)
            out->max_ns = ns;
        sum += ns;
        buckets[bench_log2_bucket(ns)]++;
    }
    out->mean_ns = count ? sum / count : 0;
    if (!count)
        out->min_ns = 0;
    uint64_t target50 = (count * 50 + 99) / 100;
    uint64_t target99 = (count * 99 + 99) / 100;
    uint64_t cumulative = 0;
    for (unsigned i = 0; i < 64; i++) {
        cumulative += buckets[i];
        if (!out->p50_ub_ns && cumulative >= target50)
            out->p50_ub_ns = bench_bucket_upper(i);
        if (cumulative >= target99) {
            out->p99_ub_ns = bench_bucket_upper(i);
            break;
        }
    }
}

static void bench_print_result(const char *name, uint64_t ops,
                               uint64_t ticks, uint64_t freq,
                               uint64_t *samples, size_t sample_count)
{
    uint64_t total_ns = bench_ticks_to_ns(ticks, freq);
    uint64_t mean_ns = ops ? total_ns / ops : 0;
    bench_stats_t stats;
    bench_compute_stats(samples, sample_count, freq, &stats);
    printf("[A100K-%s] ops=%llu ns_total=%llu ns_mean=%llu p50_ub_ns=%llu "
           "p99_ub_ns=%llu sample_mean_ns=%llu sample_min_ns=%llu "
           "sample_max_ns=%llu samples=%d ops_per_sec=%llu\n",
           name, (unsigned long long)ops, (unsigned long long)total_ns,
           (unsigned long long)mean_ns,
           (unsigned long long)stats.p50_ub_ns,
           (unsigned long long)stats.p99_ub_ns,
           (unsigned long long)stats.mean_ns,
           (unsigned long long)stats.min_ns,
           (unsigned long long)stats.max_ns,
           (int)sample_count, (unsigned long long)bench_rate(ops, ticks, freq));
}

void a20_dual_abi_capacity_bench_run(void)
{
    const char *stage = "setup";
    task_t *cur = proc_current();
    vfile_t **rd = NULL;
    vfile_t **wr = NULL;
    int *base_fds = NULL;
    int *linux_fds = NULL;
    a20_eventq_t **queues = NULL;
    struct eventpoll_event *wait_out = NULL;
    uint64_t *linux_samples = NULL;
    uint64_t *native_samples = NULL;
    uint64_t *native_wait_samples = NULL;
    a20_eventq_t *singleq = NULL;
    struct a20_ht_internal *htbench = NULL;
    a20_pending_event_t *sq_out = NULL;
    uint8_t *sq_seen = NULL;
    uint64_t *sq_samples = NULL;
    char *sq_keys = NULL;
    int epfd = -1;
    int targets = 0;
    int linux_fd_count = 0;
    int queue_count = 0;
    int ok = 0;
    uint64_t freq = TICKS_PER_SEC;
    uint32_t saved_nofile = 0;
    size_t free_before, free_after_fds, free_after_epoll, free_after_native;
    slab_stats_t slab_before, slab_after_fds, slab_after_epoll, slab_after_native;
    uint64_t resize_bytes = 0;
    uint32_t resize_count = 0;
    uint32_t epoll_capacity = 0, epoll_quota = 0;
    uint64_t linux_reg_ticks = 0, native_reg_ticks = 0;
    uint64_t linux_wait_ticks[BENCH_LINUX_WAITS] = {0};
    uint64_t native_wait_total_ticks = 0;
    int linux_ready = 0;
    int native_ready_total = 0;
    uint64_t trigger_ns = 0;

    if (!cur) {
        printf("[A100K-BENCH] FAIL no-task\n");
        return;
    }

    rd = kcalloc(BENCH_TARGETS, sizeof(*rd));
    wr = kcalloc(BENCH_TARGETS, sizeof(*wr));
    base_fds = kcalloc(BENCH_TARGETS, sizeof(*base_fds));
    linux_fds = kcalloc(BENCH_LINUX_REGS, sizeof(*linux_fds));
    queues = kcalloc(BENCH_QUEUES, sizeof(*queues));
    wait_out = kcalloc(2048, sizeof(*wait_out));
    linux_samples = kcalloc(BENCH_SAMPLE_MAX, sizeof(*linux_samples));
    native_samples = kcalloc(BENCH_SAMPLE_MAX, sizeof(*native_samples));
    native_wait_samples = kcalloc(BENCH_QUEUES, sizeof(*native_wait_samples));
    sq_out = kcalloc(1000, sizeof(*sq_out));
    sq_seen = kcalloc(100000, sizeof(*sq_seen));
    sq_samples = kcalloc(BENCH_SAMPLE_MAX, sizeof(*sq_samples));
    sq_keys = kcalloc(100000, 64);
    if (!rd || !wr || !base_fds || !linux_fds || !queues || !wait_out ||
        !linux_samples || !native_samples || !native_wait_samples ||
        !sq_out || !sq_seen || !sq_samples || !sq_keys) {
        stage = "alloc";
        goto out;
    }

    printf("[A100K-STAGE] start targets=%d linux_regs=%d native_watches=%d\n",
           BENCH_TARGETS, BENCH_LINUX_REGS, BENCH_NATIVE_WATCH);
    saved_nofile = cur->limits.nofile;
    cur->limits.nofile = MAX_FILES;
    slab_get_stats(&slab_before);
    free_before = pfa_free_count();

    /* 1000 real pipe endpoints, 100 Linux descriptors per endpoint.  The
     * aliases share one open instance and therefore one readiness source while
     * remaining distinct (fd, identity) epoll registrations. */
    stage = "targets";
    for (int i = 0; i < BENCH_TARGETS; i++) {
        int rc = pipe_create_vfiles(&rd[i], &wr[i], O_NONBLOCK);
        if (rc < 0) {
            printf("[A100K-SETUP] pipe-fail i=%d rc=%d\n", i, rc);
            goto out;
        }
        targets++;
        vfile_get(rd[i]);
        int fd = fdtable_install_current_vfile(rd[i], 0);
        if (fd < 0) {
            printf("[A100K-SETUP] install-fail i=%d rc=%d nofile=%llu max=%d\n",
                   i, fd, (unsigned long long)cur->limits.nofile, MAX_FILES);
            vfs_put_file(rd[i]);
            goto out;
        }
        base_fds[i] = fd;
        linux_fds[linux_fd_count++] = fd;
        for (int j = 1; j < BENCH_ALIASES; j++) {
            fd = fdtable_dup_current(base_fds[i], 0, 0);
            if (fd < 0) {
                printf("[A100K-SETUP] dup-fail i=%d j=%d rc=%d base=%d\n",
                       i, j, fd, base_fds[i]);
                goto out;
            }
            linux_fds[linux_fd_count++] = fd;
        }
    }
    printf("[A100K-STAGE] targets done fds=%d\n", linux_fd_count);
    slab_get_stats(&slab_after_fds);
    free_after_fds = pfa_free_count();

    printf("[A100K-STAGE] epoll-create\n");
    stage = "epoll-create";
    epfd = eventpoll_create_quota(0, BENCH_LINUX_REGS);
    if (epfd < 0)
        goto out;

    stage = "epoll-add";
    eventpoll_bench_reset_resize();
    size_t sample_stride = BENCH_LINUX_REGS / BENCH_SAMPLE_MAX;
    if (sample_stride == 0)
        sample_stride = 1;
    size_t linux_sample_count = 0;
    uint64_t reg_start = timer_get_ticks();
    for (int i = 0; i < BENCH_LINUX_REGS; i++) {
        uint64_t op_start = timer_get_ticks();
        int result = eventpoll_ctl(epfd, EPOLL_CTL_ADD, linux_fds[i], EPOLLIN,
                                   (uint64_t)i);
        uint64_t elapsed = timer_get_ticks() - op_start;
        if (result != 0)
            goto out;
        if (((size_t)i % sample_stride) == 0 &&
            linux_sample_count < BENCH_SAMPLE_MAX)
            linux_samples[linux_sample_count++] = elapsed;
    }
    linux_reg_ticks = timer_get_ticks() - reg_start;
    eventpoll_bench_query_resize(&resize_bytes, &resize_count);
    if (eventpoll_test_query(epfd, &epoll_capacity, &epoll_quota) < 0)
        goto out;
    printf("[A100K-STAGE] epoll-add done\n");
    slab_get_stats(&slab_after_epoll);
    free_after_epoll = pfa_free_count();

    /* Native: 100 queues each watching all 1000 endpoints.  A queue can hold
     * many weak watches, so this is 100k effective EventQ registrations. */
    printf("[A100K-STAGE] eventq-create\n");
    stage = "eventq-create";
    for (int q = 0; q < BENCH_QUEUES; q++) {
        queues[q] = a20_eventq_create(1);
        if (!queues[q])
            goto out;
        queue_count++;
    }
    stage = "eventq-watch";
    sample_stride = BENCH_NATIVE_WATCH / BENCH_SAMPLE_MAX;
    if (sample_stride == 0)
        sample_stride = 1;
    size_t native_sample_count = 0;
    uint64_t native_start = timer_get_ticks();
    int watch_index = 0;
    for (int q = 0; q < BENCH_QUEUES; q++) {
        for (int i = 0; i < BENCH_TARGETS; i++, watch_index++) {
            uint64_t op_start = timer_get_ticks();
            int64_t result = a20_eventq_watch(
                queues[q], (a20_handle_t)(0x100000u + (uint32_t)i), rd[i],
                A20_OBJ_PIPE_ENDPOINT,
                A20_EVENT_MASK(A20_EVENT_READABLE), (uint64_t)i, 0);
            uint64_t elapsed = timer_get_ticks() - op_start;
            if (result < 0)
                goto out;
            if (((size_t)watch_index % sample_stride) == 0 &&
                native_sample_count < BENCH_SAMPLE_MAX)
                native_samples[native_sample_count++] = elapsed;
        }
    }
    native_reg_ticks = timer_get_ticks() - native_start;
    printf("[A100K-STAGE] eventq-watch done\n");
    slab_get_stats(&slab_after_native);
    free_after_native = pfa_free_count();

    /* Make exactly 1% of each side's registrations ready. */
    stage = "trigger";
    uint64_t trigger_start = timer_get_ticks();
    for (int i = 0; i < BENCH_READY_TARGETS; i++) {
        if (vfs_write_file(wr[i], "x", 1) != 1)
            goto out;
    }
    trigger_ns = bench_ticks_to_ns(timer_get_ticks() - trigger_start, freq);

    stage = "linux-wait";
    for (int i = 0; i < BENCH_LINUX_WAITS; i++) {
        uint64_t wait_start = timer_get_ticks();
        int ready = eventpoll_wait(epfd, wait_out, 2048, 0, NULL, 0);
        linux_wait_ticks[i] = timer_get_ticks() - wait_start;
        if (ready != BENCH_LINUX_READY) {
            printf("[A100K-LINUX] FAIL ready=%d expected=%d\n", ready,
                   BENCH_LINUX_READY);
            goto out;
        }
        linux_ready = ready;
    }

    stage = "native-wait";
    int native_waits = 0;
    for (int q = 0; q < BENCH_QUEUES; q++) {
        a20_pending_event_t events[BENCH_NATIVE_WAIT_CAP];
        memset(events, 0, sizeof(events));
        uint64_t wait_start = timer_get_ticks();
        int64_t ready = a20_eventq_wait(queues[q], events,
                                        BENCH_NATIVE_WAIT_CAP, 0);
        native_wait_samples[native_waits] = timer_get_ticks() - wait_start;
        native_waits++;
        if (ready != BENCH_READY_TARGETS) {
            printf("[A100K-NATIVE] FAIL queue=%d ready=%lld expected=%d\n",
                   q, (long long)ready, BENCH_READY_TARGETS);
            goto out;
        }
        native_ready_total += (int)ready;
    }
    native_wait_total_ticks = 0;
    for (int q = 0; q < native_waits; q++)
        native_wait_total_ticks += native_wait_samples[q];

    printf("[A100K-SETUP] targets=%d linux_regs=%d native_watches=%d "
           "queues=%d ready_regs=%d ready_bp=%d\n",
           targets, BENCH_LINUX_REGS, BENCH_NATIVE_WATCH, BENCH_QUEUES,
           BENCH_LINUX_READY, 100);
    bench_print_result("LINUX-REG", BENCH_LINUX_REGS, linux_reg_ticks, freq,
                       linux_samples, linux_sample_count);
    bench_print_result("NATIVE-REG", BENCH_NATIVE_WATCH, native_reg_ticks, freq,
                       native_samples, native_sample_count);
    bench_stats_t linux_wait_stats;
    bench_compute_stats(linux_wait_ticks, BENCH_LINUX_WAITS, freq,
                        &linux_wait_stats);
    printf("[A100K-LINUX-WAIT] ready=%d scanned=%d samples=%d ns_mean=%llu "
           "p50_ub_ns=%llu p99_ub_ns=%llu events_per_sec=%llu\n",
           linux_ready, BENCH_LINUX_REGS, BENCH_LINUX_WAITS,
           (unsigned long long)linux_wait_stats.mean_ns,
           (unsigned long long)linux_wait_stats.p50_ub_ns,
           (unsigned long long)linux_wait_stats.p99_ub_ns,
           (unsigned long long)(linux_wait_stats.mean_ns ?
               (uint64_t)BENCH_LINUX_READY * 1000000000ULL /
               linux_wait_stats.mean_ns : 0));
    bench_stats_t native_wait_stats;
    bench_compute_stats(native_wait_samples, (size_t)native_waits, freq,
                        &native_wait_stats);
    uint64_t native_wait_ns = bench_ticks_to_ns(native_wait_total_ticks, freq);
    printf("[A100K-NATIVE-WAIT] ready=%d waits=%d scanned_per_wait=%d "
           "ns_total=%llu ns_mean=%llu p50_ub_ns=%llu p99_ub_ns=%llu "
           "events_per_sec=%llu\n",
           native_ready_total, native_waits, BENCH_TARGETS,
           (unsigned long long)native_wait_ns,
           (unsigned long long)(native_waits ? native_wait_ns / native_waits : 0),
           (unsigned long long)native_wait_stats.p50_ub_ns,
           (unsigned long long)native_wait_stats.p99_ub_ns,
           (unsigned long long)bench_rate((uint64_t)native_ready_total,
                                          native_wait_total_ticks, freq));

    uint64_t fd_bytes = bench_absdiff_pages(free_before, free_after_fds) *
                        PAGE_SIZE;
    uint64_t epoll_bytes = bench_absdiff_pages(free_after_fds,
                                               free_after_epoll) * PAGE_SIZE;
    uint64_t native_bytes = bench_absdiff_pages(free_after_epoll,
                                                free_after_native) * PAGE_SIZE;
    printf("[A100K-MEM] fd_setup_bytes=%llu linux_epoll_bytes=%llu "
           "linux_epoll_bytes_per_1k=%llu native_eventq_bytes=%llu "
           "native_eventq_bytes_per_1k=%llu slab_epoll_delta=%llu "
           "slab_native_delta=%llu\n",
           (unsigned long long)fd_bytes,
           (unsigned long long)epoll_bytes,
           (unsigned long long)(epoll_bytes * 1000 / BENCH_LINUX_REGS),
           (unsigned long long)native_bytes,
           (unsigned long long)(native_bytes * 1000 / BENCH_NATIVE_WATCH),
           (unsigned long long)(slab_after_epoll.allocated_bytes >=
                                slab_after_fds.allocated_bytes ?
                                slab_after_epoll.allocated_bytes -
                                slab_after_fds.allocated_bytes : 0),
           (unsigned long long)(slab_after_native.allocated_bytes >=
                                slab_after_epoll.allocated_bytes ?
                                slab_after_native.allocated_bytes -
                                slab_after_epoll.allocated_bytes : 0));
    printf("[A100K-RESIZE] resizes=%u copy_bytes=%llu capacity=%u quota=%u "
           "trigger_ns=%llu\n", resize_count,
           (unsigned long long)resize_bytes, epoll_capacity, epoll_quota,
           (unsigned long long)trigger_ns);
    printf("[A100K-DUAL] linux_ready_per_wait=%d native_ready_total=%d "
           "linux_wait_count=%d native_wait_count=%d\n",
           linux_ready, native_ready_total, BENCH_LINUX_WAITS, native_waits);

    /* Single EventQ: 100k distinct push-only watches.  The synthetic object
     * keys are ordinary allocated memory and are never dereferenced by the
     * EventQ; this isolates the one-queue watch registry/ring from the handle
     * table ceiling. */
    stage = "singleq";
    free_before = pfa_free_count();
    singleq = a20_eventq_create(2048);
    if (!singleq)
        goto out;
    size_t sq_stride = 100000 / BENCH_SAMPLE_MAX;
    if (sq_stride == 0) sq_stride = 1;
    size_t sq_sample_count = 0;
    uint64_t sq_start = timer_get_ticks();
    for (int i = 0; i < 100000; i++) {
        uint64_t s = timer_get_ticks();
        int64_t r = a20_eventq_watch(
            singleq, (a20_handle_t)(0x500000u + (uint32_t)i),
            &sq_keys[(size_t)i * 64], A20_OBJ_CHANNEL_ENDPOINT,
            A20_EVENT_MASK(A20_EVENT_MESSAGE_READY), (uint64_t)i, 0);
        uint64_t elapsed = timer_get_ticks() - s;
        if (r < 0)
            goto out;
        if (((size_t)i % sq_stride) == 0 && sq_sample_count < BENCH_SAMPLE_MAX)
            sq_samples[sq_sample_count++] = elapsed;
    }
    uint64_t sq_reg_ticks = timer_get_ticks() - sq_start;
    size_t sq_free_after = pfa_free_count();
    for (int i = 0; i < 1000; i++) {
        a20_event_notify(&sq_keys[(size_t)i * 64], A20_OBJ_CHANNEL_ENDPOINT,
                         A20_EVENT_MESSAGE_READY, (uint64_t)i, 0);
    }
    uint64_t sq_wait_start = timer_get_ticks();
    int64_t sq_got = a20_eventq_wait(singleq, sq_out, 1000, 0);
    uint64_t sq_wait_ticks = timer_get_ticks() - sq_wait_start;
    if (sq_got != 1000)
        goto out;
    int sq_unique = 0;
    for (int i = 0; i < sq_got; i++) {
        uint64_t id = sq_out[i].user_data;
        if (id >= 1000 || sq_seen[id])
            continue;
        sq_seen[id] = 1;
        sq_unique++;
    }
    bench_print_result("NATIVE-SINGLEQ-REG", 100000, sq_reg_ticks, freq,
                       sq_samples, sq_sample_count);
    printf("[A100K-NATIVE-SINGLEQ-WAIT] ready=1000 got=%lld unique=%d "
           "ns_total=%llu events_per_sec=%llu\n",
           (long long)sq_got, sq_unique,
           (unsigned long long)bench_ticks_to_ns(sq_wait_ticks, freq),
           (unsigned long long)bench_rate((uint64_t)sq_got, sq_wait_ticks, freq));
    printf("[A100K-NATIVE-SINGLEQ-MEM] bytes=%llu bytes_per_1k=%llu\n",
           (unsigned long long)(bench_absdiff_pages(free_before, sq_free_after) *
                                PAGE_SIZE),
           (unsigned long long)(bench_absdiff_pages(free_before, sq_free_after) *
                                PAGE_SIZE * 1000 / 100000));
    if (sq_unique != 1000)
        goto out;

    /* Native chunked handle table: 100k live handles plus one sparse high
     * slot.  This is the counterpart of the Linux 100k fd table run and the
     * only benchmark that actually exercises the handle table at scale; the
     * EventQ phases above intentionally bypass handles. */
    stage = "native-handles";
    htbench = a20_ht_create();
    if (!htbench)
        goto out;
    if (a20_ht_set_quota(htbench, 100001) < 0)
        goto out;
    free_before = pfa_free_count();
    uint64_t ht_start = timer_get_ticks();
    for (int i = 0; i < 100000; i++) {
        int64_t h = a20_handle_install_task(htbench, cur, A20_OBJ_TASK,
                                            A20_RIGHT_STAT);
        if (h < 0)
            goto out;
    }
    uint64_t ht_reg_ticks = timer_get_ticks() - ht_start;
    size_t ht_free_after = pfa_free_count();
    int64_t high = a20_handle_install_at_temporal_class(
        htbench, 999999, cur, A20_OBJ_TASK, A20_RIGHT_STAT, 0, 0, 0, 0, 0);
    if (high < 0)
        goto out;
    a20_handle_entry_t high_entry;
    int high_ok = a20_handle_lookup_ref_internal(
        htbench, 999999, A20_OBJ_TASK, A20_RIGHT_STAT, &high_entry) == A20_OK;
    if (high_ok)
        a20_object_release(high_entry.object, high_entry.type);
    if (!high_ok)
        goto out;
    uint64_t ht_remove_start = timer_get_ticks();
    for (uint32_t h = 0; h < 100000; h++) {
        if (a20_handle_remove(htbench, (a20_handle_t)h) < 0)
            goto out;
    }
    if (a20_handle_remove(htbench, 999999) < 0)
        goto out;
    uint64_t ht_remove_ticks = timer_get_ticks() - ht_remove_start;
    printf("[A100K-NATIVE-HANDLE-REG] ops=100000 ns_total=%llu ns_mean=%llu "
           "ops_per_sec=%llu capacity=%u quota=%u\n",
           (unsigned long long)bench_ticks_to_ns(ht_reg_ticks, freq),
           (unsigned long long)(bench_ticks_to_ns(ht_reg_ticks, freq) / 100000),
           (unsigned long long)bench_rate(100000, ht_reg_ticks, freq),
           (unsigned)a20_ht_capacity(htbench),
           (unsigned)a20_ht_get_quota(htbench));
    printf("[A100K-NATIVE-HANDLE-HIGH] slot=999999 lookup=1\n");
    printf("[A100K-NATIVE-HANDLE-CLEAN] removed=100001 used=%u "
           "drain_ns=%llu\n", (unsigned)a20_ht_used(htbench),
           (unsigned long long)bench_ticks_to_ns(ht_remove_ticks, freq));
    printf("[A100K-NATIVE-HANDLE-MEM] bytes=%llu bytes_per_1k=%llu\n",
           (unsigned long long)(bench_absdiff_pages(free_before, ht_free_after) *
                                PAGE_SIZE),
           (unsigned long long)(bench_absdiff_pages(free_before, ht_free_after) *
                                PAGE_SIZE * 1000 / 100000));
    a20_ht_put_ref(htbench);
    htbench = NULL;

    printf("[A100K-BENCH] PASS\n");
    ok = 1;

out:
    if (htbench)
        a20_ht_put_ref(htbench);
    if (singleq)
        a20_eventq_release(singleq);
    if (queues) {
        for (int q = 0; q < queue_count; q++)
            if (queues[q])
                a20_eventq_release(queues[q]);
    }
    if (epfd >= 0)
        fdtable_close_current(epfd);
    if (linux_fds) {
        for (int i = 0; i < linux_fd_count; i++)
            fdtable_close_current(linux_fds[i]);
    }
    if (rd) {
        for (int i = 0; i < targets; i++)
            if (rd[i])
                vfs_put_file(rd[i]);
    }
    if (wr) {
        for (int i = 0; i < targets; i++)
            if (wr[i])
                vfs_put_file(wr[i]);
    }
    kfree(rd);
    kfree(wr);
    kfree(base_fds);
    kfree(linux_fds);
    kfree(queues);
    kfree(wait_out);
    kfree(linux_samples);
    kfree(native_samples);
    kfree(native_wait_samples);
    kfree(sq_out);
    kfree(sq_seen);
    kfree(sq_samples);
    kfree(sq_keys);
    if (cur)
        cur->limits.nofile = saved_nofile;
    if (!ok)
        printf("[A100K-BENCH] FAIL %s\n", stage);
}

#endif
