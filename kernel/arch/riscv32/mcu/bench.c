#include "core/types.h"
#include "core/stdio.h"
#include "core/string.h"
#include "core/timer.h"
#include "core/consts.h"
#include "mcu/heap.h"
#include "proc/proc.h"

#if defined(CONFIG_MCU_BENCH) && defined(CONFIG_RISCV32)

extern char _heap_start[];
extern char _heap_end[];
extern char _stack_top[];

#define MCU_STACK_PAINT 0xA5
#define MCU_RAM_BUDGET (320UL * 1024UL)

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
    printf("[MCU-BENCH] PASS\n");
}

#endif
