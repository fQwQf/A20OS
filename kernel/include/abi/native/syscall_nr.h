/*
 * A20OS Native ABI — Syscall numbers.
 * Design reference: docs/zh/native-abi/03-handle.md §6
 */
#ifndef _ABI_NATIVE_SYSCALL_NR_H
#define _ABI_NATIVE_SYSCALL_NR_H

/* Core (0x0000) */
#define A20_SYS_abi_info 0x0000
#define A20_SYS_feature_test 0x0001
#define A20_SYS_execution_info 0x0002
#define A20_SYS_execution_domain_info 0x0003
#define A20_SYS_runtime_info 0x0004
#define A20_SYS_runtime_bind 0x0005

/* Handle (0x0100) */
#define A20_SYS_handle_close 0x0100
#define A20_SYS_handle_dup 0x0101
#define A20_SYS_handle_query 0x0102
#define A20_SYS_handle_replace 0x0103
#define A20_SYS_handle_close_many 0x0104
#define A20_SYS_handle_seek 0x0105
#define A20_SYS_handle_transfer 0x0106
#define A20_SYS_handle_set_meta 0x0107
#define A20_SYS_handle_xattr_set 0x0108
#define A20_SYS_handle_xattr_get 0x0109
#define A20_SYS_handle_xattr_list 0x010A
#define A20_SYS_handle_xattr_remove 0x010B
#define A20_SYS_handle_poll 0x010C
#define A20_SYS_handle_identity 0x010D

/* Task / Thread (0x0200) */
#define A20_SYS_task_exit 0x0200
#define A20_SYS_task_spawn 0x0201
#define A20_SYS_task_wait 0x0202
#define A20_SYS_task_kill 0x0203
#define A20_SYS_task_info 0x0204
#define A20_SYS_thread_create 0x0205
#define A20_SYS_thread_exit 0x0206
#define A20_SYS_thread_sleep 0x0207
#define A20_SYS_thread_yield 0x0208
#define A20_SYS_task_set_sched 0x0209
#define A20_SYS_task_get_sched 0x020A
#define A20_SYS_sched_lock 0x0219
#define A20_SYS_task_self 0x021A
#define A20_SYS_task_suspend 0x021B
#define A20_SYS_task_resume 0x021C
#define A20_SYS_kernel_idle 0x0706
#define A20_SYS_task_get_limits 0x020B
#define A20_SYS_task_set_limits 0x020C
#define A20_SYS_task_get_usage 0x020D
#define A20_SYS_thread_get_cpu 0x020E
#define A20_SYS_signal_check 0x020F
#define A20_SYS_signal_mask 0x0210
#define A20_SYS_task_mem_read 0x0211
#define A20_SYS_task_mem_write 0x0212
#define A20_SYS_task_clone 0x0213
#define A20_SYS_execve 0x0214
#define A20_SYS_task_adopt 0x0216
#define A20_SYS_task_checkpoint 0x0217
#define A20_SYS_task_restore 0x0218

/* Memory (0x0300) */
#define A20_SYS_vm_alloc 0x0300
#define A20_SYS_vm_unmap 0x0301
#define A20_SYS_vm_protect 0x0302
#define A20_SYS_vm_map 0x0303
#define A20_SYS_vm_share 0x0304
#define A20_SYS_vm_flush 0x0305
#define A20_SYS_vm_advise 0x0306
#define A20_SYS_vm_remap 0x0307
#define A20_SYS_vm_lock 0x0308
#define A20_SYS_vm_create_object 0x0309
#define A20_SYS_vm_create_vmar 0x030b
#define A20_SYS_vm_share_region 0x030A

/* Path / Filesystem (0x0400) */
#define A20_SYS_path_open 0x0400
#define A20_SYS_handle_read 0x0401
#define A20_SYS_handle_write 0x0402
#define A20_SYS_handle_stat 0x0403
#define A20_SYS_path_create 0x0404
#define A20_SYS_path_unlink 0x0405
#define A20_SYS_path_rename 0x0406
#define A20_SYS_handle_control 0x0407
#define A20_SYS_path_readdir 0x0408
#define A20_SYS_path_link 0x0409
#define A20_SYS_path_symlink 0x040A
#define A20_SYS_path_readlink 0x040B
#define A20_SYS_path_resolve 0x040C
#define A20_SYS_fs_stat 0x040D
#define A20_SYS_fs_mount 0x040E
#define A20_SYS_fs_umount 0x040F
#define A20_SYS_fs_sync 0x0410
#define A20_SYS_path_unlink_at 0x0411
#define A20_SYS_path_rename_at 0x0412
#define A20_SYS_path_link_at 0x0413
#define A20_SYS_path_symlink_at 0x0414
#define A20_SYS_path_readlink_at 0x0415
#define A20_SYS_fs_serve 0x0416
#define A20_SYS_fs_block_io 0x0417
#define A20_SYS_fs_umask    0x0418

/* Event / IPC (0x0500) */
#define A20_SYS_event_queue_create 0x0500
#define A20_SYS_event_watch 0x0501
#define A20_SYS_event_wait 0x0502
#define A20_SYS_event_cancel 0x0503
#define A20_SYS_channel_create 0x0504
#define A20_SYS_channel_send 0x0505
#define A20_SYS_channel_recv 0x0506
#define A20_SYS_event_watch_fs 0x0507
#define A20_SYS_channel_call 0x0508
#define A20_SYS_channel_peer_creds 0x0509

/* Cluster (0x0520; docs/zh/cluster/01-abi.md) */
#define A20_SYS_cluster_set_self 0x0520
#define A20_SYS_cluster_export 0x0521
#define A20_SYS_cluster_connect 0x0522
#define A20_SYS_cluster_route 0x0523
#define A20_SYS_cluster_event_subscribe 0x0524
#define A20_SYS_cluster_link_status 0x0525
#define A20_SYS_cluster_snapshot 0x0526

/* Network (0x0600) */
#define A20_SYS_net_socket 0x0600
#define A20_SYS_net_bind 0x0601
#define A20_SYS_net_connect 0x0602
#define A20_SYS_net_accept 0x0603
#define A20_SYS_net_listen 0x0604
#define A20_SYS_net_sendmsg 0x0605
#define A20_SYS_net_recvmsg 0x0606
#define A20_SYS_net_socketpair 0x0607
#define A20_SYS_net_getname 0x0608
#define A20_SYS_net_shutdown 0x0609
#define A20_SYS_net_peer_creds 0x060A

/* Time (0x0700) */
#define A20_SYS_clock_get 0x0700
#define A20_SYS_timer_create 0x0701
#define A20_SYS_timer_set 0x0702
#define A20_SYS_timer_cancel 0x0703
#define A20_SYS_clock_set 0x0704
#define A20_SYS_clock_resolution 0x0705

/* Security (0x0800) */
#define A20_SYS_ns_create 0x0800
#define A20_SYS_ns_apply 0x0801
#define A20_SYS_security_get_context 0x0802
#define A20_SYS_security_set_context 0x0803
#define A20_SYS_security_audit_read 0x0804

/* Debug (0x0900) */
#define A20_SYS_debug_attach 0x0900
#define A20_SYS_debug_read_regs 0x0901
#define A20_SYS_debug_write_regs 0x0902
#define A20_SYS_debug_map_memory 0x0903
#define A20_SYS_debug_traceme 0x0904
#define A20_SYS_debug_wait 0x0905
#define A20_SYS_debug_resume 0x0906
#define A20_SYS_debug_detach 0x0907
#define A20_SYS_debug_event 0x0908
#define A20_SYS_debug_read 0x0909
#define A20_SYS_debug_write 0x090A
#define A20_SYS_debug_kill 0x090B

/* System (0x0A00) */
#define A20_SYS_system_info 0x0A00
#define A20_SYS_system_random 0x0A01
#define A20_SYS_system_reboot 0x0A02
#define A20_SYS_registry_claim 0x0A03
#define A20_SYS_system_kexec 0x0A04

/* Sync (0x0B00) */
#define A20_SYS_futex_wait 0x0B00
#define A20_SYS_futex_wake 0x0B01
#define A20_SYS_atomic32 0x0B02

/* Device / user-space drivers (0x0C00) */
#define A20_SYS_device_map_mmio 0x0C00
#define A20_SYS_device_irq_listen 0x0C01
#define A20_SYS_device_irq_ack 0x0C02
#define A20_SYS_device_irq_unlisten 0x0C03
#define A20_SYS_device_vmo_phys 0x0C04
#define A20_SYS_device_block_attach 0x0C05
#define A20_SYS_device_block_complete 0x0C06
#define A20_SYS_device_claim 0x0C07
#define A20_SYS_device_release 0x0C08
#define A20_SYS_device_alloc_dma 0x0C09
#define A20_SYS_device_free_dma 0x0C0A
#define A20_SYS_device_get_info 0x0C0B
#define A20_SYS_device_open 0x0C0C
#define A20_SYS_device_get_resource 0x0C0D
#define A20_SYS_device_map_resource 0x0C0E
#define A20_SYS_device_bind_irq 0x0C0F
#define A20_SYS_device_map_dma 0x0C10
#define A20_SYS_device_block_complete_instance 0x0C11

/* Kernel extension points (0x0E00) */
#define A20_SYS_ext_prog_load 0x0E00
#define A20_SYS_ext_prog_attach 0x0E01
#define A20_SYS_ext_prog_detach 0x0E02
#define A20_SYS_ext_prog_release 0x0E03
#define A20_SYS_ext_point_info 0x0E04

/* Pager (0x0D00) */
#define A20_SYS_pager_create 0x0D00
#define A20_SYS_pager_vmo_attach 0x0D01
#define A20_SYS_pager_supply_pages 0x0D02

/* Monitor (0x0D10) */
#define A20_SYS_monitor_create 0x0D10
#define A20_SYS_monitor_query 0x0D11

/* Hypervisor / vcpu slice (0x0F00) — docs/zh/hypervisor/00-design.md S5.
 * VM and vcpu are objects, so they travel as handles like every other
 * capability object; the returned value is a handle, never a pointer. */
#define A20_SYS_hyp_vm_create      0x0F00
#define A20_SYS_hyp_vm_load        0x0F01
#define A20_SYS_hyp_vcpu_create    0x0F02
#define A20_SYS_hyp_vcpu_run       0x0F03
#define A20_SYS_hyp_vm_destroy     0x0F04
#define A20_SYS_hyp_vcpu_destroy   0x0F05
#define A20_SYS_hyp_console        0x0F06
#define A20_SYS_hyp_vm_set_ram 0x0F07
#define A20_SYS_hyp_vcpu_control 0x0F0B
#define A20_SYS_hyp_vcpu_irq 0x0F0C
#define A20_SYS_hyp_stats 0x0F0D
#define A20_SYS_hyp_vm_smp 0x0F0E
#define A20_SYS_hyp_vm_status 0x0F0A
#define A20_SYS_hyp_vm_set_marker 0x0F09
#define A20_SYS_hyp_vcpu_set_boot 0x0F08

#endif
