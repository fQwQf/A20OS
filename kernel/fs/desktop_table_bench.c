#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/consts.h"
#include "core/fcntl.h"
#include "core/timer.h"
#include "mm/slab.h"
#include "fs/fdtable.h"
#include "fs/vfs.h"
#include "proc/proc.h"

#if defined(CONFIG_DESKTOP_TABLE_BENCH) && !defined(CONFIG_MCU)

#define DESKTOP_BENCH_FILES 3000
#define DESKTOP_BENCH_LOOKUPS 6000
#define DESKTOP_BENCH_PATH "/desktop_table_probe"

static void desktop_bench_sort(uint64_t *values, size_t count)
{
    for (size_t gap = count / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < count; i++) {
            uint64_t value = values[i];
            size_t j = i;
            while (j >= gap && values[j - gap] > value) {
                values[j] = values[j - gap];
                j -= gap;
            }
            values[j] = value;
        }
    }
}

static uint64_t desktop_bench_percentile(const uint64_t *values, size_t count,
                                         unsigned percent)
{
    if (!count)
        return 0;
    size_t index = (count * percent + 99) / 100;
    if (index)
        index--;
    if (index >= count)
        index = count - 1;
    return values[index];
}

static uint64_t desktop_bench_ns(uint64_t ticks)
{
    uint64_t freq = TICKS_PER_SEC;
    return freq ? ticks * 1000000000ULL / freq : 0;
}

void a20_desktop_table_bench_run(void)
{
    task_t *task = kcalloc(1, sizeof(*task));
    vfile_t *base = NULL;
    int *fds = kcalloc(DESKTOP_BENCH_FILES, sizeof(*fds));
    uint64_t *install = kcalloc(DESKTOP_BENCH_FILES, sizeof(*install));
    uint64_t *lookup = kcalloc(DESKTOP_BENCH_LOOKUPS, sizeof(*lookup));
    uint64_t boundary[8] = {0};
    const char *stage = "alloc";
    int installed = 0;
    int ok = 0;

    if (!task || !fds || !install || !lookup)
        goto out;
    spin_init(&task->park_lock);
    task->pid = 3901;
    task->tgid = task->pid;
    task->limits.nofile = MAX_FILES;
    task->limits.nofile_max = MAX_FILES;
    fdtable_init(task);

    stage = "open";
    vfs_unlink(DESKTOP_BENCH_PATH);
    if (vfs_open_ref(NULL, DESKTOP_BENCH_PATH, O_CREAT | O_RDWR | O_TRUNC,
                     0644, 0, &base) < 0)
        goto out;

    stage = "install";
    uint64_t install_start = timer_get_ticks();
    for (int i = 0; i < DESKTOP_BENCH_FILES; i++) {
        vfile_get(base);
        uint64_t s = timer_get_ticks();
        int fd = fdtable_install_vfile(task, base, 0);
        uint64_t elapsed = timer_get_ticks() - s;
        if (fd < 0) {
            vfs_put_file(base);
            base = NULL;
            goto out;
        }
        fds[installed++] = fd;
        install[i] = elapsed;
        if (fd == 64) boundary[0] = elapsed;
        if (fd == 128) boundary[1] = elapsed;
        if (fd == 256) boundary[2] = elapsed;
        if (fd == 512) boundary[3] = elapsed;
        if (fd == 1024) boundary[4] = elapsed;
        if (fd == 2048) boundary[5] = elapsed;
        if (fd == 4096) boundary[6] = elapsed;
    }
    uint64_t install_total = timer_get_ticks() - install_start;
    files_struct_t *files = (files_struct_t *)task->files;
    uint64_t table_bytes = fdtable_bench_memory_bytes(task);
    uint64_t table_static = sizeof(files_struct_t);
    uint32_t capacity = files->capacity;

    stage = "lookup";
    uint64_t lookup_start = timer_get_ticks();
    for (int i = 0; i < DESKTOP_BENCH_LOOKUPS; i++) {
        int fd = fds[i % installed];
        uint64_t s = timer_get_ticks();
        vfile_t *vf = fdtable_get_file_ref(task, fd, NULL);
        uint64_t elapsed = timer_get_ticks() - s;
        if (!vf)
            goto out;
        vfs_put_file(vf);
        lookup[i] = elapsed;
    }
    uint64_t lookup_total = timer_get_ticks() - lookup_start;

    struct fdtable_bench_stats stats;
    fdtable_bench_query(task, &stats);
    desktop_bench_sort(install, installed);
    desktop_bench_sort(lookup, DESKTOP_BENCH_LOOKUPS);

    printf("[DESKTOP-TABLE] install ops=%d ticks_total=%llu ns_mean=%llu "
           "p50_ticks=%llu p99_ticks=%llu p50_ns=%llu p99_ns=%llu\n",
           installed, (unsigned long long)install_total,
           (unsigned long long)(install_total * 1000000000ULL /
                                (TICKS_PER_SEC ? TICKS_PER_SEC : 1) / installed),
           (unsigned long long)desktop_bench_percentile(install, installed, 50),
           (unsigned long long)desktop_bench_percentile(install, installed, 99),
           (unsigned long long)desktop_bench_ns(
               desktop_bench_percentile(install, installed, 50)),
           (unsigned long long)desktop_bench_ns(
               desktop_bench_percentile(install, installed, 99)));
    printf("[DESKTOP-TABLE] lookup ops=%d ticks_total=%llu ns_mean=%llu "
           "p50_ticks=%llu p99_ticks=%llu p50_ns=%llu p99_ns=%llu\n",
           DESKTOP_BENCH_LOOKUPS, (unsigned long long)lookup_total,
           (unsigned long long)(lookup_total * 1000000000ULL /
                                (TICKS_PER_SEC ? TICKS_PER_SEC : 1) /
                                DESKTOP_BENCH_LOOKUPS),
           (unsigned long long)desktop_bench_percentile(lookup, DESKTOP_BENCH_LOOKUPS, 50),
           (unsigned long long)desktop_bench_percentile(lookup, DESKTOP_BENCH_LOOKUPS, 99),
           (unsigned long long)desktop_bench_ns(
               desktop_bench_percentile(lookup, DESKTOP_BENCH_LOOKUPS, 50)),
           (unsigned long long)desktop_bench_ns(
               desktop_bench_percentile(lookup, DESKTOP_BENCH_LOOKUPS, 99)));
    printf("[DESKTOP-TABLE] bytes total=%llu static=%llu capacity=%u entries=%d "
           "fd64_ticks=%llu fd128_ticks=%llu fd256_ticks=%llu fd512_ticks=%llu "
           "fd1024_ticks=%llu fd2048_ticks=%llu\n",
           (unsigned long long)table_bytes, (unsigned long long)table_static,
           capacity, installed + 3,
           (unsigned long long)boundary[0], (unsigned long long)boundary[1],
           (unsigned long long)boundary[2], (unsigned long long)boundary[3],
           (unsigned long long)boundary[4], (unsigned long long)boundary[5]);
    uint64_t install_hold_mean = stats.install_count ?
        stats.install_hold_total / stats.install_count : 0;
    uint64_t lookup_hold_mean = stats.lookup_count ?
        stats.lookup_hold_total / stats.lookup_count : 0;
    printf("[DESKTOP-TABLE] lock install wait_worst_ticks=%llu "
           "hold_worst_ticks=%llu hold_mean_ticks=%llu count=%llu "
           "lookup wait_worst_ticks=%llu hold_worst_ticks=%llu "
           "hold_mean_ticks=%llu count=%llu\n",
           (unsigned long long)stats.install_wait_worst,
           (unsigned long long)stats.install_hold_worst,
           (unsigned long long)install_hold_mean,
           (unsigned long long)stats.install_count,
           (unsigned long long)stats.lookup_wait_worst,
           (unsigned long long)stats.lookup_hold_worst,
           (unsigned long long)lookup_hold_mean,
           (unsigned long long)stats.lookup_count);
    printf("[DESKTOP-TABLE] lock_ns install wait_worst=%llu hold_worst=%llu "
           "hold_mean=%llu lookup wait_worst=%llu hold_worst=%llu "
           "hold_mean=%llu\n",
           (unsigned long long)desktop_bench_ns(stats.install_wait_worst),
           (unsigned long long)desktop_bench_ns(stats.install_hold_worst),
           (unsigned long long)desktop_bench_ns(install_hold_mean),
           (unsigned long long)desktop_bench_ns(stats.lookup_wait_worst),
           (unsigned long long)desktop_bench_ns(stats.lookup_hold_worst),
           (unsigned long long)desktop_bench_ns(lookup_hold_mean));
    printf("[DESKTOP-TABLE] PASS\n");
    ok = 1;

out:
    for (int i = 0; i < installed; i++)
        fdtable_close(task, fds[i]);
    if (task)
        fdtable_release_files(task);
    if (base)
        vfs_put_file(base);
    vfs_unlink(DESKTOP_BENCH_PATH);
    kfree(task);
    kfree(fds);
    kfree(install);
    kfree(lookup);
    if (!ok)
        printf("[DESKTOP-TABLE] FAIL %s\n", stage);
}

#endif
