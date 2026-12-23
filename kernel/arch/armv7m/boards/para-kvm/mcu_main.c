#ifdef CONFIG_BOARD_PARA_KVM

#include "board.h"
#include "boot/context.h"
#include "core/arch.h"
#include "core/panic.h"
#include "core/stdio.h"
#include "core/timer.h"
#include "drivers/char/uart.h"
#include "drivers/core/driver_core.h"
#include "drivers/kvm_leaf.h"
#include "mcu/heap.h"
#include "mcu/leaf.h"
#include "mm/slab.h"
#include "proc/proc.h"

static void para_kvm_cluster_thread(void)
{
    for (;;) {
        uint64_t now = timer_get_ticks();
        a20_mcu_leaf_poll();
        proc_sleep_until(now + 1U);
    }
}

static void para_kvm_service_thread(void)
{
    for (;;) {
        uint64_t now = timer_get_ticks();
        para_kvm_leaf_service_1ms(now);
        proc_sleep_until(now + 1U);
    }
}

void kernel_main(void)
{
    arch_local_irq_disable();
    arch_boot_context_init();
    if (current_board && current_board->early_init)
        current_board->early_init();
    uart_init();
    timer_init();
    if (boot_context_advance(BOOT_PHASE_HANDOFF, BOOT_PHASE_EARLY) < 0)
        panic("para-kvm: early phase failed");
    mcu_heap_init();
    if (boot_context_advance(BOOT_PHASE_EARLY, BOOT_PHASE_MEMORY) < 0)
        panic("para-kvm: memory phase failed");

    a20_mcu_leaf_init();
    a20_mcu_leaf_disable();
    (void)para_kvm_register_cluster_sink();

    uint8_t cluster_id[16];
    uint64_t cluster_epoch = 0;
    int cluster_ready =
        para_kvm_cluster_usb_hs_init() == 0 &&
        para_kvm_cluster_boot_identity(cluster_id, &cluster_epoch) == 0 &&
        a20_mcu_leaf_configure(cluster_id, cluster_epoch) == 0;
    if (!cluster_ready)
        a20_mcu_leaf_disable();

    printf("\n========================================================\n");
    printf(" A20OS ARMv7E-M Para Hub KVM (AT32F405KCU7-4 Dual-USB)\n");
    printf("========================================================\n");
    printf("[BOOT] board=%s arch=%s hclk=%u Hz heap=%u bytes\n",
           current_board ? current_board->name : "para-kvm", ARCH_NAME,
           (unsigned)para_kvm_hclk_hz(), (unsigned)mcu_heap_available());

    void *probe = kmalloc(64);
    printf("[BOOT] allocator=%s\n", probe ? "ok" : "failed");
    kfree(probe);

    para_kvm_leaf_init();
    if (boot_context_advance(BOOT_PHASE_MEMORY, BOOT_PHASE_DEVICES) < 0)
        panic("para-kvm: devices phase failed");

    proc_init();

    int kvm_pid = proc_alloc(para_kvm_service_thread);
    if (kvm_pid < 0)
        panic("para-kvm: cannot spawn para-kvm-leaf");
    task_t *kvm_task = proc_find_get(kvm_pid);
    proc_set_name(kvm_task, "para-kvm-leaf");
    proc_put(kvm_task);

    int leaf_pid = proc_alloc(para_kvm_cluster_thread);
    if (leaf_pid < 0)
        panic("para-kvm: cannot spawn cluster-leaf");
    task_t *leaf_task = proc_find_get(leaf_pid);
    proc_set_name(leaf_task, "cluster-leaf");
    proc_put(leaf_task);

    printf("[CLUSTER] leaf_transport=OTGHS-480Mbps sink=para.kvm.ctrl identity=%s epoch=%llu\n",
           cluster_ready ? "ready" : "unprovisioned",
           (unsigned long long)cluster_epoch);

    if (boot_context_advance(BOOT_PHASE_DEVICES, BOOT_PHASE_READY) < 0)
        panic("para-kvm: ready phase failed");
    arch_local_irq_enable();
    printf("[BOOT] SysTick=1000Hz entering A20OS Para Hub KVM scheduler\n");
    sched();
    idle_loop();
}

#endif /* CONFIG_BOARD_PARA_KVM */
