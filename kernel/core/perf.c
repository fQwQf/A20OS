#include "core/perf.h"
#include "core/stdio.h"
#include "core/string.h"
#include "sys/syscall.h"
#include "core/timer.h"

uint32_t g_a20_perf_enabled;
a20_perf_cpu_counters_t g_a20_perf_percpu[A20_PERF_MAX_CPUS];

uint64_t g_perf_sw_page_faults;
uint64_t g_perf_sw_page_faults_maj;
uint64_t g_perf_sw_context_switches;

static const char *const g_a20_perf_names[A20_PERF_COUNTER_COUNT] = {
    [A20_PERF_TIMING_REJECTED] = "timing_rejected",
    [A20_PERF_CLOCK_REGRESSIONS] = "clock_regressions",
    [A20_PERF_KERNEL_PREEMPTS] = "kernel_preempts",
    [A20_PERF_TRAP_STORMS] = "trap_storms",
    [A20_PERF_RT_THROTTLES] = "rt_throttles",
    [A20_PERF_VMA_LOOKUPS] = "vma_lookups",
    [A20_PERF_VMA_LOOKUP_STEPS] = "vma_lookup_steps",
    [A20_PERF_PAGE_CACHE_SCAN_CALLS] = "page_cache_scan_calls",
    [A20_PERF_PAGE_CACHE_SCAN_ENTRIES] = "page_cache_scan_entries",
    [A20_PERF_PAGE_CACHE_READAHEAD_CALLS] =
        "page_cache_readahead_calls",
    [A20_PERF_PAGE_CACHE_READAHEAD_PAGES] =
        "page_cache_readahead_pages",
    [A20_PERF_PAGE_CACHE_WRITEBACK_BATCHES] =
        "page_cache_writeback_batches",
    [A20_PERF_PAGE_CACHE_WRITEBACK_PAGES] =
        "page_cache_writeback_pages",
    [A20_PERF_PAGE_CACHE_PRESSURE_BATCHES] =
        "page_cache_pressure_batches",
    [A20_PERF_PAGE_CACHE_PRESSURE_PAGES] =
        "page_cache_pressure_pages",
    [A20_PERF_PAGE_CACHE_DISCARDED_DIRTY] =
        "page_cache_discarded_dirty",
    [A20_PERF_VFS_TIME_META_CALLS] = "vfs_time_meta_calls",
    [A20_PERF_VFS_TIME_META_PROBES] = "vfs_time_meta_probes",
    [A20_PERF_EXT4_GROUP_PROBES] = "ext4_group_probes",
    [A20_PERF_EXT4_BITMAP_PROBES] = "ext4_bitmap_probes",
    [A20_PERF_EXT4_BITMAP_BYTE_LOADS] = "ext4_bitmap_byte_loads",
    [A20_PERF_EXT4_VCACHE_HITS] = "ext4_vcache_hits",
    [A20_PERF_EXT4_VCACHE_MISSES] = "ext4_vcache_misses",
    [A20_PERF_EXT4_VCACHE_INSERTS] = "ext4_vcache_inserts",
    [A20_PERF_EXT4_VCACHE_FULL] = "ext4_vcache_full",
    [A20_PERF_PCACHE_FILL_MISSES] = "pcache_fill_misses",
    [A20_PERF_PCACHE_FILL_CONTENDED] = "pcache_fill_contended",
    [A20_PERF_PCACHE_FULL_OVERWRITE_SKIPS] =
        "pcache_full_overwrite_skips",
    [A20_PERF_PCACHE_WRITEBACK_IOS] = "pcache_writeback_ios",
    [A20_PERF_BLOCK_FLUSHES] = "block_flushes",
    [A20_PERF_PCACHE_WRITEBACK_PAGES] = "pcache_writeback_pages",
    [A20_PERF_PCACHE_WRITE_UPDATES] = "pcache_write_updates",
    [A20_PERF_PCACHE_WRITE_UPDATE_PAGES] =
        "pcache_write_update_pages",
    [A20_PERF_VFS_PERMISSION_FASTPATHS] =
        "vfs_permission_fastpaths",
    [A20_PERF_MM_TLB_TRANSACTIONS] = "mm_tlb_transactions",
    [A20_PERF_MM_TLB_TRANSACTION_FLUSHES] =
        "mm_tlb_transaction_flushes",
    [A20_PERF_MM_TLB_REMOTE_CPUS] = "mm_tlb_remote_cpus",
    [A20_PERF_MM_CONTEXT_ENTERS] = "mm_context_enters",
    [A20_PERF_MM_TLB_CONVERGE_WAITS] = "mm_tlb_converge_waits",
    [A20_PERF_MM_TLB_CONVERGE_FLUSHES] = "mm_tlb_converge_flushes",
    [A20_PERF_MM_DEMAND_FAULTS] = "mm_demand_faults",
    [A20_PERF_MM_FILE_FAULTS] = "mm_file_faults",
    [A20_PERF_MM_ANON_FAULTS] = "mm_anon_faults",
    [A20_PERF_MM_ANON_BATCH_WINDOWS] = "mm_anon_batch_windows",
    [A20_PERF_MM_ANON_BATCH_PAGES] = "mm_anon_batch_pages",
    [A20_PERF_MM_COW_FAULTS] = "mm_cow_faults",
    [A20_PERF_MM_HUGE_FAULTS] = "mm_huge_faults",
    [A20_PERF_MM_COW_FROM_STATUS] = "mm_cow_from_status",
    [A20_PERF_MM_PT_LOCK_ACQUIRES] = "mm_pt_lock_acquires",
    [A20_PERF_MM_PT_LOCK_CONTENDED] = "mm_pt_lock_contended",
    [A20_PERF_MM_PT_LOCK_WAITS] = "mm_pt_lock_waits",
    [A20_PERF_MM_CURSOR_OPEN] = "mm_cursor_open",
    [A20_PERF_MM_CURSOR_STALE_RETRY] = "mm_cursor_stale_retry",
    [A20_PERF_MM_CG_LOCK_ACQUIRES] = "mm_cg_lock_acquires",
    [A20_PERF_MM_CG_LOCK_CONTENDED] = "mm_cg_lock_contended",
    [A20_PERF_MM_PFA_LOCK_ACQUIRES] = "mm_pfa_lock_acquires",
    [A20_PERF_MM_PFA_LOCK_CONTENDED] = "mm_pfa_lock_contended",
    [A20_PERF_MM_ANON_PROVISIONED] = "mm_anon_provisioned",
    [A20_PERF_MM_FAULT_FROM_STATUS] = "mm_fault_from_status",
    [A20_PERF_MM_FORK_CALLS] = "mm_fork_calls",
    [A20_PERF_MM_FORK_TICKS] = "mm_fork_ticks",
    [A20_PERF_MM_FORK_SETUP_TICKS] = "mm_fork_setup_ticks",
    [A20_PERF_MM_FORK_CLONE_TICKS] = "mm_fork_clone_ticks",
    [A20_PERF_MM_FORK_FINISH_TICKS] = "mm_fork_finish_ticks",
    [A20_PERF_MM_FORK_FILE_PROOF_HITS] = "mm_fork_file_proof_hits",
    [A20_PERF_MM_FORK_FILE_PROOF_SCANS] = "mm_fork_file_proof_scans",
    [A20_PERF_MM_FORK_BATCH_CALLS] = "mm_fork_batch_calls",
    [A20_PERF_MM_FORK_BATCH_TICKS] = "mm_fork_batch_ticks",
    [A20_PERF_MM_FORK_SCALAR_CALLS] = "mm_fork_scalar_calls",
    [A20_PERF_MM_FORK_SCALAR_TICKS] = "mm_fork_scalar_ticks",
    [A20_PERF_MM_FORK_MAP_TICKS] = "mm_fork_map_ticks",
    [A20_PERF_MM_DESTROY_CALLS] = "mm_destroy_calls",
    [A20_PERF_MM_DESTROY_TICKS] = "mm_destroy_ticks",
    [A20_PERF_VIRTIO_BLK_POLLS] = "virtio_blk_polls",
    [A20_PERF_VIRTIO_BLK_ACTIVE_POLLS] = "virtio_blk_active_polls",
    [A20_PERF_VIRTIO_BLK_USED_CHECKS] = "virtio_blk_used_checks",
    [A20_PERF_VIRTIO_BLK_COMPLETIONS] = "virtio_blk_completions",
    [A20_PERF_VIRTIO_BLK_DIRECT_DMAS] = "virtio_blk_direct_dmas",
    [A20_PERF_VIRTIO_BLK_BOUNCE_DMAS] = "virtio_blk_bounce_dmas",
    [A20_PERF_VIRTIO_BLK_BOUNCE_BYTES] = "virtio_blk_bounce_bytes",
    [A20_PERF_VIRTIO_BLK_WAIT_CALLS] = "virtio_blk_wait_calls",
    [A20_PERF_VIRTIO_BLK_WAIT_TICKS] = "virtio_blk_wait_ticks",
    [A20_PERF_VIRTIO_BLK_WAIT_PARKS] = "virtio_blk_wait_parks",
    [A20_PERF_VIRTIO_BLK_WAIT_PARK_TICKS] = "virtio_blk_wait_park_ticks",
    [A20_PERF_AHCI_COMMANDS] = "ahci_commands",
    [A20_PERF_AHCI_IRQ_COMPLETIONS] = "ahci_irq_completions",
    [A20_PERF_AHCI_IRQ_WAKEUPS] = "ahci_irq_wakeups",
    [A20_PERF_AHCI_PARK_ROUNDS] = "ahci_park_rounds",
    [A20_PERF_AHCI_POLL_COMPLETIONS] = "ahci_poll_completions",
    [A20_PERF_AHCI_ERRORS] = "ahci_errors",
    [A20_PERF_E1000_IRQ_CALLS] = "e1000_irq_calls",
    [A20_PERF_E1000_IRQ_RX] = "e1000_irq_rx",
    [A20_PERF_E1000_IRQ_TX] = "e1000_irq_tx",
    [A20_PERF_E1000_IRQ_EMPTY] = "e1000_irq_empty",
    [A20_PERF_E1000_TX_RECLAIMED] = "e1000_tx_reclaimed",
    [A20_PERF_E1000_RX_DRAINED] = "e1000_rx_drained",
    [A20_PERF_RTL8139_IRQ_CALLS] = "rtl8139_irq_calls",
    [A20_PERF_RTL8139_IRQ_RX] = "rtl8139_irq_rx",
    [A20_PERF_RTL8139_IRQ_TX] = "rtl8139_irq_tx",
    [A20_PERF_RTL8139_TX_RECLAIMED] = "rtl8139_tx_reclaimed",
    [A20_PERF_RTL8139_RX_DRAINED] = "rtl8139_rx_drained",
    [A20_PERF_IDLE_WAIT_ATTEMPTS] = "idle_wait_attempts",
    [A20_PERF_IDLE_WAIT_ENTRIES] = "idle_wait_entries",
    [A20_PERF_IDLE_WAIT_WAKE_RETURNS] = "idle_wait_wake_returns",
    [A20_PERF_NET_RX_PACKETS] = "net_rx_packets",
    [A20_PERF_NET_RX_BYTES] = "net_rx_bytes",
    [A20_PERF_NET_TX_PACKETS] = "net_tx_packets",
    [A20_PERF_NET_TX_BYTES] = "net_tx_bytes",
    [A20_PERF_NET_LOCK_ACQUIRES] = "net_lock_acquires",
    [A20_PERF_NET_POLL_CALLS] = "net_poll_calls",
    [A20_PERF_NET_POLL_SKIPPED] = "net_poll_skipped",
    [A20_PERF_NET_BH_RUNS] = "net_bh_runs",
    [A20_PERF_NET_BH_EVENTS] = "net_bh_events",
    [A20_PERF_NET_BH_OVERFLOW] = "net_bh_overflow",
    [A20_PERF_NET_ALLOC_FAIL] = "net_alloc_fail",
    [A20_PERF_NET_ACCEPT_STAGED] = "net_accept_staged",
    [A20_PERF_NET_ACCEPT_QUEUED] = "net_accept_queued",
    [A20_PERF_NET_ACCEPT_DROP] = "net_accept_drop",
    [A20_PERF_PAGE_CACHE_DIRECT_FILL_PAGES] = "page_cache_direct_fill_pages",
};

void a20_perf_reset(void)
{
    for (unsigned cpu = 0; cpu < A20_PERF_MAX_CPUS; cpu++)
        memset(g_a20_perf_percpu[cpu].values, 0, sizeof(g_a20_perf_percpu[cpu].values));
}

size_t a20_perf_format(char *buf, size_t bufsz)
{
    size_t off = 0;
    unsigned syscall_rows = 0;

    if (!buf || !bufsz) return 0;
    a20_perf_window_t window;
    a20_perf_snapshot_begin(&window);
#define PERF_FIELD(name, value) do { \
    if (off >= bufsz - 1) goto full; \
    int n = snprintf(buf + off, bufsz - off, name ": %llu\n", (unsigned long long)(value)); \
    if (n < 0 || (size_t)n >= bufsz - off - 1) goto full; \
    off += (size_t)n; \
} while (0)
    PERF_FIELD("collection_enabled_before_snapshot", window.enabled);
    PERF_FIELD("snapshot_schema", 2);
    PERF_FIELD("window_generation", window.generation);
    PERF_FIELD("window_boot_token", window.boot_token);
    PERF_FIELD("window_valid", window.valid);
    PERF_FIELD("window_start_ticks", window.start_ticks);
    PERF_FIELD("window_stop_ticks", window.stop_ticks);
    PERF_FIELD("window_elapsed_ticks", window.elapsed_ticks);
    PERF_FIELD("ticks_per_second", TICKS_PER_SEC);
    PERF_FIELD("snapshot_frozen", window.valid && !window.enabled);
    PERF_FIELD("excluded_syscalls", window.excluded_syscalls);
    PERF_FIELD("metric_count", A20_PERF_COUNTER_COUNT);

    for (unsigned counter = 0; counter < A20_PERF_COUNTER_COUNT; counter++) {
        uint64_t total = 0;
        for (unsigned cpu = 0; cpu < A20_PERF_MAX_CPUS; cpu++)
            total += __atomic_load_n(&g_a20_perf_percpu[cpu].values[counter],
                                     __ATOMIC_RELAXED);
        if (off >= bufsz)
            goto full;
        int n = snprintf(buf + off, bufsz - off, "%s: %llu\n",
                         g_a20_perf_names[counter], (unsigned long long)total);
        if (n < 0)
            goto full;
        if ((size_t)n >= bufsz - off - 1) {
            off = bufsz ? bufsz - 1 : 0;
            goto full;
        }
        off += (size_t)n;
    }
    for (unsigned nr = 0; nr < SYSCALL_PROFILE_MAX && off < bufsz; nr++) {
        uint64_t count = __atomic_load_n(&sys_prof[nr].count,
                                         __ATOMIC_RELAXED);
        if (!count)
            continue;
        uint64_t ticks = __atomic_load_n(&sys_prof[nr].cycles,
                                         __ATOMIC_RELAXED);
        int n = snprintf(buf + off, bufsz - off,
                         "syscall_%u_count: %llu\n"
                         "syscall_%u_ticks: %llu\n",
                         nr, (unsigned long long)count,
                         nr, (unsigned long long)ticks);
        if (n < 0)
            goto full;
        if ((size_t)n >= bufsz - off - 1) {
            off = bufsz ? bufsz - 1 : 0;
            goto full;
        }
        off += (size_t)n;
        syscall_rows++;
    }
    PERF_FIELD("syscall_rows", syscall_rows);
    if (off >= bufsz - 1) goto full;
    PERF_FIELD("snapshot_complete", 1);
    a20_perf_snapshot_end();
    return off;
full:
    a20_perf_snapshot_end();
    buf[bufsz - 1] = 0;
    return bufsz - 1;
#undef PERF_FIELD
}
