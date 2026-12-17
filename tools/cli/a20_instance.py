"""Instance manifest model and parser.

An instance manifest is a TOML file under instances/ declaring ONE
buildable/runnable A20OS configuration. This module is the trust boundary:
raw TOML dicts enter through parse_instance() and leave as a frozen
Instance; everything downstream works only with the typed model.
Semantic validation lives in a20_validate.py, make-variable derivation in
a20_derive.py.
"""

from __future__ import annotations

import re
import tomllib
from dataclasses import dataclass, fields
from pathlib import Path
from typing import Final, assert_never

KNOWN_ARCHES: Final = (
    "riscv64", "loongarch64", "aarch64", "x86_64",
    "arm32", "riscv32", "ppc64le", "armv7m", "loongarch32",
)
RETIRED_ARCHES: Final = frozenset(("loongarch32", "ppc64le"))
ACTIVE_ARCHES: Final = tuple(arch for arch in KNOWN_ARCHES if arch not in RETIRED_ARCHES)
# Arches bootable through the generic QEMU _run_impl flow. armv7m runs
# through the stm32vldiscovery path ([stm32] qemu = true), so it is not in
# this list. Retired architectures are intentionally excluded.
QEMU_RUNNABLE_ARCHES: Final = (
    "riscv64", "loongarch64", "aarch64", "x86_64", "arm32", "riscv32",
)
PHYSICAL_ONLY_BOARDS: Final = frozenset({
    "hi3861", "pine-a64", "licheerv-nano", "ls2k0300", "m0sense-bl702",
    "lichee-pi-zero", "quartz64-zero", "rock5b", "para-rk", "ox64",
})
# Capability arch matrices (nommu, swap, xlator, ramfs-user, smp-verified-qemu)
# moved to components/trim.toml -- the same registry the Makefile consumes via
# components/trim.mk.  a20_validate reads them from there, so instance
# validation and the build cannot drift apart.
ABI_CHOICES: Final = ("linux", "native", "both")
DRIVER_DEPLOYMENTS: Final = ("generic", "embedded")
PROFILES: Final = ("full", "benchmark", "mcu")
PACKAGE_KINDS: Final = ("grub-iso", "grub-disk", "uefi-disk", "uefi-image",
                     "fit-sdcard", "release", "kernel-bundle", "board-sdcard")
PREPARE_TARGETS: Final = {"pine-a64": "pine-a64-prepare",
                          "licheerv-nano": "licheerv-nano-prepare",
                          "lichee-pi-zero": "lichee-pi-zero-prepare",
                          "quartz64-zero": "quartz64-zero-prepare",
                          "rock5b": "rock5b-prepare",
                          "ox64": "ox64-prepare",
                          "m0sense-bl702": "m0sense-recovery-assets",
                          "esp32-c3": "esp32-c3-prepare",
                          "hi3861": "hi3861-prepare"}
RELEASE_ARCH_ARTIFACTS: Final = {
    "riscv64": ("kernel-rv", "disk.img"),
    "loongarch64": ("kernel-la", "disk-la.img"),
}


@dataclass(frozen=True, slots=True)
class InstanceError(Exception):
    """Structural parse failure of one manifest; carries every error found."""

    errors: tuple[str, ...]

    def __str__(self) -> str:
        return "\n".join(f"  - {e}" for e in self.errors)


@dataclass(frozen=True, slots=True)
class KernelCfg:
    virtio_console_profile: str | None = None
    virtio_console_rx_slots: int | None = None
    virtio_console_tx_slots: int | None = None
    virtio_console_buffer_size: int | None = None
    virtio_console_ring_size: int | None = None
    profile: str | None = None
    opt: str | None = None
    user_opt: str | None = None
    bringup: bool | None = None
    nommu: bool | None = None
    driver_deployment: str | None = None
    ubsan: bool | None = None
    swap: bool | None = None
    werror: bool | None = None
    cooperative_boot: bool | None = None
    storage_read_only: bool | None = None
    external_root: bool | None = None
    fdtable_chunked: bool | None = None
    native_handle_quota: int | None = None
    ramfs_user: bool | None = None
    ramfs_fastfetch: bool | None = None
    wifi_rtw89: bool | None = None
    wifi_wcn7850: bool | None = None
    ramfs_media: bool | None = None
    ramfs_distro: bool | None = None
    ramfs_gui_test: bool | None = None
    ramfs_driver_test: bool | None = None
    selftests: bool | None = None


@dataclass(frozen=True, slots=True)
class LogCfg:
    """Persistent/structured logging policy for one instance.

    These are build-time defaults; `a20.log.*` kernel command-line arguments can
    override logging and Boot Report defaults for a single boot.
    """

    enabled: bool | None = None
    level: str | None = None          # debug | info | warn | err
    console: bool | None = None
    persistent: bool | None = None
    mode: str | None = None           # auto | partition | rootfs | ram | esp
    metrics: bool | None = None         # compile aggregate performance counters (default true)
    porting_report: bool | None = None  # bounded boot/driver attempt ledger
    porting_records: int | None = None  # 16..1024
    trace: bool | None = None           # compile bounded event tracing
    trace_records: int | None = None    # per CPU, 16..1024
    trace_boot: bool | None = None      # start at clock-ready, otherwise inactive
    trace_mask: int | None = None       # boot=1 driver=2 irq=4 io=8 sched=16 user=32
    boot_report: bool | None = None   # compile support; default inferred from automatic mode
    report: str | None = None         # off | error | always (screen diagnostics)
    report_window_ms: int | None = None  # bounded observation window (default 10000)
    report_settle_ms: int | None = None  # collect follow-up after an error (default 500)
    report_max_records: int | None = None  # 0..48; zero selects a summary only
    report_context: bool | None = None  # include informational context (default true)
    partition_mb: int | None = None   # dedicated "A20OS log" GPT partition
    max_bytes: int | None = None      # per-boot JSONL cap
    session: bool | None = None       # L3 session log
    loader: bool | None = None        # L0 UEFI ESP breadcrumb


@dataclass(frozen=True, slots=True)
class MachineCfg:
    platform: str | None = None
    console: str | None = None
    vm_manager: bool | None = None
    accel: str | None = None
    tcg_tb_size_mb: int | None = None
    smp: int | None = None
    memory: str | None = None
    allow_unverified_smp: bool | None = None
    extra_qemu: tuple[str, ...] | None = None
    gpu_3d: bool | None = None
    display_mode: str | None = None


@dataclass(frozen=True, slots=True)
class GuiCfg:
    enabled: bool | None = None
    display: str | None = None
    audio_driver: str | None = None
    audio_device: str | None = None


@dataclass(frozen=True, slots=True)
class NetCfg:
    hostfwd: tuple[str, ...] | None = None
    # NIC MAC for the default virtio-net device.  QEMU's built-in default is
    # the same 52:54:00:12:34:56 for every guest, which collides the moment two
    # instances share one L2 segment (the cluster UDP demo does exactly that),
    # so any instance meant to coexist must declare its own.
    mac: str | None = None
    # Full QEMU netdev spec (without the `-netdev` prefix) replacing the
    # default SLIRP user backend.  Must carry `id=net`, because the Makefile
    # attaches the default NIC as -device ...,netdev=net.  Mutually exclusive
    # with hostfwd, which only exists on the user backend.
    backend: str | None = None
    # Protocol stack for this instance: "lwip", "native", "bsd" or "none".
    # This is NOT the QEMU netdev spec above.  It is derived into NET_STACK and
    # baked into the kernel as CONFIG_NET_BACKEND_NAME; a name that is not
    # compiled in is a hard error at boot, never a fallback.
    stack: str | None = None
    # Execution concurrency (NET_LANES) and resource tier (NET_PROFILE 1/2/3).
    # They are independent: lanes do not change budgets, and a tier does not
    # select a stack.
    lanes: int | None = None
    resource_profile: int | None = None
    conntrack_entries: int | None = None
    # "host" or "router"; router requires a TCP/IP backend.
    role: str | None = None
    # Guest-side static IPv4, handed to the kernel as a20.* boot arguments
    # (kernel/net/control/net_config.c).  Only meaningful together with guest_ip, and
    # only on architectures with a QEMU -append path.
    guest_ip: str | None = None
    guest_netmask: str | None = None
    guest_gateway: str | None = None

    def qemu_hostfwd(self) -> str:
        """[net].hostfwd as QEMU wants it on the -netdev command line.

        Two rewrites happen here, once, so no caller can forget either.

        The first is the `hostfwd=` key and the explicit `=on`.  QEMU 9
        deprecated the bare short form and QEMU 10 rejects it outright, so every
        instance that declared a forward died before the guest ever booted,
        with

            qemu-system-riscv64: -netdev user,id=net,tcp::2222-:22:
              Invalid parameter 'tcp::2222-:22'

        The second is the guest address.  QEMU 10 requires the guest half of a
        rule to name one, and `tcp::2222-:22` -- the readable short form, and
        what instances/server-riscv64.toml writes -- does not:

            qemu-system-riscv64: -netdev user,id=net,hostfwd=tcp::2222-:22=on:
              Missing guest address

        An empty *host* address is fine (QEMU reads it as "every interface"); an
        empty guest address is not.  So the short form's implicit guest address
        is filled in with the one the tree's own boards boot with under QEMU's
        slirp, 10.0.2.15 -- see the `a20.ip=` default in
        kernel/arch/x86_64/boards/qemu-virt-x86_64/board.c and the -append line shared by
        the targets in tools/mk/targets-smoke.mk.  A manifest whose guest has some
        other address already spells it out, and this leaves that alone.

        The spelling that works is the one smoke-netfilter-nat measures:
        `hostfwd=tcp:127.0.0.1:18081-10.0.2.15:18081` -- no `=on`, because the
        key already disambiguates the value, and no colon before the guest
        address, because with one QEMU parses the guest half as [addr]:port, the
        address field swallows the host part, and the port comes out as "10".
        """
        return ",".join(_qemu_hostfwd(f) for f in (self.hostfwd or ()))


# The guest address a manifest forward means when it does not name one.
GUEST_ADDR_DEFAULT: Final = "10.0.2.15"

# proto:hostaddr:hostport-guestaddr:guestport, with either address optional and
# an explicit =on/=off tolerated.  An entry that already names its own
# `hostfwd=` key is left alone, so a manifest can always be explicit.
_HOSTFWD_SHORT_RE: Final = re.compile(
    r"^(?P<proto>tcp|udp):(?P<haddr>[^:]*):(?P<hport>\d+)"
    r"-(?P<gaddr>[^:]*):(?P<gport>\d+)(?:=(?:on|off))?$")


def _qemu_hostfwd(entry: str) -> str:
    rule = entry.strip()
    if rule.startswith("hostfwd="):
        return rule
    m = _HOSTFWD_SHORT_RE.match(rule)
    if m is None:
        # Not a rule this function understands.  Pass it through with the key
        # spelled out and let `a20 check` report it, rather than rewriting a
        # shape it did not recognise into a different broken shape.
        return f"hostfwd={rule}"
    if not m.group("gaddr"):
        rule = (f"{m.group('proto')}:{m.group('haddr')}:{m.group('hport')}"
                f"-{GUEST_ADDR_DEFAULT}:{m.group('gport')}")
    return f"hostfwd={rule}=on"


@dataclass(frozen=True, slots=True)
class RootfsCfg:
    size_mb: int | None = None
    ext4_size_mb: int | None = None
    world: str | None = None
    world_size_mb: int | None = None
    alpine: bool | None = None
    early_drivers: tuple[str, ...] | None = None
    drivers: tuple[str, ...] | None = None


@dataclass(frozen=True, slots=True)
class TestCfg:
    timeout: str | None = None
    input_delay: int | None = None
    commands: tuple[str, ...] | None = None
    expect: tuple[str, ...] | None = None
    require_clean_exit: bool | None = None


@dataclass(frozen=True, slots=True)
class Stm32Cfg:
    """STM32F103 (armv7m) board variant knobs; map to STM32_* make variables."""

    flash_kb: int | None = None
    ram_kb: int | None = None
    xuanwu: bool | None = None
    qemu: bool | None = None
    bt_name: str | None = None
    bt_pin: str | None = None
    bt_uuid: str | None = None
    bt_baud: int | None = None
    wifi_ssid: str | None = None
    wifi_password: str | None = None


@dataclass(frozen=True, slots=True)
class FlashCfg:
    """Hardware flashing configuration for `a20 flash`."""

    tool: str | None = None
    interface: str | None = None
    transport: str | None = None
    adapter_khz: int | None = None
    serial: str | None = None


@dataclass(frozen=True, slots=True)
class PackageCfg:
    """Artifact packaging configuration for `a20 package`."""

    kind: str | None = None
    variant: str | None = None
    kernel_out: str | None = None
    disk_out: str | None = None


@dataclass(frozen=True, slots=True)
class TargetCfg:
    """Physical target for `a20 console` / `a20 deploy`.

    Every other section describes either the build or a QEMU guest.  This one
    describes the board on the other side of the serial cable: where its console
    is, how to make it reboot, and what its boot log must contain before the
    board counts as up.  Its presence is what makes an instance a physical
    target, so there is no `kind` field to disagree with.
    """

    serial: str | None = None
    baud: int | None = None
    reset: str | None = None
    boot_wait: int | None = None
    boot_timeout: str | None = None
    console_check: tuple[str, ...] | None = None
    commands: tuple[str, ...] | None = None
    expect: tuple[str, ...] | None = None
    boot_media: tuple[str, ...] | None = None
    media_device: str | None = None
    log: str | None = None


@dataclass(frozen=True, slots=True)
class HandoffCfg:
    """Firmware RAM-loading recipe, used by manual and automatic handoff.

    Firmware may read a card even before the kernel has a block driver. The
    packaged recipe records exact commands; --auto-handoff executes supported
    recipes over one verified serial session without persisting firmware state.
    """

    method: str | None = None
    server: str | None = None
    load_addr: str | None = None
    commands: tuple[str, ...] | None = None
    note: str | None = None
    prompt_timeout: str | None = None
    command_timeout: str | None = None


@dataclass(frozen=True, slots=True)
class Instance:
    name: str
    arch: str
    board: str
    description: str | None
    abi: str | None
    kernel: KernelCfg
    log: LogCfg
    machine: MachineCfg
    gui: GuiCfg
    net: NetCfg
    rootfs: RootfsCfg
    test: TestCfg
    stm32: Stm32Cfg
    flash: FlashCfg
    package: PackageCfg
    target: TargetCfg
    handoff: HandoffCfg
    source: Path


CfgSection = (KernelCfg | LogCfg | MachineCfg | GuiCfg | NetCfg | RootfsCfg
               | TestCfg | Stm32Cfg | FlashCfg | PackageCfg | TargetCfg
               | HandoffCfg)


def section_is_set(cfg: CfgSection) -> bool:
    """True when any field of a config section dataclass was set in the manifest."""
    return any(getattr(cfg, f.name) is not None for f in fields(cfg))


def default_board(arch: str) -> str:
    if arch == "armv7m":
        return "stm32f103"
    return f"qemu-virt-{arch}"


_TOP_SPECS: Final = {"name": "str", "description": "str", "arch": "str", "board": "str", "abi": "str"}
_SECTION_SPECS: Final = {
    "kernel": {f: ("bool" if f in {
        "bringup", "nommu", "ubsan", "swap", "werror",
        "cooperative_boot", "storage_read_only", "external_root", "ramfs_user",
        "fdtable_chunked",
        "ramfs_fastfetch", "ramfs_media", "ramfs_distro", "ramfs_gui_test",
        "ramfs_driver_test", "wifi_rtw89", "wifi_wcn7850", "selftests",
    } else "int" if f in {
        "virtio_console_rx_slots", "virtio_console_tx_slots",
        "virtio_console_buffer_size", "virtio_console_ring_size",
        "native_handle_quota",
    } else "str") for f in KernelCfg.__dataclass_fields__},
    "log": {f: ("bool" if f in ("enabled", "console", "persistent", "session",
                                "loader", "report_context", "boot_report", "porting_report", "trace", "trace_boot", "metrics")
                else "int" if f in ("partition_mb", "max_bytes", "report_window_ms",
                                    "report_settle_ms", "report_max_records", "porting_records", "trace_records", "trace_mask") else "str")
            for f in LogCfg.__dataclass_fields__},
    "machine": {f: ("int" if f in ("smp", "tcg_tb_size_mb") else "bool" if f in ("allow_unverified_smp", "gpu_3d", "vm_manager")
                    else "str_list" if f == "extra_qemu" else "str")
                for f in MachineCfg.__dataclass_fields__},
    "gui": {f: ("bool" if f == "enabled" else "str")
            for f in GuiCfg.__dataclass_fields__},
    "net": {f: ("str" if f in ("mac", "backend", "guest_ip", "guest_netmask",
                               "guest_gateway", "stack", "role")
                else "int" if f in ("lanes", "resource_profile", "conntrack_entries")
                else "str_list")
            for f in NetCfg.__dataclass_fields__},
    "rootfs": {f: ("str_list" if f in ("early_drivers", "drivers")
                   else "str" if f == "world"
                   else "bool" if f == "alpine" else "int")
               for f in RootfsCfg.__dataclass_fields__},
    "test": {f: ("bool" if f == "require_clean_exit"
                 else "int" if f == "input_delay"
                 else "str_list" if f in ("commands", "expect") else "str")
             for f in TestCfg.__dataclass_fields__},
    "stm32": {f: ("int" if f in ("flash_kb", "ram_kb", "bt_baud")
                  else "bool" if f in ("xuanwu", "qemu") else "str")
              for f in Stm32Cfg.__dataclass_fields__},
    "flash": {f: ("int" if f == "adapter_khz" else "str") for f in FlashCfg.__dataclass_fields__},
    "package": {f: "str" for f in PackageCfg.__dataclass_fields__},
    "target": {f: ("int" if f in ("baud", "boot_wait")
                   else "str" if f in ("serial", "reset", "boot_timeout", "log", "media_device")
                   else "str_list" if f in ("console_check", "commands", "expect", "boot_media")
                   else "str")
               for f in TargetCfg.__dataclass_fields__},
    "handoff": {f: ("str_list" if f == "commands" else "str")
                for f in HandoffCfg.__dataclass_fields__},
}


def _kind_ok(kind: str, value: object) -> bool:  # noqa: OBJECT_OK -- TOML boundary value, narrowed below
    match kind:
        case "str":
            return isinstance(value, str)
        case "int":
            return isinstance(value, int) and not isinstance(value, bool)
        case "bool":
            return isinstance(value, bool)
        case "str_list":
            return isinstance(value, list) and all(isinstance(v, str) for v in value)
        case unreachable:
            assert_never(unreachable)


def _parse_table(raw: dict[str, object], specs: dict[str, str], where: str,  # noqa: OBJECT_OK -- TOML boundary
                 errors: list[str]) -> dict[str, object]:  # noqa: OBJECT_OK, DICT_OK -- internal scratch
    out: dict[str, object] = {}  # noqa: OBJECT_OK -- TOML boundary scratch
    for key, value in raw.items():
        kind = specs.get(key)
        if kind is None:
            errors.append(f"{where}: unknown key '{key}'")
        elif _kind_ok(kind, value):
            out[key] = tuple(value) if kind == "str_list" else value
        else:
            errors.append(f"{where}.{key}: expected {kind}, got {type(value).__name__}")
    return out


def parse_instance(path: Path) -> Instance:
    """Parse a TOML manifest into a typed Instance or raise InstanceError."""
    try:
        with path.open("rb") as f:
            raw: dict[str, object] = tomllib.load(f)  # noqa: OBJECT_OK -- TOML boundary, narrowed by _parse_table
    except tomllib.TOMLDecodeError as e:
        raise InstanceError(errors=(f"{path.name}: TOML syntax error: {e}",)) from None
    except OSError as e:
        raise InstanceError(errors=(f"{path.name}: {e}",)) from None

    errors: list[str] = []
    raw = dict(raw)
    sections: dict[str, dict[str, object]] = {}  # noqa: OBJECT_OK -- TOML boundary scratch
    for key in list(raw):
        if key in _SECTION_SPECS:
            table = raw.pop(key)
            if isinstance(table, dict):
                sections[key] = _parse_table(table, _SECTION_SPECS[key], key, errors)
            else:
                errors.append(f"[{key}]: expected a TOML table")
    top = _parse_table(raw, _TOP_SPECS, "top-level", errors)

    arch = top.get("arch")
    if not isinstance(arch, str):
        errors.append("top-level.arch: required (string)")
        arch = ""
    board = top.get("board")
    if not isinstance(board, str):
        board = default_board(arch) if arch in KNOWN_ARCHES else ""
    name = top.get("name")
    if not isinstance(name, str):
        name = path.stem
    description = top.get("description")
    abi = top.get("abi")

    if errors:
        raise InstanceError(errors=tuple(errors))
    return Instance(
        name=name,
        arch=arch,
        board=board,
        description=description if isinstance(description, str) else None,
        abi=abi if isinstance(abi, str) else None,
        kernel=KernelCfg(**sections.get("kernel", {})),
        log=LogCfg(**sections.get("log", {})),
        machine=MachineCfg(**sections.get("machine", {})),
        gui=GuiCfg(**sections.get("gui", {})),
        net=NetCfg(**sections.get("net", {})),
        rootfs=RootfsCfg(**sections.get("rootfs", {})),
        test=TestCfg(**sections.get("test", {})),
        stm32=Stm32Cfg(**sections.get("stm32", {})),
        flash=FlashCfg(**sections.get("flash", {})),
        package=PackageCfg(**sections.get("package", {})),
        target=TargetCfg(**sections.get("target", {})),
        handoff=HandoffCfg(**sections.get("handoff", {})),
        source=path,
    )



def applicable_actions(inst: Instance) -> tuple[str, ...]:
    """Which of a20's commands this instance will actually accept.

    Each entry mirrors a guard that already exists in the command it names, so
    the answer cannot drift into promising something the command then refuses.
    Adding a command means adding its guard here too, which is the point: the
    capability column in `a20 list` and the rejection in `a20 flash` are then
    two readings of one rule.
    """
    acts: list[str] = ["build"]
    if inst.board in PREPARE_TARGETS:
        acts.append("prepare")
    # cmd_run: the generic QEMU path, or armv7m reaching a guest only through
    # stm32vldiscovery, which QEMU_RUNNABLE_ARCHES deliberately excludes.
    runnable = (inst.arch in QEMU_RUNNABLE_ARCHES
                or (inst.arch == "armv7m" and bool(inst.stm32.qemu)))
    if inst.board in PHYSICAL_ONLY_BOARDS:
        runnable = False   # QEMU virt does not emulate these board memory maps
    if runnable:
        acts += ["run", "debug"]
    if runnable and inst.test.expect:
        acts.append("test")          # run_test: [test].expect is required
    if inst.flash.tool:
        acts.append("flash")         # run_flash: [flash].tool is required
    if inst.package.kind:
        acts.append("package")       # run_package: [package].kind is required
    if section_is_set(inst.target):
        acts.append("console")       # cmd_console: needs a [target] section
        # cmd_deploy needs something to put on the board.  Either a writable
        # medium, or a boot chain to hand the kernel to.  Advertising deploy
        # with neither is what left the storage-less SBC ports with a command
        # that built the kernel and then attached to a dead console.
        if (inst.flash.tool or (inst.target.boot_media and inst.target.media_device)
                or (inst.handoff and inst.handoff.commands)
                or (inst.board == "m0sense-bl702" and inst.package.kind == "kernel-bundle")):
            acts.append("deploy")
    return tuple(acts)
