"""Instance -> Makefile variable derivation.

Only fields explicitly set in a manifest are emitted as make variables.
Everything else falls through to the Makefile defaults, so policy lives in
exactly one place (the Makefile) and instances carry only their deltas.
"""

from __future__ import annotations

import shlex

from a20_instance import Instance, TargetCfg


def _b(v: bool) -> str:
    return "1" if v else "0"


def derive_make_vars(inst: Instance) -> list[str]:
    """Derive make variable assignments; unset fields keep Makefile defaults."""
    v: list[str] = [f"ARCH={inst.arch}", f"BOARD={inst.board}"]
    k, l, m, g, n, r, t = (inst.kernel, inst.log, inst.machine, inst.gui,
                           inst.net, inst.rootfs, inst.test)
    if m.platform is not None:
        v.append(f"MACHINE_PROFILE={m.platform}")
    if inst.abi is not None:
        v.append(f"ABI={inst.abi}")
    if k.profile is not None:
        v.append(f"PROFILE={k.profile}")
    if k.opt is not None:
        v.append(f"OPT={k.opt}")
    if k.user_opt is not None:
        v.append(f"USER_OPT={k.user_opt}")
    if k.bringup is not None:
        v.append(f"BRINGUP={_b(k.bringup)}")
    if k.nommu is not None:
        v.append(f"NOMMU={_b(k.nommu)}")
    if k.driver_deployment is not None:
        v.append(f"DRIVER_DEPLOYMENT={k.driver_deployment}")
    if k.ubsan is not None:
        v.append(f"CONFIG_UBSAN={_b(k.ubsan)}")
    if k.swap is not None:
        v.append(f"CONFIG_SWAP={'y' if k.swap else 'n'}")
    if k.werror is not None:
        v.append(f"KERNEL_WERROR={_b(k.werror)}")
    if k.cooperative_boot is not None:
        v.append(f"COOPERATIVE_BOOT={_b(k.cooperative_boot)}")
    if k.storage_read_only is not None:
        v.append(f"STORAGE_READ_ONLY={_b(k.storage_read_only)}")
    if k.external_root is not None:
        v.append(f"EXTERNAL_ROOT={_b(k.external_root)}")
    if k.fdtable_chunked is not None:
        v.append(f"FDTABLE_CHUNKED={_b(k.fdtable_chunked)}")
    if k.native_handle_quota is not None:
        v.append(f"NATIVE_HANDLE_QUOTA={k.native_handle_quota}")
    if k.ramfs_user is not None:
        v.append(f"RAMFS_USER={_b(k.ramfs_user)}")
    if k.ramfs_fastfetch is not None:
        v.append(f"RAMFS_FASTFETCH={_b(k.ramfs_fastfetch)}")
    if k.wifi_rtw89 is not None:
        v.append(f"WIFI_RTW89={_b(k.wifi_rtw89)}")
    if k.wifi_wcn7850 is not None:
        v.append(f"WIFI_WCN7850={_b(k.wifi_wcn7850)}")
    if k.ramfs_media is not None:
        v.append(f"RAMFS_MEDIA={_b(k.ramfs_media)}")
    if k.ramfs_distro is not None:
        v.append(f"RAMFS_DISTRO={_b(k.ramfs_distro)}")
    if inst.machine.platform == "surface-laptop-7" and inst.package.kind == "uefi-image":
        if inst.package.variant in ("gui", "drivers", "world"):
            v.append("SURFACE_GUI=1")
        if inst.package.variant in ("drivers", "world"):
            v.append("SURFACE_DRIVERS=1")
        if inst.package.variant == "world":
            v.append("SURFACE_TOUCHPAD=1")
    if k.wifi_wcn7850 and "SURFACE_DRIVERS=1" not in v:
        v.append("SURFACE_DRIVERS=1")
    for name in ("profile", "rx_slots", "tx_slots", "buffer_size", "ring_size"):
        value = getattr(k, "virtio_console_" + name)
        if value is not None:
            v.append(f"VIRTIO_CONSOLE_{name.upper()}={value}")
    if m.accel is not None:
        accel = m.accel
        if m.tcg_tb_size_mb is not None:
            accel += f",tb-size={m.tcg_tb_size_mb}"
        v.append(f"QEMU_ACCEL={accel}")
    if m.console is not None:
        v.append(f"QEMU_CONSOLE={m.console}")
    if m.smp is not None:
        v.append(f"NR_CPUS={m.smp}")
    if m.memory is not None:
        v.append(f"QEMU_MEMORY={m.memory}")
    if m.allow_unverified_smp is not None:
        v.append(f"ALLOW_UNVERIFIED_SMP={_b(m.allow_unverified_smp)}")
    if m.extra_qemu:
        # Forwarded to the Makefile, which appends it to every QEMU launch.
        # The Makefile stays the single source of truth for the command line.
        # This is an argv list, not a shell fragment. Preserve each boundary
        # through the Makefile's command-line serialization; protect literal
        # dollars from make's recursive variable/function expansion as well.
        extra_qemu = shlex.join(m.extra_qemu).replace("$", "$$")
        v.append(f"EXTRA_QEMU={extra_qemu}")
    if m.gpu_3d is not None:
        v.append(f"GPU_3D={_b(m.gpu_3d)}")
    if m.display_mode is not None:
        v.append(f"DISPLAY_MODE={m.display_mode}")
    if g.display is not None:
        v.append(f"QEMU_GUI_DISPLAY={g.display}")
    if g.audio_driver is not None:
        v.append(f"QEMU_GUI_AUDIO_DRIVER={g.audio_driver}")
    if g.audio_device is not None:
        v.append(f"QEMU_GUI_AUDIO_DEVICE={g.audio_device}")
    if n.hostfwd is not None:
        v.append(f"NET_HOSTFWD={n.qemu_hostfwd()}")
    if n.mac is not None:
        v.append(f"NET_MAC={n.mac}")
    if n.backend is not None:
        v.append(f"NET_BACKEND={n.backend}")
    if n.guest_ip is not None:
        v.append(f"NET_GUEST_IP={n.guest_ip}")
    if n.guest_netmask is not None:
        v.append(f"NET_GUEST_NETMASK={n.guest_netmask}")
    if n.guest_gateway is not None:
        v.append(f"NET_GUEST_GATEWAY={n.guest_gateway}")
    if n.stack is not None:
        v.append(f"NET_STACK={n.stack}")
    if n.lanes is not None:
        v.append(f"NET_LANES={n.lanes}")
    if n.conntrack_entries is not None:
        v.append(f"NET_CONNTRACK_ENTRIES={n.conntrack_entries}")
    if n.resource_profile is not None:
        v.append(f"NET_PROFILE={n.resource_profile}")
    if n.role is not None:
        v.append(f"NET_ROLE={n.role}")
    if r.size_mb is not None:
        v.append(f"FAT32_IMAGE_MB={r.size_mb}")
    if r.ext4_size_mb is not None:
        v.append(f"EXT4_IMAGE_MB={r.ext4_size_mb}")
    if r.world is not None:
        v.append(f"PKG_WORLD={r.world}")
    if r.world_size_mb is not None:
        v.append(f"PKG_SIZE_MB={r.world_size_mb}")
    if r.alpine is not None:
        v.append(f"PKG_ALPINE={_b(r.alpine)}")
    if r.early_drivers is not None:
        v.append(f"EARLY_DRIVER_SELECTION={' '.join(f'{d}.a20drv' for d in r.early_drivers)}")
    if r.drivers is not None:
        v.append(f"DRIVER_SELECTION={' '.join(f'{d}.a20drv' for d in r.drivers)}")
    if l.enabled is not None:
        v.append(f"LOG_ENABLED={_b(l.enabled)}")
    if l.level is not None:
        v.append(f"LOG_LEVEL={l.level}")
    if l.console is not None:
        v.append(f"LOG_CONSOLE={_b(l.console)}")
    if l.persistent is not None:
        v.append(f"LOG_PERSISTENT={_b(l.persistent)}")
    if l.mode is not None:
        v.append(f"LOG_MODE={l.mode}")
    for field, var in (("metrics", "METRICS_ENABLED"), ("porting_report", "DIAG_BOOT"), ("trace", "DIAG_TRACE"), ("trace_boot", "DIAG_TRACE_BOOT")):
        value = getattr(l, field)
        if value is not None:
            v.append(f"{var}={_b(value)}")
    for field, var in (("porting_records", "DIAG_RECORDS"), ("trace_records", "DIAG_TRACE_RECORDS"), ("trace_mask", "DIAG_TRACE_MASK")):
        value = getattr(l, field)
        if value is not None:
            v.append(f"{var}={value}")
    if l.boot_report is not None:
        v.append(f"LOG_BOOT_REPORT={_b(l.boot_report)}")
    if l.report is not None:
        v.append(f"LOG_REPORT={l.report}")
    for field in ("report_window_ms", "report_settle_ms", "report_max_records"):
        value = getattr(l, field)
        if value is not None:
            v.append(f"LOG_{field.upper()}={value}")
    if l.report_context is not None:
        v.append(f"LOG_REPORT_CONTEXT={_b(l.report_context)}")
    if l.partition_mb is not None:
        v.append(f"LOG_PARTITION_MB={l.partition_mb}")
    if l.max_bytes is not None:
        v.append(f"LOG_MAX_BYTES={l.max_bytes}")
    if l.session is not None:
        v.append(f"LOG_SESSION={_b(l.session)}")
    if l.loader is not None:
        v.append(f"LOG_LOADER={_b(l.loader)}")
    if t.timeout is not None:
        v.append(f"SMOKE_TIMEOUT={t.timeout}")
    if t.input_delay is not None:
        v.append(f"SMOKE_INPUT_DELAY={t.input_delay}")
    s, fl = inst.stm32, inst.flash
    if s.flash_kb is not None:
        v.append(f"STM32_FLASH_KB={s.flash_kb}")
    if s.ram_kb is not None:
        v.append(f"STM32_RAM_KB={s.ram_kb}")
    if s.xuanwu is not None:
        v.append(f"STM32_XUANWU={_b(s.xuanwu)}")
    if s.qemu is not None:
        v.append(f"STM32_QEMU={_b(s.qemu)}")
    if s.bt_name is not None:
        v.append(f"STM32_BT_NAME={s.bt_name}")
    if s.bt_pin is not None:
        v.append(f"STM32_BT_PIN={s.bt_pin}")
    if s.bt_uuid is not None:
        v.append(f"STM32_BT_UUID={s.bt_uuid}")
    if s.bt_baud is not None:
        v.append(f"STM32_BT_BAUD={s.bt_baud}")
    if s.wifi_ssid is not None:
        v.append(f"STM32_WIFI_SSID={s.wifi_ssid}")
    if s.wifi_password is not None:
        v.append(f"STM32_WIFI_PASSWORD={s.wifi_password}")
    if fl.interface is not None:
        v.append(f"STM32_OPENOCD_INTERFACE={fl.interface}")
    if fl.transport is not None:
        v.append(f"STM32_OPENOCD_TRANSPORT={fl.transport}")
    if fl.adapter_khz is not None:
        v.append(f"STM32_OPENOCD_ADAPTER_KHZ={fl.adapter_khz}")
    if fl.serial is not None:
        variable = {"esptool": "ESPTOOL_PORT",
                    "hiburn": "HI3861_PORT"}.get(fl.tool, "STM32_CMSIS_DAP_SERIAL")
        v.append(f"{variable}={fl.serial}")
    v.extend(_target_vars(inst.target))
    return v


def _target_vars(t: TargetCfg) -> list[str]:
    """[target] -> the two TARGET_* variables make actually reads.

    Only what a makefile consumes is derived.  This used to emit all eleven
    TARGET_* fields, but nine of them were read by nothing at all: the console
    session, the reset pulse, the command injection and the expect matching are
    all driven by a20 from the dataclass, not by a recipe, and TARGET_SERIAL
    was defined in target-console.mk but read by no recipe either.  Emitting
    them made `a20 show-vars` claim make consumed a configuration it never
    saw, and the docs then documented that claim.

    The split is therefore deliberate and narrow: make owns writing the boot
    medium (`target-write-media`), so it gets the device and the images.
    Everything else is a20's own business and stays a20's own business.
    """
    v: list[str] = []
    if t.boot_media:
        v.append(f"TARGET_BOOT_MEDIA={' '.join(t.boot_media)}")
    if t.media_device is not None:
        v.append(f"TARGET_MEDIA_DEVICE={t.media_device}")
    return v
