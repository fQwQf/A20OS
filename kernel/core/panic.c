#include "core/panic.h"
#include "drivers/char/uart.h"
#include "drivers/char/fbcon.h"
#include "core/stdio.h"
#include "core/defs.h"
#include "core/arch.h"
#include "core/cpu.h"
#include "core/kallsyms.h"
#include "core/klog.h"
#include "proc/proc.h"

#define PANIC_MAX_BACKTRACE 16

/*
 * Set by the first CPU to enter panic().  Any later entry — a nested panic
 * raised by the dump path itself, or a secondary CPU while the first is
 * still dumping — takes the quiet path: one UART line and an immediate
 * halt.  This keeps the primary dump from being interleaved with, or lost
 * to, a recursive failure.
 *
 * A20OS has no cross-CPU "stop" IPI; other CPUs keep running until they
 * panic, take a fatal trap, or the firmware poweroff lands.  This guard is
 * what keeps their output out of the primary dump.
 */
static volatile int g_in_panic;

void panic_console_printf(const char *fmt, ...) {
    char line[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);

    /* The desktop may own the only display on a machine without a UART. */
#ifndef CONFIG_MCU
    fbcon_resume();
#endif
    uart_puts(line);
}

static void panic_print_header(const char *fmt, va_list args, unsigned long caller) {
    char reason[1024];
    unsigned int cpu = cpu_current_id();

    panic_console_printf("\n\n========== KERNEL PANIC ==========\n"
                         "[PANIC] arch=%s cpu=%u caller=0x%lx\n",
                         ARCH_NAME, cpu, caller);
    vsnprintf(reason, sizeof(reason), fmt, args);
    uart_puts(reason);
    uart_puts("\n");

    /* Keep the reason in the log after the direct console already has it. */
    klog_record_only(KLOG_ERR, "[PANIC] arch=%s cpu=%u\n", ARCH_NAME, cpu);
    klog_record_only(KLOG_ERR, "[PANIC] %s\n", reason);
}

static void panic_halt_quiet(const char *why) {
    uart_puts("\n[PANIC] ");
    uart_puts(why);
    uart_puts(" — halting immediately\n");
    arch_halt();
    for (;;)
        __asm__ volatile("");
}

NORETURN void panic(const char *fmt, ...) {
    /* Freeze this core before touching any shared state. */
    arch_local_irq_disable();

    if (__atomic_exchange_n(&g_in_panic, 1, __ATOMIC_ACQ_REL))
        panic_halt_quiet("recursive/secondary panic");

    /* Capture the caller and its stack before entering the dump path. */
    void *caller = __builtin_return_address(0);
    uint64_t fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    /* No portable sp builtin exists; the address of a local approximates it
     * closely enough for stack-range diagnostics. */
    uint64_t sp_approx = (uint64_t)(uintptr_t)&fmt;


    va_list args;
    va_start(args, fmt);

    panic_print_header(fmt, args, (unsigned long)(uintptr_t)caller);
    va_end(args);

    /* Generic context — identical output on every arch/board. */
    task_t *cur = proc_current();
    if (cur && arch_is_kernel_address(cur))
        printf("[PANIC] task: pid=%d name=%s state=%d\n",
               cur->pid, cur->name, cur->state);
    else
        printf("[PANIC] task: <none/early boot>\n");

    printf("[PANIC] caller=");
    kallsyms_print((uint64_t)(uintptr_t)caller);
    printf(" sp=~0x%lx fp=0x%lx\n",
           (unsigned long)sp_approx, (unsigned long)fp);

    /* Frame-pointer backtrace.  Degrades to zero frames when frame pointers
     * are omitted or the chain is corrupt; the caller line above still
     * identifies the panic site in that case. */
    struct backtrace_frame frames[PANIC_MAX_BACKTRACE];
    int nframes = arch_unwind_frames(fp, frames, PANIC_MAX_BACKTRACE);
    if (nframes > 0) {
        printf("[PANIC] backtrace:\n");
        for (int i = 0; i < nframes; i++) {
            printf("  [%d] ", i);
            kallsyms_print(frames[i].pc);
            printf("\n");
        }
    }

    arch_panic_dump();

    /* Persist the panic if the log partition is already attached.  This is a
     * trylock/best-effort path: a panic inside the block or VFS stack must not
     * deadlock here; the screen remains the primary channel in that case. */
    klog_disk_panic();

#ifndef CONFIG_PANIC_HALT
    uart_puts("\n[PANIC] attempting firmware poweroff\n");
    firmware_shutdown();
#else
    uart_puts("\n[PANIC] halted\n");
#endif

    arch_halt();
    for (;;)
        __asm__ volatile("");
}
