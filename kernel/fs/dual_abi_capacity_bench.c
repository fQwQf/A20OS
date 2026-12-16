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

typedef struct a100k_ctx {
    const char *stage;
    task_t *cur;
    vfile_t **rd;
    vfile_t **wr;
    int *base_fds;
    int *linux_fds;
    a20_eventq_t **queues;
    struct eventpoll_event *wait_out;
    uint64_t *linux_samples;
    uint64_t *native_samples;
    uint64_t *native_wait_samples;
    a20_eventq_t *singleq;
    a20_pending_event_t *sq_out;
    uint8_t *sq_seen;
    uint64_t *sq_samples;
    char *sq_keys;
    int epfd;
    int targets;
    int linux_fd_count;
    int queue_count;
    uint64_t freq;
    size_t free_before, free_after_fds, free_after_epoll, free_after_native;
    slab_stats_t slab_before, slab_after_fds, slab_after_epoll, slab_after_native;
    uint64_t linux_reg_ticks, native_reg_ticks;
    uint64_t resize_bytes;
    uint32_t resize_count, epoll_capacity, epoll_quota;
} a100k_ctx_t;

static int a100k_setup_targets(a100k_ctx_t *c)
{
    c->stage = "targets";
    for (int i = 0; i < BENCH_TARGETS; i++) {
        int rc = pipe_create_vfiles(&c->rd[i], &c->wr[i], O_NONBLOCK);
        if (rc < 0) {
            printf("[A100K-SETUP] pipe-fail i=%d rc=%d\n", i, rc);
            return -1;
        }
        c->targets++;
        vfile_get(c->rd[i]);
        int fd = fdtable_install_current_vfile(c->rd[i], 0);
        if (fd < 0) {
            printf("[A100K-SETUP] install-fail i=%d rc=%d nofile=%llu max=%d\n",
                   i, fd, (unsigned long long)c->cur->limits.nofile, MAX_FILES);
            vfs_put_file(c->rd[i]);
            return -1;
        }
        c->base_fds[i] = fd;
        c->linux_fds[c->linux_fd_count++] = fd;
        for (int j = 1; j < BENCH_ALIASES; j++) {
            fd = fdtable_dup_current(c->base_fds[i], 0, 0);
            if (fd < 0) {
                printf("[A100K-SETUP] dup-fail i=%d j=%d rc=%d base=%d\n",
                       i, j, fd, c->base_fds[i]);
                return -1;
            }
            c->linux_fds[c->linux_fd_count++] = fd;
        }
    }
    printf("[A100K-STAGE] targets done fds=%d\n", c->linux_fd_count);
    slab_get_stats(&c->slab_after_fds);
    c->free_after_fds = pfa_free_count();
    return 0;
}

static int a100k_register_dual(a100k_ctx_t *c, size_t *linux_sc, size_t *native_sc)
{
    printf("[A100K-STAGE] epoll-create\n");
    c->stage = "epoll-create";
    c->epfd = eventpoll_create_quota(0, BENCH_LINUX_REGS);
    if (c->epfd < 0) return -1;

    c->stage = "epoll-add";
    eventpoll_bench_reset_resize();
    size_t stride = BENCH_LINUX_REGS / BENCH_SAMPLE_MAX;
    if (!stride) stride = 1;
    uint64_t reg_start = timer_get_ticks();
    for (int i = 0; i < BENCH_LINUX_REGS; i++) {
        uint64_t op_start = timer_get_ticks();
        int res = eventpoll_ctl(c->epfd, EPOLL_CTL_ADD, c->linux_fds[i], EPOLLIN, (uint64_t)i);
        uint64_t elapsed = timer_get_ticks() - op_start;
        if (res != 0) return -1;
        if (((size_t)i % stride) == 0 && *linux_sc < BENCH_SAMPLE_MAX)
            c->linux_samples[(*linux_sc)++] = elapsed;
    }
    c->linux_reg_ticks = timer_get_ticks() - reg_start;
    eventpoll_bench_query_resize(&c->resize_bytes, &c->resize_count);
    if (eventpoll_test_query(c->epfd, &c->epoll_capacity, &c->epoll_quota) < 0)
        return -1;
    printf("[A100K-STAGE] epoll-add done\n");
    slab_get_stats(&c->slab_after_epoll);
    c->free_after_epoll = pfa_free_count();

    printf("[A100K-STAGE] eventq-create\n");
    c->stage = "eventq-create";
    for (int q = 0; q < BENCH_QUEUES; q++) {
        c->queues[q] = a20_eventq_create(1);
        if (!c->queues[q]) return -1;
        c->queue_count++;
    }
    c->stage = "eventq-watch";
    stride = BENCH_NATIVE_WATCH / BENCH_SAMPLE_MAX;
    if (!stride) stride = 1;
    uint64_t native_start = timer_get_ticks();
    int watch_index = 0;
    for (int q = 0; q < BENCH_QUEUES; q++) {
        for (int i = 0; i < BENCH_TARGETS; i++, watch_index++) {
            uint64_t op_start = timer_get_ticks();
            int64_t res = a20_eventq_watch(
                c->queues[q], (a20_handle_t)(0x100000u + (uint32_t)i), c->rd[i],
                A20_OBJ_PIPE_ENDPOINT, A20_EVENT_MASK(A20_EVENT_READABLE), (uint64_t)i, 0);
            uint64_t elapsed = timer_get_ticks() - op_start;
            if (res < 0) return -1;
            if (((size_t)watch_index % stride) == 0 && *native_sc < BENCH_SAMPLE_MAX)
                c->native_samples[(*native_sc)++] = elapsed;
        }
    }
    c->native_reg_ticks = timer_get_ticks() - native_start;
    printf("[A100K-STAGE] eventq-watch done\n");
    slab_get_stats(&c->slab_after_native);
    c->free_after_native = pfa_free_count();
    return 0;
}

static int a100k_trigger_and_wait_dual(a100k_ctx_t *c, size_t linux_sc, size_t native_sc)
{
    c->stage = "trigger";
    uint64_t trigger_start = timer_get_ticks();
    for (int i = 0; i < BENCH_READY_TARGETS; i++)
        if (vfs_write_file(c->wr[i], "x", 1) != 1) return -1;
    uint64_t trigger_ns = bench_ticks_to_ns(timer_get_ticks() - trigger_start, c->freq);

    c->stage = "linux-wait";
    uint64_t linux_wait_ticks[BENCH_LINUX_WAITS] = {0};
    int linux_ready = 0;
    for (int i = 0; i < BENCH_LINUX_WAITS; i++) {
        uint64_t ws = timer_get_ticks();
        int ready = eventpoll_wait(c->epfd, c->wait_out, 2048, 0, NULL, 0);
        linux_wait_ticks[i] = timer_get_ticks() - ws;
        if (ready != BENCH_LINUX_READY) {
            printf("[A100K-LINUX] FAIL ready=%d expected=%d\n", ready, BENCH_LINUX_READY);
            return -1;
        }
        linux_ready = ready;
    }

    c->stage = "native-wait";
    int native_waits = 0, native_ready_total = 0;
    uint64_t native_wait_total_ticks = 0;
    for (int q = 0; q < BENCH_QUEUES; q++) {
        a20_pending_event_t events[BENCH_NATIVE_WAIT_CAP];
        memset(events, 0, sizeof(events));
        uint64_t ws = timer_get_ticks();
        int64_t ready = a20_eventq_wait(c->queues[q], events, BENCH_NATIVE_WAIT_CAP, 0);
        c->native_wait_samples[native_waits] = timer_get_ticks() - ws;
        native_wait_total_ticks += c->native_wait_samples[native_waits++];
        if (ready != BENCH_READY_TARGETS) {
            printf("[A100K-NATIVE] FAIL queue=%d ready=%lld expected=%d\n",
                   q, (long long)ready, BENCH_READY_TARGETS);
            return -1;
        }
        native_ready_total += (int)ready;
    }

    printf("[A100K-SETUP] targets=%d linux_regs=%d native_watches=%d queues=%d ready_regs=%d ready_bp=%d\n",
           c->targets, BENCH_LINUX_REGS, BENCH_NATIVE_WATCH, BENCH_QUEUES, BENCH_LINUX_READY, 100);
    bench_print_result("LINUX-REG", BENCH_LINUX_REGS, c->linux_reg_ticks, c->freq, c->linux_samples, linux_sc);
    bench_print_result("NATIVE-REG", BENCH_NATIVE_WATCH, c->native_reg_ticks, c->freq, c->native_samples, native_sc);

    bench_stats_t lw, nw;
    bench_compute_stats(linux_wait_ticks, BENCH_LINUX_WAITS, c->freq, &lw);
    bench_compute_stats(c->native_wait_samples, (size_t)native_waits, c->freq, &nw);
    uint64_t nw_ns = bench_ticks_to_ns(native_wait_total_ticks, c->freq);
    printf("[A100K-LINUX-WAIT] ready=%d scanned=%d samples=%d ns_mean=%llu p50_ub_ns=%llu p99_ub_ns=%llu events_per_sec=%llu\n",
           linux_ready, BENCH_LINUX_REGS, BENCH_LINUX_WAITS, (unsigned long long)lw.mean_ns,
           (unsigned long long)lw.p50_ub_ns, (unsigned long long)lw.p99_ub_ns,
           (unsigned long long)(lw.mean_ns ? (uint64_t)BENCH_LINUX_READY * 1000000000ULL / lw.mean_ns : 0));
    printf("[A100K-NATIVE-WAIT] ready=%d waits=%d scanned_per_wait=%d ns_total=%llu ns_mean=%llu p50_ub_ns=%llu p99_ub_ns=%llu events_per_sec=%llu\n",
           native_ready_total, native_waits, BENCH_TARGETS, (unsigned long long)nw_ns,
           (unsigned long long)(native_waits ? nw_ns / native_waits : 0),
           (unsigned long long)nw.p50_ub_ns, (unsigned long long)nw.p99_ub_ns,
           (unsigned long long)bench_rate((uint64_t)native_ready_total, native_wait_total_ticks, c->freq));

    uint64_t fd_bytes = bench_absdiff_pages(c->free_before, c->free_after_fds) * PAGE_SIZE;
    uint64_t ep_bytes = bench_absdiff_pages(c->free_after_fds, c->free_after_epoll) * PAGE_SIZE;
    uint64_t na_bytes = bench_absdiff_pages(c->free_after_epoll, c->free_after_native) * PAGE_SIZE;
    uint64_t slab_ep = c->slab_after_epoll.allocated_bytes >= c->slab_after_fds.allocated_bytes
        ? c->slab_after_epoll.allocated_bytes - c->slab_after_fds.allocated_bytes : 0;
    uint64_t slab_na = c->slab_after_native.allocated_bytes >= c->slab_after_epoll.allocated_bytes
        ? c->slab_after_native.allocated_bytes - c->slab_after_epoll.allocated_bytes : 0;
    printf("[A100K-MEM] fd_setup_bytes=%llu linux_epoll_bytes=%llu linux_epoll_bytes_per_1k=%llu "
           "native_eventq_bytes=%llu native_eventq_bytes_per_1k=%llu slab_epoll_delta=%llu slab_native_delta=%llu\n",
           (unsigned long long)fd_bytes, (unsigned long long)ep_bytes,
           (unsigned long long)(ep_bytes * 1000 / BENCH_LINUX_REGS), (unsigned long long)na_bytes,
           (unsigned long long)(na_bytes * 1000 / BENCH_NATIVE_WATCH),
           (unsigned long long)slab_ep, (unsigned long long)slab_na);
    printf("[A100K-RESIZE] resizes=%u copy_bytes=%llu capacity=%u quota=%u trigger_ns=%llu\n",
           c->resize_count, (unsigned long long)c->resize_bytes, c->epoll_capacity, c->epoll_quota,
           (unsigned long long)trigger_ns);
    printf("[A100K-DUAL] linux_ready_per_wait=%d native_ready_total=%d linux_wait_count=%d native_wait_count=%d\n",
           linux_ready, native_ready_total, BENCH_LINUX_WAITS, native_waits);
    return 0;
}

static int a100k_run_singleq(a100k_ctx_t *c)
{
    c->stage = "singleq";
    size_t free_before = pfa_free_count();
    c->singleq = a20_eventq_create(2048);
    if (!c->singleq) return -1;
    size_t sq_stride = 100000 / BENCH_SAMPLE_MAX;
    if (!sq_stride) sq_stride = 1;
    size_t sq_sc = 0;
    uint64_t sq_start = timer_get_ticks();
    for (int i = 0; i < 100000; i++) {
        uint64_t s = timer_get_ticks();
        int64_t r = a20_eventq_watch(
            c->singleq, (a20_handle_t)(0x500000u + (uint32_t)i),
            &c->sq_keys[(size_t)i * 64], A20_OBJ_CHANNEL_ENDPOINT,
            A20_EVENT_MASK(A20_EVENT_MESSAGE_READY), (uint64_t)i, 0);
        uint64_t elapsed = timer_get_ticks() - s;
        if (r < 0) return -1;
        if (((size_t)i % sq_stride) == 0 && sq_sc < BENCH_SAMPLE_MAX)
            c->sq_samples[sq_sc++] = elapsed;
    }
    uint64_t sq_reg_ticks = timer_get_ticks() - sq_start;
    size_t sq_free_after = pfa_free_count();
    for (int i = 0; i < 1000; i++)
        a20_event_notify(&c->sq_keys[(size_t)i * 64], A20_OBJ_CHANNEL_ENDPOINT,
                         A20_EVENT_MESSAGE_READY, (uint64_t)i, 0);
    uint64_t ws = timer_get_ticks();
    int64_t sq_got = a20_eventq_wait(c->singleq, c->sq_out, 1000, 0);
    uint64_t sq_wait_ticks = timer_get_ticks() - ws;
    if (sq_got != 1000) return -1;
    int sq_unique = 0;
    for (int i = 0; i < sq_got; i++) {
        uint64_t id = c->sq_out[i].user_data;
        if (id < 1000 && !c->sq_seen[id]) { c->sq_seen[id] = 1; sq_unique++; }
    }
    uint64_t sq_bytes = bench_absdiff_pages(free_before, sq_free_after) * PAGE_SIZE;
    bench_print_result("NATIVE-SINGLEQ-REG", 100000, sq_reg_ticks, c->freq, c->sq_samples, sq_sc);
    printf("[A100K-NATIVE-SINGLEQ-WAIT] ready=1000 got=%lld unique=%d ns_total=%llu events_per_sec=%llu\n",
           (long long)sq_got, sq_unique, (unsigned long long)bench_ticks_to_ns(sq_wait_ticks, c->freq),
           (unsigned long long)bench_rate((uint64_t)sq_got, sq_wait_ticks, c->freq));
    printf("[A100K-NATIVE-SINGLEQ-MEM] bytes=%llu bytes_per_1k=%llu\n",
           (unsigned long long)sq_bytes, (unsigned long long)(sq_bytes * 1000 / 100000));
    return sq_unique == 1000 ? 0 : -1;
}

static int a100k_run_native_handles(a100k_ctx_t *c)
{
    c->stage = "native-handles";
    struct a20_ht_internal *ht = a20_ht_create();
    if (!ht) return -1;
    int rc = -1;
    if (a20_ht_set_quota(ht, 100001) < 0) goto out;
    size_t free_before = pfa_free_count();
    uint64_t ht_start = timer_get_ticks();
    for (int i = 0; i < 100000; i++)
        if (a20_handle_install_task(ht, c->cur, A20_OBJ_TASK, A20_RIGHT_STAT) < 0) goto out;
    uint64_t ht_reg_ticks = timer_get_ticks() - ht_start;
    size_t ht_free_after = pfa_free_count();
    if (a20_handle_install_at_temporal_class(ht, 999999, c->cur, A20_OBJ_TASK, A20_RIGHT_STAT,
                                             0, 0, 0, 0, 0) < 0) goto out;
    a20_handle_entry_t high_entry;
    if (a20_handle_lookup_ref_internal(ht, 999999, A20_OBJ_TASK, A20_RIGHT_STAT, &high_entry) != A20_OK)
        goto out;
    a20_object_release(high_entry.object, high_entry.type);
    uint64_t rm_start = timer_get_ticks();
    for (uint32_t h = 0; h < 100000; h++)
        if (a20_handle_remove(ht, (a20_handle_t)h) < 0) goto out;
    if (a20_handle_remove(ht, 999999) < 0) goto out;
    uint64_t rm_ticks = timer_get_ticks() - rm_start;
    uint64_t reg_ns = bench_ticks_to_ns(ht_reg_ticks, c->freq);
    uint64_t mem_bytes = bench_absdiff_pages(free_before, ht_free_after) * PAGE_SIZE;
    printf("[A100K-NATIVE-HANDLE-REG] ops=100000 ns_total=%llu ns_mean=%llu ops_per_sec=%llu capacity=%u quota=%u\n",
           (unsigned long long)reg_ns, (unsigned long long)(reg_ns / 100000),
           (unsigned long long)bench_rate(100000, ht_reg_ticks, c->freq),
           (unsigned)a20_ht_capacity(ht), (unsigned)a20_ht_get_quota(ht));
    printf("[A100K-NATIVE-HANDLE-HIGH] slot=999999 lookup=1\n");
    printf("[A100K-NATIVE-HANDLE-CLEAN] removed=100001 used=%u drain_ns=%llu\n",
           (unsigned)a20_ht_used(ht), (unsigned long long)bench_ticks_to_ns(rm_ticks, c->freq));
    printf("[A100K-NATIVE-HANDLE-MEM] bytes=%llu bytes_per_1k=%llu\n",
           (unsigned long long)mem_bytes, (unsigned long long)(mem_bytes * 1000 / 100000));
    rc = 0;
out:
    a20_ht_put_ref(ht);
    return rc;
}

void a20_dual_abi_capacity_bench_run(void)
{
    task_t *cur = proc_current();
    if (!cur) {
        printf("[A100K-BENCH] FAIL no-task\n");
        return;
    }
    a100k_ctx_t c = { .stage = "alloc", .cur = cur, .epfd = -1, .freq = TICKS_PER_SEC };
    uint32_t saved_nofile = cur->limits.nofile;
    int ok = 0;

    c.rd = kcalloc(BENCH_TARGETS, sizeof(*c.rd));
    c.wr = kcalloc(BENCH_TARGETS, sizeof(*c.wr));
    c.base_fds = kcalloc(BENCH_TARGETS, sizeof(*c.base_fds));
    c.linux_fds = kcalloc(BENCH_LINUX_REGS, sizeof(*c.linux_fds));
    c.queues = kcalloc(BENCH_QUEUES, sizeof(*c.queues));
    c.wait_out = kcalloc(2048, sizeof(*c.wait_out));
    c.linux_samples = kcalloc(BENCH_SAMPLE_MAX, sizeof(*c.linux_samples));
    c.native_samples = kcalloc(BENCH_SAMPLE_MAX, sizeof(*c.native_samples));
    c.native_wait_samples = kcalloc(BENCH_QUEUES, sizeof(*c.native_wait_samples));
    c.sq_out = kcalloc(1000, sizeof(*c.sq_out));
    c.sq_seen = kcalloc(100000, sizeof(*c.sq_seen));
    c.sq_samples = kcalloc(BENCH_SAMPLE_MAX, sizeof(*c.sq_samples));
    c.sq_keys = kcalloc(100000, 64);
    if (!c.rd || !c.wr || !c.base_fds || !c.linux_fds || !c.queues || !c.wait_out ||
        !c.linux_samples || !c.native_samples || !c.native_wait_samples ||
        !c.sq_out || !c.sq_seen || !c.sq_samples || !c.sq_keys)
        goto out;

    printf("[A100K-STAGE] start targets=%d linux_regs=%d native_watches=%d\n",
           BENCH_TARGETS, BENCH_LINUX_REGS, BENCH_NATIVE_WATCH);
    cur->limits.nofile = MAX_FILES;
    slab_get_stats(&c.slab_before);
    c.free_before = pfa_free_count();

    size_t linux_sc = 0, native_sc = 0;
    if (a100k_setup_targets(&c) == 0 &&
        a100k_register_dual(&c, &linux_sc, &native_sc) == 0 &&
        a100k_trigger_and_wait_dual(&c, linux_sc, native_sc) == 0 &&
        a100k_run_singleq(&c) == 0 &&
        a100k_run_native_handles(&c) == 0) {
        printf("[A100K-BENCH] PASS\n");
        ok = 1;
    }

out:
    if (c.singleq) a20_eventq_release(c.singleq);
    for (int q = 0; c.queues && q < c.queue_count; q++)
        if (c.queues[q]) a20_eventq_release(c.queues[q]);
    if (c.epfd >= 0) fdtable_close_current(c.epfd);
    for (int i = 0; c.linux_fds && i < c.linux_fd_count; i++)
        fdtable_close_current(c.linux_fds[i]);
    for (int i = 0; c.rd && i < c.targets; i++)
        if (c.rd[i]) vfs_put_file(c.rd[i]);
    for (int i = 0; c.wr && i < c.targets; i++)
        if (c.wr[i]) vfs_put_file(c.wr[i]);
    kfree(c.rd); kfree(c.wr); kfree(c.base_fds); kfree(c.linux_fds);
    kfree(c.queues); kfree(c.wait_out); kfree(c.linux_samples);
    kfree(c.native_samples); kfree(c.native_wait_samples);
    kfree(c.sq_out); kfree(c.sq_seen); kfree(c.sq_samples); kfree(c.sq_keys);
    cur->limits.nofile = saved_nofile;
    if (!ok) printf("[A100K-BENCH] FAIL %s\n", c.stage);
}

#endif
