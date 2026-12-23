#include "fs/rootfs_user.h"

#ifdef CONFIG_RAMFS_USER

extern const unsigned char _binary_busybox_start[], _binary_busybox_end[];
#ifdef CONFIG_RAMFS_BUSYBOX
extern const unsigned char _binary_busybox_inittab_start[], _binary_busybox_inittab_end[];
extern const unsigned char _binary_busybox_rcS_start[], _binary_busybox_rcS_end[];
extern const unsigned char _binary_busybox_profile_start[], _binary_busybox_profile_end[];
extern const unsigned char _binary_a20_btrfs_start[], _binary_a20_btrfs_end[];
extern const unsigned char _binary_a20_console_start[], _binary_a20_console_end[];
extern const unsigned char _binary_a20_login_start[], _binary_a20_login_end[];
extern const unsigned char _binary_a20_su_start[], _binary_a20_su_end[];
extern const unsigned char _binary_a20_passwd_start[], _binary_a20_passwd_end[];
extern const unsigned char _binary_a20_authd_start[], _binary_a20_authd_end[];
extern const unsigned char _binary_a20_useradd_start[], _binary_a20_useradd_end[];
extern const unsigned char _binary_a20_userdel_start[], _binary_a20_userdel_end[];
extern const unsigned char _binary_a20_groupadd_start[], _binary_a20_groupadd_end[];
extern const unsigned char _binary_a20_usermod_start[], _binary_a20_usermod_end[];
#ifdef CONFIG_RAMFS_SESSION_BROKER
extern const unsigned char _binary_sessiond_start[], _binary_sessiond_end[];
extern const unsigned char _binary_session_worker_start[], _binary_session_worker_end[];
extern const unsigned char _binary_session_exec_start[], _binary_session_exec_end[];
#endif
#endif

extern const unsigned char _binary_init_start[], _binary_init_end[];
extern const unsigned char _binary_sh_start[], _binary_sh_end[];
extern const unsigned char _binary_help_start[], _binary_help_end[];
extern const unsigned char _binary_timer_preempt_start[];
extern const unsigned char _binary_timer_preempt_end[];
extern const unsigned char _binary_timer_idle_start[];
extern const unsigned char _binary_timer_idle_end[];
#ifdef CONFIG_RAMFS_FPU_TESTS
extern const unsigned char _binary_fork_fpu_probe_start[], _binary_fork_fpu_probe_end[];
extern const unsigned char _binary_arm_fp_signal_test_start[], _binary_arm_fp_signal_test_end[];
#endif
extern const unsigned char _binary_nvme_stress_start[], _binary_nvme_stress_end[];
#ifdef CONFIG_RAMFS_FASTFETCH
extern const unsigned char _binary_fastfetch_start[], _binary_fastfetch_end[];
#endif
#ifdef CONFIG_RAMFS_DESKTOP_TOOLS
extern const unsigned char _binary_session_log_py_start[], _binary_session_log_py_end[];
extern const unsigned char _binary_session_power_py_start[], _binary_session_power_py_end[];
extern const unsigned char _binary_90_a20_ibus_gschema_override_start[], _binary_90_a20_ibus_gschema_override_end[];
extern const unsigned char _binary_input_probe_py_start[], _binary_input_probe_py_end[];
extern const unsigned char _binary_90_libinput_fuzz_override_rules_start[], _binary_90_libinput_fuzz_override_rules_end[];
#endif
#if defined(CONFIG_WIFI_RTW89) && defined(CONFIG_DRIVER_DEPLOYMENT_EMBEDDED)
extern const unsigned char _binary_rtw89d_start[], _binary_rtw89d_end[];
extern const unsigned char _binary_rtw89_notices_start[], _binary_rtw89_notices_end[];
#endif
#if defined(CONFIG_WIFI_RTW89) || defined(CONFIG_WIFI_WCN7850)
extern const unsigned char _binary_wifi_start[], _binary_wifi_end[];
extern const unsigned char _binary_wifi_dhcp_start[], _binary_wifi_dhcp_end[];
extern const unsigned char _binary_wifi_gui_start[], _binary_wifi_gui_end[];
extern const unsigned char _binary_wifi_backend_py_start[], _binary_wifi_backend_py_end[];
extern const unsigned char _binary_wifi_portal_py_start[], _binary_wifi_portal_py_end[];
extern const unsigned char _binary_a20_wifi_desktop_start[], _binary_a20_wifi_desktop_end[];
#endif

#ifdef CONFIG_STORAGE_READ_ONLY
extern const unsigned char _binary_storage_read_test_start[];
extern const unsigned char _binary_storage_read_test_end[];
#endif

#ifdef CONFIG_RAMFS_NATIVE_TESTS
extern const unsigned char _binary_native_futex_start[], _binary_native_futex_end[];
extern const unsigned char _binary_native_spawn_start[], _binary_native_spawn_end[];
extern const unsigned char _binary_native_input_start[], _binary_native_input_end[];
extern const unsigned char _binary_native_latency_start[], _binary_native_latency_end[];
extern const unsigned char _binary_cluster_threads_start[], _binary_cluster_threads_end[];
#endif

#ifdef CONFIG_RAMFS_RT_TESTS
extern const unsigned char _binary_sched_stress_start[], _binary_sched_stress_end[];
#endif

#ifdef CONFIG_RAMFS_ROUTER
extern const unsigned char _binary_wanctl_start[], _binary_wanctl_end[];
#endif

#define NET_PROGRAM(name) extern const unsigned char _binary_##name##_start[], _binary_##name##_end[]
#ifdef CONFIG_RAMFS_NET_TESTS
NET_PROGRAM(tcp_loopback_test);
NET_PROGRAM(udp_loopback_test);
NET_PROGRAM(ipv6_loopback_test);
NET_PROGRAM(net_lane_hostfwd_test);
NET_PROGRAM(udp_hostfwd_test);
NET_PROGRAM(bsd_scale_test);
NET_PROGRAM(bsd_tun_router_test);
#endif
#if defined(CONFIG_RAMFS_ROUTER) || defined(CONFIG_RAMFS_NET_TESTS)
NET_PROGRAM(pppoe);
NET_PROGRAM(pd_lan);
NET_PROGRAM(netctl);
#endif
#undef NET_PROGRAM

#ifdef CONFIG_RAMFS_MEDIA
extern const unsigned char _binary_videoplay_start[], _binary_videoplay_end[];
extern const unsigned char _binary_audioplay_start[], _binary_audioplay_end[];
#endif
#ifdef CONFIG_PARA_INSTALLER
extern const unsigned char _binary_parainstaller_start[], _binary_parainstaller_end[];
extern const unsigned char _binary_aic8800d_start[], _binary_aic8800d_end[];
extern const unsigned char _binary_paraseatd_start[], _binary_paraseatd_end[];
#endif

#if defined(CONFIG_RAMFS_GUI_TEST) && defined(CONFIG_RAMFS_DRIVER_TEST) && !defined(CONFIG_RAMFS_DISTRO)
static const unsigned char ramfs_shell_marker[] = "surface-driver-test\n";
#else
static const unsigned char ramfs_shell_marker[] = "ram-only\n";
#endif

#ifdef CONFIG_RAMFS_GUI_TEST
extern const unsigned char _binary_gui_test_start[], _binary_gui_test_end[];
#endif

#define USER_ENTRY(path_, name_) \
    { path_, _binary_##name_##_start, \
      (size_t)(uintptr_t)_binary_##name_##_end, 0755 }
#define USER_ENTRY_MODE(path_, name_, mode_) \
    { path_, _binary_##name_##_start, \
      (size_t)(uintptr_t)_binary_##name_##_end, mode_ }

#ifdef CONFIG_RAMFS_CONSOLE_DEV
static const unsigned char ramfs_console_dev_marker[] =
    "Development image: /bin/a20-console starts an unauthenticated root shell.\n"
    "Remove this file and rebuild with RAMFS_CONSOLE_AUTH=1 for authenticated\n"
    "console login.\n";
#endif

rootfs_overlay_entry_t g_rootfs_user_overlay[] = {
    { "/etc/a20-ramfs-shell", ramfs_shell_marker,
      sizeof(ramfs_shell_marker) - 1, 0644 },
    USER_ENTRY("/bin/busybox", busybox),
#ifdef CONFIG_RAMFS_GUI_TEST
    USER_ENTRY("/bin/gui-test", gui_test),
#endif
#ifdef CONFIG_RAMFS_BUSYBOX
    { "/etc/inittab", _binary_busybox_inittab_start,
      (size_t)(uintptr_t)_binary_busybox_inittab_end, 0644 },
    USER_ENTRY("/etc/init.d/rcS", busybox_rcS),
    { "/etc/profile", _binary_busybox_profile_start,
      (size_t)(uintptr_t)_binary_busybox_profile_end, 0644 },
    USER_ENTRY("/bin/a20-btrfs", a20_btrfs),
    USER_ENTRY("/bin/a20-console", a20_console),
    USER_ENTRY_MODE("/bin/a20-login", a20_login, 0700),
    /* a20-su is a non-setuid client of the Native session broker. */
    USER_ENTRY("/bin/a20-su", a20_su),
    /* a20-passwd no longer needs setuid root: the daemon owns shadow. */
    USER_ENTRY("/bin/a20-passwd", a20_passwd),
    USER_ENTRY("/bin/a20-authd", a20_authd),
    USER_ENTRY("/bin/a20-useradd", a20_useradd),
    USER_ENTRY("/bin/a20-userdel", a20_userdel),
    USER_ENTRY("/bin/a20-groupadd", a20_groupadd),
    USER_ENTRY("/bin/a20-usermod", a20_usermod),
#ifdef CONFIG_RAMFS_SESSION_BROKER
    USER_ENTRY("/bin/sessiond-" A20_RAMFS_NATIVE_TAG, sessiond),
    USER_ENTRY("/bin/session-worker-" A20_RAMFS_NATIVE_TAG, session_worker),
    USER_ENTRY("/bin/session-exec-" A20_RAMFS_NATIVE_TAG, session_exec),
#endif
#ifdef CONFIG_RAMFS_CONSOLE_DEV
    /* Like every entry after index 0, the size field starts as an end
     * address; rootfs_user_overlay_init() turns it into a byte count. */
    { "/etc/a20/console-dev", ramfs_console_dev_marker,
      (size_t)(uintptr_t)(ramfs_console_dev_marker +
                          sizeof(ramfs_console_dev_marker) - 1), 0644 },
#endif
#else
    USER_ENTRY("/bin/init", init),
#endif
#ifdef CONFIG_RAMFS_ROUTER
    USER_ENTRY("/bin/wanctl", wanctl),
#endif
#ifdef CONFIG_RAMFS_NET_TESTS
    USER_ENTRY("/bin/tcp_loopback_test", tcp_loopback_test),
    USER_ENTRY("/bin/udp_loopback_test", udp_loopback_test),
    USER_ENTRY("/bin/ipv6_loopback_test", ipv6_loopback_test),
    USER_ENTRY("/bin/net_lane_hostfwd_test", net_lane_hostfwd_test),
    USER_ENTRY("/bin/udp_hostfwd_test", udp_hostfwd_test),
    USER_ENTRY("/bin/bsd_scale_test", bsd_scale_test),
    USER_ENTRY("/bin/bsd_tun_router_test", bsd_tun_router_test),
#endif
#if defined(CONFIG_RAMFS_ROUTER) || defined(CONFIG_RAMFS_NET_TESTS)
    USER_ENTRY("/bin/pppoe", pppoe),
    USER_ENTRY("/bin/pd-lan", pd_lan),
    USER_ENTRY("/bin/netctl", netctl),
#endif
#ifdef CONFIG_RAMFS_NATIVE_TESTS
    USER_ENTRY("/bin/native-futex", native_futex),
    USER_ENTRY("/bin/native-latency", native_latency),
    USER_ENTRY("/bin/cluster_threads", cluster_threads),
    USER_ENTRY("/bin/SPAWN.ELF", native_spawn),
    USER_ENTRY("/bin/INPUT.DAT", native_input),
#endif
#ifdef CONFIG_RAMFS_RT_TESTS
    USER_ENTRY("/bin/sched_stress", sched_stress),
#endif
#ifndef CONFIG_RAMFS_BUSYBOX
    USER_ENTRY("/bin/sh", sh),
    USER_ENTRY("/bin/help", help),
#endif
#if !defined(CONFIG_RAMFS_BUSYBOX) || defined(CONFIG_RAMFS_DIAGNOSTICS)
    USER_ENTRY("/bin/timer_preempt", timer_preempt),
    USER_ENTRY("/bin/timer_idle", timer_idle),
#endif
#ifdef CONFIG_RAMFS_FPU_TESTS
    USER_ENTRY("/bin/fork_fpu_probe", fork_fpu_probe),
    USER_ENTRY("/bin/arm_fp_signal_test", arm_fp_signal_test),
#endif
#if !defined(CONFIG_RAMFS_BUSYBOX) || defined(CONFIG_RAMFS_DIAGNOSTICS)
    USER_ENTRY("/bin/nvme_stress", nvme_stress),
    USER_ENTRY("/bin/nvstress", nvme_stress),
#endif
#ifdef CONFIG_RAMFS_FASTFETCH
    USER_ENTRY("/bin/fastfetch", fastfetch),
#endif
#ifdef CONFIG_RAMFS_DESKTOP_TOOLS
    USER_ENTRY("/bin/session-log.py", session_log_py),
    USER_ENTRY("/bin/session-power.py", session_power_py),
    USER_ENTRY("/bin/90-a20-ibus.gschema.override", 90_a20_ibus_gschema_override),
    USER_ENTRY("/bin/input-probe.py", input_probe_py),
    USER_ENTRY("/bin/90-libinput-fuzz-override.rules", 90_libinput_fuzz_override_rules),
#endif
#if defined(CONFIG_WIFI_RTW89) && defined(CONFIG_DRIVER_DEPLOYMENT_EMBEDDED)
    USER_ENTRY("/bin/rtw89d", rtw89d),
    USER_ENTRY("/bin/rtw89-notices", rtw89_notices),
#endif
#if defined(CONFIG_WIFI_RTW89) || defined(CONFIG_WIFI_WCN7850)
    USER_ENTRY("/bin/wifi", wifi),
    USER_ENTRY("/bin/wifi-dhcp", wifi_dhcp),
    USER_ENTRY("/bin/wifi-gui", wifi_gui),
    USER_ENTRY("/bin/wifi_backend.py", wifi_backend_py),
    USER_ENTRY("/bin/wifi_portal.py", wifi_portal_py),
    USER_ENTRY("/bin/a20-wifi.desktop", a20_wifi_desktop),
#endif
#ifdef CONFIG_RAMFS_MEDIA
    USER_ENTRY("/bin/videoplay", videoplay),
    USER_ENTRY("/bin/audioplay", audioplay),
#endif
#ifdef CONFIG_PARA_INSTALLER
    USER_ENTRY("/bin/parainstaller", parainstaller),
    USER_ENTRY("/bin/aic8800d", aic8800d),
    USER_ENTRY("/bin/paraseatd", paraseatd),
#endif

#ifdef CONFIG_STORAGE_READ_ONLY
    USER_ENTRY("/bin/storage_read_test", storage_read_test),
#endif
};

const size_t g_rootfs_user_overlay_count =
    sizeof(g_rootfs_user_overlay) / sizeof(g_rootfs_user_overlay[0]);

void rootfs_user_overlay_init(void)
{
    /* Entry zero is the fixed-size marker; the remaining sizes hold end
     * addresses until the binary blobs have been assigned link addresses. */
    for (size_t i = 1; i < g_rootfs_user_overlay_count; i++) {
        rootfs_overlay_entry_t *entry = &g_rootfs_user_overlay[i];
        entry->size -= (size_t)(uintptr_t)entry->content;
    }
}

#else

rootfs_overlay_entry_t g_rootfs_user_overlay[] = {};
const size_t g_rootfs_user_overlay_count = 0;
void rootfs_user_overlay_init(void) {}

#endif
