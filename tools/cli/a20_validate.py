"""Semantic validation for instance manifests.

Mirrors the Makefile's own guards (arch/board/ABI/SMP/NOMMU constraints) plus
the cross-section rules for board-specific sections ([stm32], [flash],
[package]).  Capability arch matrices (which arch may nommu, swap, run the
xlator, ...) are read from components/trim.toml -- the same registry the
generated components/trim.mk feeds the Makefile, so instance validation and
the build cannot disagree.  Value-format policy that the Makefile already
enforces with $(error) — e.g. STM32 bluetooth field formats — stays
Makefile-owned; this module checks structure and compatibility only.
"""

from __future__ import annotations

import re
from pathlib import Path
from typing import Final, assert_never
from virtio_console_config import resolve as resolve_virtio_console

from a20_registry import (
    RegistryError,
    TrimRegistry,
    load_flash_backends,
    load_trim_registry,
)
from a20_instance import (
    ABI_CHOICES,
    ACTIVE_ARCHES,
    DRIVER_DEPLOYMENTS,
    KNOWN_ARCHES,
    PACKAGE_KINDS,
    PROFILES,
    RETIRED_ARCHES,
    QEMU_RUNNABLE_ARCHES,
    RELEASE_ARCH_ARTIFACTS,
    Instance,
    default_board,
    section_is_set,
)

_NAME_RE: Final = re.compile(r"[a-z0-9][a-z0-9_-]*")
_MEMORY_RE: Final = re.compile(r"[0-9]+[KMGT]")
# Accepts the readable short form a manifest writes (tcp::5555-:5555), the fully
# spelled QEMU form (hostfwd=tcp::5555-:5555=on), and an optional host address
# on either side.  The manifests use the short form; NetCfg rewrites it into
# the explicit form before it reaches the QEMU command line, so the validator
# has to be happy with what the author wrote, not with what QEMU ends up given.
_HOSTFWD_RE: Final = re.compile(
    r"(?:hostfwd=)?(?:tcp|udp):[^:,\s]*:\d*-[^:,\s]*:\d+(?:=(?:on|off))?")
# net.backend is passed to QEMU verbatim as the -netdev spec.  No whitespace
# can appear in a netdev spec (values are comma-separated), and the spec must
# carry id=net because the Makefile attaches the default NIC as
# -device ...,netdev=net -- any other id leaves that device pointing at
# nothing and QEMU fails long after the build.
_BACKEND_RE: Final = re.compile(r"[a-z][a-z0-9_-]*(,\S+)*")
_MAC_RE: Final = re.compile(r"(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}")
_IPV4_RE: Final = re.compile(r"(?:\d{1,3}\.){3}\d{1,3}")
_TIMEOUT_RE: Final = re.compile(r"[0-9]+s")

_UEFI_VARIANTS: Final = ("default", "text")
# "extra" was a fourth variant that resolved to `make vf2-extra`, which built
# the source-built extra.img.  That card differed from "sdcard" only by that
# disk, so with the disk gone the variant went too; vf2-sdcard now fills that
# partition from an apk world (VF2_WORLD).  Reject it here rather than letting
# a20 package pass validation and then fail inside make.
_FIT_SDCARD_VARIANTS: Final = ("minimal", "sdcard")
# "vbox" is the VirtualBox ISO, which is never written to a device.
# "rescue-usb" is the same ISO at a stable path a physical PC can boot
# from a USB stick, which is the only deployment route a thin client has.
_GRUB_ISO_VARIANTS: Final = ("vbox", "rescue-usb")


def _trim(inst: Instance, repo_root: Path, e: list[str]) -> TrimRegistry | None:
    """Load the trim registry, folding a load failure into the error list.

    Capability checks need the registry; without it they are skipped rather
    than guessed at, and the load error surfaces alongside the other
    findings instead of aborting the whole validation run.
    """
    try:
        return load_trim_registry(repo_root)
    except RegistryError as err:
        e.append(f"trim registry: {err} (see components/trim.toml)")
        return None


def validate_instance(inst: Instance, repo_root: Path) -> list[str]:
    """Semantic cross-checks mirroring the Makefile's own guards."""
    e: list[str] = []
    k, m, g, n, r, t = inst.kernel, inst.machine, inst.gui, inst.net, inst.rootfs, inst.test
    if k.ramfs_fastfetch and k.ramfs_user is not True:
        e.append("kernel.ramfs_fastfetch requires kernel.ramfs_user=true")
    if k.wifi_rtw89 and (inst.arch != "x86_64" or
                        k.ramfs_user is not True):
        e.append("kernel.wifi_rtw89 requires x86_64 and ramfs_user=true")
    if k.wifi_rtw89 and k.driver_deployment != "embedded" and (
            not k.ramfs_distro or "rtw89-pci" not in (r.drivers or ())):
        e.append("generic RTL8852BE requires a distro root with rtw89-pci in rootfs.drivers")
    if k.ramfs_gui_test and k.ramfs_user is not True:
        e.append("kernel.ramfs_gui_test requires kernel.ramfs_user=true")
    if k.ramfs_driver_test:
        if k.ramfs_gui_test is not True:
            e.append("kernel.ramfs_driver_test requires kernel.ramfs_gui_test=true")
        if k.ramfs_distro:
            e.append("kernel.ramfs_driver_test conflicts with kernel.ramfs_distro")
    if m.platform is not None and inst.board != "aarch64-efi":
        e.append("machine.platform requires board = aarch64-efi")
    if m.platform == "surface-laptop-7" and k.driver_deployment not in (None, "generic"):
        e.append("Surface Laptop 7 requires generic driver deployment")
    if k.wifi_wcn7850 and (inst.arch != "aarch64" or m.platform != "surface-laptop-7" or
                          k.driver_deployment not in (None, "generic") or k.ramfs_user is not True or
                          k.ramfs_distro is not True or "surface-wcn7850" not in (r.drivers or ())):
        e.append("kernel.wifi_wcn7850 requires Surface Laptop 7, generic drivers, a RAMFS distro boot, and surface-wcn7850 in rootfs.drivers")
    if k.ramfs_media and k.ramfs_user is not True:
        e.append("kernel.ramfs_media requires kernel.ramfs_user=true")
    if k.ramfs_distro:
        if k.ramfs_user is not True:
            e.append("kernel.ramfs_distro requires kernel.ramfs_user=true")
        if k.storage_read_only or k.external_root or k.ramfs_media:
            e.append("kernel.ramfs_distro conflicts with storage_read_only, external_root and ramfs_media")
        if k.nommu:
            e.append("kernel.ramfs_distro requires an MMU")
        if not r.world:
            e.append("kernel.ramfs_distro requires rootfs.world")
    if inst.arch in RETIRED_ARCHES:
        e.append(f"arch: '{inst.arch}' is retired from active builds; use a clean v0.18 checkout for historical reproduction")
    elif inst.arch not in KNOWN_ARCHES:
        e.append(f"arch: unsupported '{inst.arch}'; supported: {', '.join(ACTIVE_ARCHES)}")
    if not _NAME_RE.fullmatch(inst.name):
        e.append(f"name: '{inst.name}' must match {_NAME_RE.pattern}")
    if inst.board and not (repo_root / "kernel" / "arch" / inst.arch / "boards" / inst.board).is_dir():
        e.append(f"board: no kernel/arch/{inst.arch}/boards/{inst.board} directory")
    physical_arch = {"hi3861": "riscv32",
                     "pine-a64": "aarch64", "ls2k0300": "loongarch64",
                     "lichee-pi-zero": "arm32", "quartz64-zero": "aarch64", "rock5b": "aarch64",
                     "para-rk": "aarch64", "para-ec": "armv7m", "para-kvm": "armv7m",
                     "ox64": "riscv64",
                     "m0sense-bl702": "riscv32"}.get(inst.board)
    if physical_arch and inst.arch != physical_arch:
        e.append(f"board {inst.board}: requires arch = {physical_arch}")
    if inst.board == "m0sense-bl702" and (k.bringup is not True or k.nommu is not True):
        e.append("board m0sense-bl702: requires kernel.bringup=true and kernel.nommu=true (M-mode probe)")
    if inst.board == "hi3861" and (k.bringup is not True or k.nommu is not True):
        e.append("board hi3861: requires kernel.bringup=true and kernel.nommu=true (M-mode MCU kernel)")
    if inst.abi is not None and inst.abi not in ABI_CHOICES:
        e.append(f"abi: unsupported '{inst.abi}'; supported: {', '.join(ABI_CHOICES)}")
    if k.profile is not None and k.profile not in PROFILES:
        e.append(f"kernel.profile: unsupported '{k.profile}'; supported: {', '.join(PROFILES)}")
    if k.driver_deployment is not None and k.driver_deployment not in DRIVER_DEPLOYMENTS:
        e.append(f"kernel.driver_deployment: unsupported '{k.driver_deployment}'; "
                 f"supported: {', '.join(DRIVER_DEPLOYMENTS)}")
    try:
        resolve_virtio_console(k.virtio_console_profile, **{
            name: getattr(k, "virtio_console_" + name)
            for name in ("rx_slots", "tx_slots", "buffer_size", "ring_size")
        })
    except ValueError as error:
        e.append(f"kernel.{error}")
    trim = _trim(inst, repo_root, e)
    if trim is not None:
        _validate_capabilities(inst, trim, e)
    if m.vm_manager:
        if (inst.arch != "riscv64" or inst.abi == "native" or k.bringup or k.nommu or
                k.external_root or k.ramfs_user or g.enabled or r.world is not None):
            e.append("machine.vm_manager requires a riscv64 Linux/both headless base-image host")
        if k.driver_deployment == "embedded":
            e.append("machine.vm_manager requires generic driver deployment for virtio-console")
    if m.accel is not None and m.accel not in {"tcg", "kvm"}:
        e.append("machine.accel must be tcg or kvm")
    if m.tcg_tb_size_mb is not None:
        if m.accel != "tcg":
            e.append("machine.tcg_tb_size_mb requires machine.accel=tcg")
        if not 1 <= m.tcg_tb_size_mb <= 4096:
            e.append("machine.tcg_tb_size_mb must be between 1 and 4096 MiB")
    if m.console is not None and m.console not in {"serial", "virtio"}:
        e.append("machine.console must be serial or virtio")
    if m.console == "virtio":
        if (inst.arch != "x86_64" or inst.board != "qemu-virt-x86_64" or
                g.enabled or m.display_mode == "gui" or k.bringup or
                r.world is None or m.vm_manager):
            e.append("machine.console=virtio requires an x86_64 QEMU headless world instance")
        if k.driver_deployment == "embedded":
            e.append("machine.console=virtio requires generic driver deployment")
        if r.drivers is not None and "virtio-console" not in r.drivers:
            e.append("machine.console=virtio requires the virtio-console driver")
    if m.smp is not None:
        if m.smp < 1:
            e.append("machine.smp: must be >= 1")
        elif m.smp != 1 and not m.allow_unverified_smp:
            verified_arches = (trim.capabilities["smp-verified-qemu"].arches
                               if trim and "smp-verified-qemu" in trim.capabilities else ())
            verified = inst.arch in verified_arches and inst.board == default_board(inst.arch)
            if not verified:
                e.append(f"machine.smp={m.smp}: unverified for {inst.arch}/{inst.board}; "
                         "set machine.allow_unverified_smp = true only for explicit SMP bringup")
    if m.memory is not None and not _MEMORY_RE.fullmatch(m.memory):
        e.append(f"machine.memory: '{m.memory}' must match {_MEMORY_RE.pattern} (e.g. 1G)")
    if g.enabled:
        if k.bringup:
            e.append("gui.enabled: cannot combine with kernel.bringup (no rootfs in bringup mode)")
        if inst.arch not in QEMU_RUNNABLE_ARCHES:
            e.append(f"gui.enabled: no QEMU GUI path for {inst.arch}")
    for size_name, size in (("size_mb", r.size_mb),
                            ("ext4_size_mb", r.ext4_size_mb),
                            ("world_size_mb", r.world_size_mb)):
        if size is not None and size < 1:
            e.append(f"rootfs.{size_name}: must be >= 1")
    l = inst.log
    if l.level is not None and l.level not in ("debug", "info", "warn", "err"):
        e.append(f"log.level: '{l.level}' must be debug|info|warn|err")
    if l.mode is not None and l.mode not in ("auto", "partition", "rootfs", "ram", "esp"):
        e.append(f"log.mode: '{l.mode}' must be auto|partition|rootfs|ram|esp")
    if l.report is not None and l.report not in ("off", "error", "always"):
        e.append(f"log.report: '{l.report}' must be off|error|always")
    if (l.porting_report or l.trace) and k.profile == "mcu":
        e.append("log.porting_report/trace: requires a full kernel profile")
    if l.trace_boot and l.trace is not True:
        e.append("log.trace_boot: requires log.trace=true")
    for field in ("porting_records", "trace_records"):
        value = getattr(l, field)
        if value is not None and not 16 <= value <= 1024:
            e.append(f"log.{field}: must be between 16 and 1024")
    if l.trace_mask is not None and not 1 <= l.trace_mask <= 63:
        e.append("log.trace_mask: must be between 1 and 63")
    if l.boot_report is False and l.report in ("error", "always"):
        e.append("log.report: automatic display requires log.boot_report=true")
    if (l.boot_report is True or l.report in ("error", "always")) and k.profile == "mcu":
        e.append("log.boot_report: requires a full kernel profile, not MCU")
    if l.boot_report is True and l.enabled is False:
        e.append("log.boot_report: requires log.enabled=true")
    for field, upper in (("report_window_ms", 120000), ("report_settle_ms", 10000),
                         ("report_max_records", 48)):
        value = getattr(l, field)
        if value is not None and not 0 <= value <= upper:
            e.append(f"log.{field}: must be between 0 and {upper}")
    if l.report in ("error", "always") and (l.enabled is False or l.console is False):
        e.append("log.report: screen diagnostics require log.enabled and log.console")
    if l.partition_mb is not None and not 0 <= l.partition_mb <= 4096:
        e.append("log.partition_mb: must be between 0 and 4096")
    if l.max_bytes is not None and not 65536 <= l.max_bytes <= 268435456:
        e.append("log.max_bytes: must be between 65536 and 268435456")
    if l.enabled is False and l.persistent is True:
        e.append("log.persistent: cannot be true when log.enabled is false")
    if l.persistent and inst.kernel.profile == "mcu":
        e.append("log.persistent: MCU profiles have no block/filesystem stack")
    if l.partition_mb == 0 and l.mode == "partition":
        e.append("log.mode=partition requires log.partition_mb > 0")
    if l.loader and inst.arch not in ("x86_64", "aarch64"):
        e.append("log.loader: UEFI ESP breadcrumb is implemented only for "
                 "x86_64 and aarch64")
    if n.hostfwd is not None:
        for fwd in n.hostfwd:
            if not _HOSTFWD_RE.fullmatch(fwd):
                e.append(f"net.hostfwd: '{fwd}' must look like tcp::5555-:5555")
    # The [net] backend fields configure the generic QEMU NIC; there is no
    # such device on a bringup build (no -netdev is emitted) or on a
    # non-QEMU-runnable arch (armv7m launches through tools/mk/stm32.mk).
    if n.backend is not None or n.mac is not None or n.guest_ip is not None:
        if k.bringup:
            e.append("net.backend/mac/guest_ip: no NIC exists in bringup mode "
                     "(kernel.bringup builds emit no -netdev)")
        elif inst.arch not in QEMU_RUNNABLE_ARCHES:
            e.append(f"net.backend/mac/guest_ip: unsupported for {inst.arch}; "
                     f"supported: {', '.join(QEMU_RUNNABLE_ARCHES)}")
    if n.mac is not None:
        if not _MAC_RE.fullmatch(n.mac):
            e.append(f"net.mac: '{n.mac}' must look like 52:54:00:12:34:01")
        elif int(n.mac[:2], 16) & 1:
            e.append(f"net.mac: '{n.mac}' is a multicast address (low bit of "
                     "the first octet must be 0)")
    if n.backend is not None:
        if not _BACKEND_RE.fullmatch(n.backend):
            e.append(f"net.backend: '{n.backend}' must be a comma-separated "
                     "QEMU -netdev spec without whitespace")
        elif not re.search(r"(?:^|,)id=net(?:,|$)", n.backend):
            e.append(f"net.backend: '{n.backend}' must carry id=net (the "
                     "default NIC attaches as -device ...,netdev=net)")
        if n.hostfwd:
            e.append("net.backend: cannot combine with net.hostfwd (hostfwd "
                     "only exists on the default user backend this replaces)")
    for field, value in (("guest_ip", n.guest_ip),
                         ("guest_netmask", n.guest_netmask),
                         ("guest_gateway", n.guest_gateway)):
        if value is None:
            continue
        octets = value.split(".")
        if not _IPV4_RE.fullmatch(value) or any(int(o) > 255 for o in octets):
            e.append(f"net.{field}: '{value}' must be a dotted-quad IPv4 address")
    if n.guest_netmask is not None and n.guest_ip is None:
        e.append("net.guest_netmask: only meaningful together with net.guest_ip")
    if n.guest_gateway is not None and n.guest_ip is None:
        e.append("net.guest_gateway: only meaningful together with net.guest_ip")
    # Protocol stack selection.  These mirror the Makefile guards so `a20 check`
    # fails before a build spends time on an impossible combination.  Keep the
    # two in sync: the Makefile is still authoritative for plain `make`.
    if n.stack is not None and n.stack not in ("lwip", "native", "bsd", "none"):
        e.append(f"net.stack: '{n.stack}' must be lwip, native, bsd or none")
    if n.lanes is not None and n.lanes < 1:
        e.append("net.lanes: must be >= 1")
    if n.resource_profile is not None and n.resource_profile not in (1, 2, 3):
        e.append("net.resource_profile: must be 1 (embedded), 2 (default) or 3 (server)")
    if n.conntrack_entries is not None:
        if n.stack != "bsd":
            e.append("net.conntrack_entries: requires net.stack = bsd")
        if n.conntrack_entries not in (256, 512, 1024, 2048, 4096, 8192, 16384):
            e.append("net.conntrack_entries: must be a power of two from 256 to 16384")
    if n.role is not None and n.role not in ("host", "router"):
        e.append(f"net.role: '{n.role}' must be host or router")
    if n.stack == "bsd":
        if inst.arch not in ("x86_64", "aarch64", "riscv64", "loongarch64"):
            e.append("net.stack=bsd: requires a supported 64-bit arch; 32-bit targets use lwip")
        if n.lanes is not None and n.lanes != 1:
            e.append("net.stack=bsd: uses one serialized executor; net.lanes must be 1")
        if n.resource_profile is not None and n.resource_profile != 2:
            e.append("net.stack=bsd: only NET_PROFILE=2 has budget evidence")
    if n.stack == "lwip" and n.lanes is not None and n.lanes != 1:
        e.append("net.stack=lwip: pristine lwIP requires net.lanes = 1")
    if n.stack == "none":
        if n.role == "router":
            e.append("net.stack=none: router mode needs a TCP/IP backend")
        if k.profile != "mcu":
            e.append("net.stack=none: only the mcu kernel profile may omit TCP/IP")
    if n.role == "router" and n.stack in ("none",):
        e.append("net.role=router: requires lwip, native or bsd")
    if t.timeout is not None and not _TIMEOUT_RE.fullmatch(t.timeout):
        e.append(f"test.timeout: '{t.timeout}' must match {_TIMEOUT_RE.pattern} (e.g. 45s)")
    has_test = any(x is not None for x in (t.timeout, t.input_delay, t.commands,
                                         t.expect, t.require_clean_exit))
    if has_test and not t.expect:
        # Without expect the gate can only ever pass vacuously, so require it
        # here rather than letting `a20 test` discover it after the build.
        e.append("test.expect: required when [test] is present (a gate with no "
                 "expect substring can only pass vacuously)")
    for field_name, entries in (("test.commands", t.commands), ("test.expect", t.expect),
                                ("machine.extra_qemu", m.extra_qemu),
                                ("rootfs.drivers", r.drivers)):
        if entries is not None and any(not s for s in entries):
            e.append(f"{field_name}: entries must be non-empty strings")
    if r.world is not None and not (repo_root / "packages" / "world" / f"{r.world}.world").is_file():
        e.append(f"rootfs.world: no packages/world/{r.world}.world")
    if r.world is not None:
        if k.bringup:
            e.append("rootfs.world: cannot combine with kernel.bringup (world images carry userspace)")
        if inst.arch == "armv7m":
            e.append(f"rootfs.world: apk world images are only supported on hosted arches, not {inst.arch}")
        if has_test:
            e.append("rootfs.world: cannot combine with [test] (world images boot via run-world, "
                     "which the a20 test harness does not drive)")
    if r.world is None:
        if r.world_size_mb is not None:
            e.append("rootfs.world_size_mb: only meaningful together with rootfs.world")
        if r.alpine is not None:
            e.append("rootfs.alpine: only meaningful together with rootfs.world")
    if has_test and g.enabled:
        e.append("test.*: the a20 test harness drives the serial console and "
                 "cannot combine with gui.enabled")
    _validate_board_sections(inst, e, repo_root)
    for field in ("prompt_timeout", "command_timeout"):
        value = getattr(inst.handoff, field)
        if value is not None and (not _TIMEOUT_RE.fullmatch(value) or int(value[:-1]) <= 0):
            e.append(f"handoff.{field}: expected a positive duration, e.g. '30s'")
    _validate_target(inst, e)
    return e


def _validate_capabilities(inst: Instance, trim: TrimRegistry, e: list[str]) -> None:
    """Capability requests vs the components/trim.toml matrices.

    The Makefile force-disables a capability outside its arch list; these
    checks reject the request at check time instead, so an instance never
    carries a knob the build silently drops.  Profile implications are
    checked too: the Makefile forces PROFILE=mcu (with its nommu/bringup
    implications) for a profile arch regardless of what the manifest says,
    so a conflicting kernel.profile would be ignored -- saying so here beats
    a build that quietly does something else.
    """
    k = inst.kernel
    mcu = trim.profiles.get("mcu")
    mcu_arches = mcu.arches if mcu else ()
    mcu_selected = bool(mcu and mcu.matches(inst.arch, inst.board))
    if k.profile == "mcu" and not mcu_selected:
        e.append(f"kernel.profile: mcu is only supported for {', '.join(mcu_arches)} "
                 f"or declared [profile.mcu].boards in components/trim.toml, not {inst.arch}/{inst.board}")
    if mcu_selected and k.profile is not None and k.profile != "mcu":
        e.append(f"kernel.profile: '{k.profile}' would be ignored -- arch {inst.arch} is "
                 "forced to profile mcu by [profile.mcu] selectors in components/trim.toml")
    if mcu_selected:
        if k.nommu is False or k.bringup is False:
            e.append("MCU profile forces kernel.nommu=true and kernel.bringup=true")
        if inst.arch == "riscv32":
            if inst.abi != "native":
                e.append("RV32 M-mode MCU requires abi=native")
            if (inst.machine.smp or 1) != 1:
                e.append("RV32 M-mode MCU requires machine.smp=1")
    if k.nommu and inst.arch not in _cap_arches(trim, "nommu"):
        e.append(f"kernel.nommu: unsupported for {inst.arch}; supported: "
                 f"{', '.join(_cap_arches(trim, 'nommu'))}")
    if k.swap and inst.arch not in _cap_arches(trim, "swap"):
        e.append(f"kernel.swap: unsupported for {inst.arch}; supported: "
                 f"{', '.join(_cap_arches(trim, 'swap'))}")
    if k.ramfs_user and inst.arch not in _cap_arches(trim, "ramfs-user"):
        e.append(f"kernel.ramfs_user: supported only for "
                 f"{', '.join(_cap_arches(trim, 'ramfs-user'))}")


def _cap_arches(trim: TrimRegistry, name: str) -> tuple[str, ...]:
    cap = trim.capabilities.get(name)
    return cap.arches if cap else ()


def _validate_target(inst: Instance, e: list[str]) -> None:
    """Rules for [target], the physical board behind the serial cable.

    The theme is that a deploy must be able to fail.  Every field that could
    make the check vacuous -- a board with no console, commands with nothing to
    assert -- is rejected here rather than discovered after a power cycle.
    """
    t = inst.target
    if not section_is_set(t):
        return
    if t.serial is None:
        e.append("target.serial: required when [target] is present; a physical target "
                 "with no console cannot be observed or verified")
    if t.baud is not None and t.baud <= 0:
        e.append("target.baud: must be a positive integer")
    if t.boot_wait is not None and t.boot_wait < 0:
        e.append("target.boot_wait: must not be negative")
    if t.boot_timeout is not None and not _TIMEOUT_RE.fullmatch(t.boot_timeout):
        e.append(f"target.boot_timeout: expected e.g. '90s', got '{t.boot_timeout}'")
    if t.commands is not None and not t.expect:
        e.append("target.expect: required when target.commands is set; without it the "
                 "on-board check can only pass vacuously")
    if t.console_check is not None and not t.console_check:
        e.append("target.console_check: present but empty")
    if t.log is not None and Path(t.log).is_absolute():
        e.append("target.log: must be a repository-relative path, so console logs stay "
                 "portable between machines")
    if t.boot_media is not None and not t.boot_media:
        e.append("target.boot_media: present but empty")
    if t.expect is not None and t.commands is None and t.console_check is None:
        e.append("target.expect: nothing would be running to observe; set target.commands "
                 "or target.console_check as well")


def _validate_flash(inst: Instance, e: list[str], repo_root: Path) -> None:
    """Resolve [flash].tool against the backend registry and check the board.

    A board/backend mismatch is reported here, at `a20 check` time, rather than
    left to the flash action: the build is long and the mistake is destructive,
    so it must be caught before either.
    """
    if not section_is_set(inst.flash):
        return
    tool = inst.flash.tool
    if tool is None:
        e.append("flash.tool: required when [flash] is present")
        return
    try:
        backends = load_flash_backends(repo_root)
    except RegistryError as err:
        e.append(f"flash.tool: cannot resolve backends: {err}")
        return
    backend = next((b for b in backends if b.name == tool), None)
    if backend is None:
        supported = ", ".join(sorted(b.name for b in backends)) or "(none)"
        e.append(f"flash.tool: '{tool}' is not a registered backend; "
                 f"see components/flash-backends.toml (registered: {supported})")
        return
    if inst.board not in backend.boards:
        e.append(f"flash.tool: backend '{tool}' is not validated for board "
                 f"'{inst.board}'; it covers {', '.join(backend.boards)}")
        return
    if tool == "esptool" and any(getattr(inst.flash, field) is not None for field in ("interface", "transport", "adapter_khz")):
        e.append("flash: esptool uses serial; interface/transport/adapter_khz belong to OpenOCD")
    mismatch = backend.geometry_mismatch(inst.stm32.flash_kb, inst.stm32.ram_kb)
    if mismatch:
        e.append(f"flash.tool: backend '{tool}' is written for a different flash geometry "
                 f"than this manifest declares ({mismatch})")


def _validate_board_sections(inst: Instance, e: list[str], repo_root: Path) -> None:
    """Cross-section rules for [stm32], [flash], and [package]."""
    if section_is_set(inst.stm32) and inst.arch != "armv7m":
        e.append("stm32.*: only valid for arch = \"armv7m\"")
    _validate_flash(inst, e, repo_root)
    p = inst.package
    if not section_is_set(p):
        return
    if p.kind is None:
        e.append("package.kind: required when [package] is present")
        return
    if p.kind not in PACKAGE_KINDS:
        e.append(f"package.kind: unsupported '{p.kind}'; supported: {', '.join(PACKAGE_KINDS)}")
        return
    match p.kind:
        case "grub-iso":
            if inst.arch != "x86_64":
                e.append("package.kind grub-iso: requires arch = \"x86_64\"")
            if (p.variant or "vbox") not in _GRUB_ISO_VARIANTS:
                e.append(f"package.variant: unsupported '{p.variant}' for grub-iso; "
                         f"supported: {', '.join(_GRUB_ISO_VARIANTS)}")
        case "grub-disk":
            if inst.arch != "x86_64":
                e.append("package.kind grub-disk: requires arch = \"x86_64\"")
            if p.variant is not None:
                e.append("package.variant: not used for grub-disk")
            # The whole point is a disk to write, so a manifest that packages one
            # and names no device has nothing to do with it.
            if not inst.target.boot_media or not inst.target.media_device:
                e.append("package.kind grub-disk: needs target.boot_media and "
                         "target.media_device, since the image is meant to be "
                         "written to a disk")
        case "uefi-disk":
            if inst.arch != "x86_64":
                e.append("package.kind uefi-disk: requires arch = \"x86_64\"")
            if p.variant not in (None, "world"):
                e.append("package.variant: uefi-disk supports only world or no variant")
            if p.variant == "world" and (not inst.kernel.ramfs_distro or not inst.rootfs.world):
                e.append("package.variant world requires kernel.ramfs_distro=true and rootfs.world")
            # Same reasoning as grub-disk: the artifact is a disk to write, so a
            # manifest that names no device has nothing to do with it.
            if not inst.target.boot_media or not inst.target.media_device:
                e.append("package.kind uefi-disk: needs target.boot_media and "
                         "target.media_device, since the image is meant to be "
                         "written to a disk")
        case "uefi-image":
            if inst.board not in ("virtualbox-aarch64", "aarch64-efi"):
                e.append("package.kind uefi-image: requires virtualbox-aarch64 or aarch64-efi")
            variant = p.variant or "default"
            if inst.board == "aarch64-efi":
                if variant not in ("default", "text", "gui", "drivers", "world"):
                    e.append("aarch64-efi uefi-image supports default, text, gui, drivers and world")
                if variant not in ("default", "text") and (
                        not inst.kernel.ramfs_user or
                        inst.kernel.driver_deployment not in (None, "generic")):
                    e.append("aarch64-efi graphics requires RAMFS and generic driver deployment")
                if variant == "world" and not inst.kernel.ramfs_distro:
                    e.append("aarch64-efi uefi-image world requires kernel.ramfs_distro")
                if variant != "world" and inst.kernel.ramfs_distro:
                    e.append("aarch64-efi ramfs_distro requires uefi-image world")
            elif variant not in _UEFI_VARIANTS:
                e.append(f"package.variant: unsupported '{variant}' for uefi-image; "
                         f"supported: {', '.join(_UEFI_VARIANTS)}")
        case "fit-sdcard":
            if inst.board != "visionfive2":
                e.append("package.kind fit-sdcard: requires board = \"visionfive2\"")
            if p.variant not in _FIT_SDCARD_VARIANTS:
                e.append(f"package.variant: required for fit-sdcard; "
                         f"supported: {', '.join(_FIT_SDCARD_VARIANTS)}")
        case "release":
            if inst.arch not in RELEASE_ARCH_ARTIFACTS:
                e.append(f"package.kind release: supported arches: {', '.join(RELEASE_ARCH_ARTIFACTS)}")
            if p.variant is not None:
                e.append("package.variant: not used for release")
        case "kernel-bundle":
            # This kind exists for boards with no writable medium, so boot_media
            # alongside it would leave nothing to write the bundle to.
            if inst.target.boot_media:
                e.append("package.kind kernel-bundle: not used with "
                         "target.boot_media; this kind exists for boards with no medium")
        case "board-sdcard":
            if inst.board not in {"pine-a64", "licheerv-nano", "lichee-pi-zero", "quartz64-zero", "rock5b", "ox64"}:
                e.append("package.kind board-sdcard: no packager for this board")
            if p.variant is not None and not (inst.board == "quartz64-zero" and p.variant == "video"):
                e.append("package.variant: board-sdcard only supports quartz64-zero video")
        case unreachable:
            assert_never(unreachable)
    if p.kind != "release" and (p.kernel_out is not None or p.disk_out is not None):
        e.append("package.kernel_out/disk_out: only used with package.kind = \"release\"")
