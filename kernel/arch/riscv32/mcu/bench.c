#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/timer.h"
#include "core/consts.h"
#include "mcu/heap.h"
#include "proc/proc.h"
#include "ipc/handle_table.h"
#include "ipc/ipc.h"

#if defined(CONFIG_MCU_BENCH) && defined(CONFIG_RISCV32)

extern char _heap_start[];
extern char _heap_end[];
extern char _stack_top[];

#define MCU_STACK_PAINT 0xA5
#define MCU_RAM_BUDGET (320UL * 1024UL)
#define MCU_BENCH_POOL_QUOTA 16
#define MCU_BENCH_POOL_CYCLES 3

extern a20_rights_t a20_type_valid_rights(uint16_t type);

static void mcu_pool_bench(void)
{
    struct a20_ht_internal *ht = a20_ht_create();
    if (!ht) {
        printf("[MCU-BENCH] pool FAIL create\n");
        return;
    }
    if (a20_ht_set_quota(ht, MCU_BENCH_POOL_QUOTA) < 0) {
        printf("[MCU-BENCH] pool FAIL quota\n");
        a20_ht_destroy(ht);
        return;
    }
    task_t *self = proc_current();
    uint64_t fill_worst = 0, drain_worst = 0;
    int fill_ok = 1, fail_code = 0, recycled = 0;
    for (int cycle = 0; cycle < MCU_BENCH_POOL_CYCLES; cycle++) {
        a20_handle_t handles[MCU_BENCH_POOL_QUOTA];
        int count = 0;
        uint64_t start = timer_get_ticks();
        for (int i = 0; i < MCU_BENCH_POOL_QUOTA; i++) {
            int64_t h = a20_handle_install_task(ht, self, A20_OBJ_TASK,
                                                A20_RIGHT_STAT |
                                                A20_RIGHT_DUP);
            if (h < 0) {
                fill_ok = 0;
                fail_code = (int)h;
                break;
            }
            handles[count++] = (a20_handle_t)h;
        }
        uint64_t elapsed = timer_get_ticks() - start;
        if (elapsed > fill_worst)
            fill_worst = elapsed;
        if (count != MCU_BENCH_POOL_QUOTA) {
            fill_ok = 0;
            break;
        }
        int64_t overflow = a20_handle_install_task(ht, self, A20_OBJ_TASK,
                                                   A20_RIGHT_STAT);
        if (overflow != -A20_ERR_NO_SPACE) {
            fill_ok = 0;
            fail_code = (int)overflow;
            break;
        }
        start = timer_get_ticks();
        for (int i = 0; i < count; i++) {
            int64_t r = a20_handle_remove(ht, handles[i]);
            if (r < 0) {
                fill_ok = 0;
                fail_code = (int)r;
                break;
            }
        }
        elapsed = timer_get_ticks() - start;
        if (elapsed > drain_worst)
            drain_worst = elapsed;
        if (!fill_ok)
            break;
        int64_t one = a20_handle_install_task(ht, self, A20_OBJ_TASK,
                                              A20_RIGHT_STAT);
        if (one < 0) {
            fill_ok = 0;
            fail_code = (int)one;
            break;
        }
        recycled = (int)one;
        if (a20_handle_remove(ht, (a20_handle_t)one) < 0)
            fill_ok = 0;
        if (!fill_ok)
            break;
    }
    printf("[MCU-BENCH] pool quota=%u cycles=%u fill_ok=%d fill_worst_ticks=%llu "
           "drain_worst_ticks=%llu fail_code=%d recycled_handle=%d "
           "file_rights=0x%x channel_rights=0x%x eventq_rights=0x%x\n",
           MCU_BENCH_POOL_QUOTA, MCU_BENCH_POOL_CYCLES, fill_ok,
           (unsigned long long)fill_worst, (unsigned long long)drain_worst,
           fail_code, recycled,
           (unsigned)a20_type_valid_rights(A20_OBJ_FILE),
           (unsigned)a20_type_valid_rights(A20_OBJ_CHANNEL_ENDPOINT),
           (unsigned)a20_type_valid_rights(A20_OBJ_EVENT_QUEUE));
    a20_ht_destroy(ht);
}

static volatile uint64_t g_wake_worst_ticks;
static volatile uint32_t g_wake_iterations;
static volatile int g_wake_done;

static void wake_bench_worker(void)
{
    for (uint32_t i = 0; i < 100; i++) {
        uint64_t start = timer_get_ticks();
        proc_sleep_until(start + 2);
        uint64_t elapsed = timer_get_ticks() - start;
        if (elapsed > g_wake_worst_ticks)
            g_wake_worst_ticks = elapsed;
        g_wake_iterations = i + 1;
    }
    g_wake_done = 1;
    for (;;)
        proc_sleep_until(timer_get_ticks() + 10000);
}

static size_t stack_high_water(const task_t *task)
{
    if (!task || !task->kstack_base)
        return 0;
    const uint8_t *base = (const uint8_t *)task->kstack_base;
    const uint8_t *top = base + KERNEL_STACK_SIZE;
    for (const uint8_t *p = base; p < top; p++) {
        if (*p != MCU_STACK_PAINT)
            return (size_t)(top - p);
    }
    return 0;
}

static size_t stack_task_used(int pid, size_t *out)
{
    task_t *task = pid > 0 ? proc_find_get(pid) : NULL;
    if (!task)
        return 0;
    size_t used = stack_high_water(task);
    proc_put(task);
    if (out)
        *out = used;
    return used;
}

void mcu_bench_run(int worker_pid)
{
    g_wake_worst_ticks = 0;
    g_wake_iterations = 0;
    g_wake_done = 0;
    int wake_pid = proc_alloc(wake_bench_worker);
    if (wake_pid < 0) {
        printf("[MCU-BENCH] FAIL wake-task\n");
        return;
    }
    uint64_t deadline = timer_get_ticks() + 2000;
    while (!g_wake_done && timer_get_ticks() < deadline)
        proc_sleep_until(timer_get_ticks() + 1);
    if (!g_wake_done) {
        printf("[MCU-BENCH] FAIL wake-timeout iterations=%u\n",
               (unsigned)g_wake_iterations);
        return;
    }

    size_t console_used = stack_high_water(proc_current());
    size_t worker_used = stack_task_used(worker_pid, NULL);
    size_t wake_used = stack_task_used(wake_pid, NULL);

    mcu_heap_stats_t heap;
    mcu_heap_get_stats(&heap);
    size_t static_bytes = (size_t)((uintptr_t)_heap_start - 0x80000000UL);
    size_t reserved_stack = (size_t)((uintptr_t)_stack_top -
                                     (uintptr_t)_heap_end);
    size_t peak_sram = static_bytes + heap.peak_used_bytes + reserved_stack;
    size_t headroom = peak_sram < MCU_RAM_BUDGET ?
                      MCU_RAM_BUDGET - peak_sram : 0;

    printf("[MCU-BENCH] stack size=%u console=%u worker=%u wake=%u\n",
           (unsigned)KERNEL_STACK_SIZE, (unsigned)console_used,
           (unsigned)worker_used, (unsigned)wake_used);
    printf("[MCU-BENCH] heap arena=%u used=%u peak=%u free=%u largest=%u "
           "alloc=%u free_calls=%u fail=%u backend_calls=%u "
           "backend_ok=%u worst_alloc_ticks=%llu\n",
           (unsigned)heap.arena_bytes, (unsigned)heap.used_bytes,
           (unsigned)heap.peak_used_bytes, (unsigned)heap.free_bytes,
           (unsigned)heap.largest_free_bytes, (unsigned)heap.alloc_count,
           (unsigned)heap.free_count, (unsigned)heap.alloc_failures,
           (unsigned)heap.backend_calls, (unsigned)heap.backend_success,
           (unsigned long long)heap.worst_alloc_ticks);
    printf("[MCU-BENCH] sram static=%u heap_peak=%u reserved_stack=%u "
           "peak=%u budget=%u headroom=%u\n",
           (unsigned)static_bytes, (unsigned)heap.peak_used_bytes,
           (unsigned)reserved_stack, (unsigned)peak_sram,
           (unsigned)MCU_RAM_BUDGET, (unsigned)headroom);
    printf("[MCU-BENCH] wake iterations=%u worst_ticks=%llu timer_hz=%u\n",
           (unsigned)g_wake_iterations,
           (unsigned long long)g_wake_worst_ticks,
           (unsigned)ARCH_TIMER_FREQ);
    mcu_pool_bench();
    printf("[MCU-BENCH] PASS\n");
}

#endif
