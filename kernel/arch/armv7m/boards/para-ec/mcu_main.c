#ifdef CONFIG_BOARD_PARA_EC

#include "board.h"
#include "boot/context.h"
#include "core/arch.h"
#include "core/panic.h"
#include "core/stdio.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "drivers/core/driver_core.h"
#include "drivers/ec_control.h"
#include "mcu/heap.h"
#include "mcu/leaf.h"
#include "mm/slab.h"
#include "proc/proc.h"

static void para_ec_cluster_thread(void) {
    for (;;) {
        uint64_t now = timer_get_ticks();
        a20_mcu_leaf_poll();
        proc_sleep_until(now + 1U);
    }
}

static void para_ec_control_thread(void) {
    for (;;) {
        uint64_t now = timer_get_ticks();
        para_ec_control_service_5ms(now);
        proc_sleep_until(now + 5U);
    }
}

void kernel_main(void) {
    arch_local_irq_disable();
    arch_boot_context_init();
    if (current_board && current_board->early_init)
        current_board->early_init();
    uart_init();
    timer_init();
    if (boot_context_advance(BOOT_PHASE_HANDOFF, BOOT_PHASE_EARLY) < 0)
        panic("para-ec: early phase failed");
    mcu_heap_init();
    if (boot_context_advance(BOOT_PHASE_EARLY, BOOT_PHASE_MEMORY) < 0)
        panic("para-ec: memory phase failed");

    a20_mcu_leaf_init();
    a20_mcu_leaf_disable();
    (void)para_ec_register_cluster_sink();

    uint8_t cluster_id[16];
    uint64_t cluster_epoch = 0;
    int cluster_ready =
        para_ec_cluster_uart_init() == 0 &&
        para_ec_cluster_boot_identity(cluster_id, &cluster_epoch) == 0 &&
        a20_mcu_leaf_configure(cluster_id, cluster_epoch) == 0;
    if (!cluster_ready)
        a20_mcu_leaf_disable();

    printf("\n==============================================\n");
    printf(" A20OS ARMv7E-M Para Laptop EC (STM32G431GBU6)\n");
    printf("==============================================\n");
    printf("[BOOT] board=%s arch=%s hclk=%u Hz heap=%u bytes\n",
           current_board ? current_board->name : "para-ec", ARCH_NAME,
           (unsigned)para_ec_hclk_hz(), (unsigned)mcu_heap_available());

    void *probe = kmalloc(64);
    printf("[BOOT] allocator=%s\n", probe ? "ok" : "failed");
    kfree(probe);

    para_ec_control_init();
    if (boot_context_advance(BOOT_PHASE_MEMORY, BOOT_PHASE_DEVICES) < 0)
        panic("para-ec: devices phase failed");

    proc_init();

    int ec_pid = proc_alloc(para_ec_control_thread);
    if (ec_pid < 0)
        panic("para-ec: cannot spawn para-ec-ctrl");
    task_t *ec_task = proc_find_get(ec_pid);
    proc_set_name(ec_task, "para-ec-ctrl");
    proc_put(ec_task);

    int leaf_pid = proc_alloc(para_ec_cluster_thread);
    if (leaf_pid < 0)
        panic("para-ec: cannot spawn cluster-leaf");
    task_t *leaf_task = proc_find_get(leaf_pid);
    proc_set_name(leaf_task, "cluster-leaf");
    proc_put(leaf_task);

    printf("[CLUSTER] leaf_transport=USART2-SLIP sink=para.ec.ctrl identity=%s epoch=%llu\n",
           cluster_ready ? "ready" : "unprovisioned",
           (unsigned long long)cluster_epoch);

    if (boot_context_advance(BOOT_PHASE_DEVICES, BOOT_PHASE_READY) < 0)
        panic("para-ec: ready phase failed");
    arch_local_irq_enable();
    printf("[BOOT] SysTick=1000Hz entering A20OS MCU scheduler\n");
    sched();
    idle_loop();
}

#endif /* CONFIG_BOARD_PARA_EC */
