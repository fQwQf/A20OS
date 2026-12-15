#!/usr/bin/env python3
"""Probe host QEMU/KVM/display/audio/GPU capabilities with graceful fallback.

Used by Makefile / tools/a20 / guest harnesses so A20OS GUI and Wine/3D runs
adapt cleanly across older Linux kernels, older QEMU builds, Wayland/X11/macOS
hosts, and machines without KVM or Venus support.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CACHE_DIR = REPO_ROOT / "build" / "tmp"
CACHE_TTL_SECONDS = 300.0

QEMU_BIN = {
    "x86_64": "qemu-system-x86_64",
    "aarch64": "qemu-system-aarch64",
    "riscv64": "qemu-system-riscv64",
    "loongarch64": "qemu-system-loongarch64",
    "arm32": "qemu-system-arm",
    "riscv32": "qemu-system-riscv32",
    "ppc64le": "qemu-system-ppc64",
}

HOST_ARCH_MAP = {
    "x86_64": "x86_64",
    "amd64": "x86_64",
    "aarch64": "aarch64",
    "arm64": "aarch64",
    "riscv64": "riscv64",
    "loongarch64": "loongarch64",
}


def _host_arch() -> str:
    return HOST_ARCH_MAP.get(platform.machine().lower(), platform.machine().lower())


def _qemu_bin(arch: str) -> str:
    return QEMU_BIN.get(arch, f"qemu-system-{arch}")


def _dri_render_state() -> str:
    dri = Path("/dev/dri")
    if not dri.is_dir():
        return ""
    nodes: list[str] = []
    for p in sorted(dri.glob("renderD*")):
        rw = os.access(p, os.R_OK | os.W_OK)
        nodes.append(f"{p.name}:{'rw' if rw else 'no'}")
    return ",".join(nodes)


def _probe_env(libpath: str) -> dict[str, str]:
    env = os.environ.copy()
    if libpath:
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{libpath}:{existing}" if existing else libpath
    return env


def _cache_key(
    qemu_path: str,
    arch: str,
    libpath: str = "",
    accel_override: str = "",
) -> Path:
    st = os.stat(qemu_path)
    env = _probe_env(libpath)
    env_sig = "|".join(
        f"{k}={env.get(k, '')}"
        for k in (
            "LD_LIBRARY_PATH",
            "LIBGL_DRIVERS_PATH",
            "VK_ICD_FILENAMES",
            "VK_DRIVER_FILES",
            "MESA_LOADER_DRIVER_OVERRIDE",
        )
    )
    raw = (
        f"v3|{arch}|{qemu_path}|{st.st_mtime_ns}|{st.st_size}|"
        f"{platform.system()}|{platform.release()}|{_host_arch()}|"
        f"{accel_override}|"
        f"{os.path.exists('/dev/kvm') and os.access('/dev/kvm', os.R_OK | os.W_OK)}|"
        f"{_dri_render_state()}|{env_sig}"
    )
    digest = hashlib.sha256(raw.encode()).hexdigest()[:16]
    return CACHE_DIR / f"qemu-host-caps-{arch}-{digest}.json"


def _run_qmp_quit(
    argv: list[str],
    timeout_s: float = 5.0,
    env: dict[str, str] | None = None,
) -> bool:
    try:
        proc = subprocess.run(
            argv + ["-qmp", "stdio", "-nodefaults"],
            input='{"execute":"qmp_capabilities"}\n{"execute":"quit"}\n',
            capture_output=True,
            text=True,
            timeout=timeout_s,
            check=False,
            env=env,
        )
        return proc.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def _help_tokens(
    qemu: str,
    flag: str,
    env: dict[str, str] | None = None,
) -> set[str]:
    try:
        proc = subprocess.run(
            [qemu, flag, "help"],
            capture_output=True,
            text=True,
            timeout=5.0,
            check=False,
            env=env,
        )
    except (OSError, subprocess.SubprocessError):
        return set()
    out = proc.stdout + "\n" + proc.stderr
    tokens: set[str] = set()
    for line in out.splitlines():
        s = line.strip()
        if not s or " " in s or ":" in s:
            continue
        tokens.add(s)
    return tokens


def _resolve_qemu(arch: str, qemu_bin: str = "") -> str | None:
    cand = qemu_bin.strip() if qemu_bin else _qemu_bin(arch)
    if os.path.sep in cand:
        return cand if os.path.isfile(cand) and os.access(cand, os.X_OK) else None
    return shutil.which(cand)


def _accel_is_kvm(accel: str) -> bool:
    return bool(accel) and accel.split(",", 1)[0].strip() == "kvm"


def _probe_static_caps(
    arch: str,
    *,
    qemu_bin: str = "",
    libpath: str = "",
    accel_override: str = "",
) -> dict[str, object]:
    qemu = _resolve_qemu(arch, qemu_bin)
    accel_override = accel_override.strip()
    if not qemu:
        return {
            "qemu": None,
            "kvm": False,
            "accel_override": accel_override,
            "honor_guest_pat": False,
            "displays": [],
            "audiodevs": [],
            "virgl_pci": False,
            "venus_pci": False,
            "virgl_mmio": False,
            "virtio_sound_mmio": False,
        }

    cache_path = _cache_key(qemu, arch, libpath=libpath, accel_override=accel_override)
    if cache_path.is_file():
        try:
            age = time.time() - cache_path.stat().st_mtime
            if 0.0 <= age <= CACHE_TTL_SECONDS:
                return json.loads(cache_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            pass

    env = _probe_env(libpath)
    machine = "q35" if arch == "x86_64" else "virt"
    if accel_override:
        kvm_ok = _accel_is_kvm(accel_override)
        base_accel = ["-accel", accel_override]
    else:
        kvm_dev_ok = (
            _host_arch() == arch
            and os.path.exists("/dev/kvm")
            and os.access("/dev/kvm", os.R_OK | os.W_OK)
        )
        kvm_ok = False
        if kvm_dev_ok:
            kvm_probe = [qemu, "-machine", machine]
            if arch == "aarch64":
                kvm_probe += ["-cpu", "host"]
            kvm_probe += ["-accel", "kvm", "-display", "none"]
            kvm_ok = _run_qmp_quit(kvm_probe, env=env)
        base_accel = ["-accel", "kvm" if kvm_ok else "tcg,thread=multi"]

    base_machine = ["-machine", machine]
    if arch == "aarch64":
        base_machine += ["-cpu", "host" if kvm_ok else "cortex-a57"]

    honor_guest_pat = False
    if not accel_override and kvm_ok and arch == "x86_64":
        honor_guest_pat = _run_qmp_quit(
            [qemu, *base_machine, "-accel", "kvm,honor-guest-pat=on", "-display", "none"],
            env=env,
        )
    venus_accel = (
        ["-accel", "kvm,honor-guest-pat=on"]
        if (not accel_override and kvm_ok and arch == "x86_64" and honor_guest_pat)
        else base_accel
    )

    displays = sorted(_help_tokens(qemu, "-display", env=env))
    audiodevs = sorted(_help_tokens(qemu, "-audiodev", env=env))

    has_egl_headless = "egl-headless" in displays
    has_dri = any(Path("/dev/dri").glob("renderD*")) if Path("/dev/dri").is_dir() else False

    virgl_pci = False
    venus_pci = False
    virgl_mmio = False
    virtio_sound_mmio = False
    if arch == "aarch64":
        virtio_sound_mmio = _run_qmp_quit(
            [
                qemu,
                *base_machine,
                *base_accel,
                "-m",
                "128M",
                "-display",
                "none",
                "-audiodev",
                "driver=none,id=a0",
                "-device",
                "virtio-sound-device,bus=virtio-mmio-bus.3,audiodev=a0",
            ],
            env=env,
        )
    if has_egl_headless and has_dri:
        if arch in ("x86_64", "aarch64"):
            virgl_pci = _run_qmp_quit(
                [
                    qemu,
                    *base_machine,
                    *base_accel,
                    "-m",
                    "128M",
                    "-display",
                    "egl-headless,gl=on",
                    "-device",
                    "virtio-gpu-gl-pci",
                ],
                env=env,
            )
            if virgl_pci:
                venus_pci = _run_qmp_quit(
                    [
                        qemu,
                        "-machine",
                        f"{machine},memory-backend=m0",
                        *(["-cpu", "host" if kvm_ok else "cortex-a57"] if arch == "aarch64" else []),
                        *venus_accel,
                        "-m",
                        "128M",
                        "-object",
                        "memory-backend-memfd,id=m0,size=128M,share=on",
                        "-display",
                        "egl-headless,gl=on",
                        "-device",
                        "virtio-gpu-gl-pci,blob=true,venus=true,hostmem=128M",
                    ],
                    env=env,
                )
        if arch == "aarch64":
            virgl_mmio = _run_qmp_quit(
                [
                    qemu,
                    *base_machine,
                    *base_accel,
                    "-m",
                    "128M",
                    "-display",
                    "egl-headless,gl=on",
                    "-device",
                    "virtio-gpu-gl-device,bus=virtio-mmio-bus.7",
                ],
                env=env,
            )

    caps = {
        "qemu": qemu,
        "kvm": kvm_ok,
        "accel_override": accel_override,
        "honor_guest_pat": honor_guest_pat,
        "displays": displays,
        "audiodevs": audiodevs,
        "virgl_pci": virgl_pci,
        "venus_pci": venus_pci,
        "virgl_mmio": virgl_mmio,
        "virtio_sound_mmio": virtio_sound_mmio,
    }
    try:
        CACHE_DIR.mkdir(parents=True, exist_ok=True)
        cache_path.write_text(json.dumps(caps, indent=2) + "\n", encoding="utf-8")
    except OSError:
        pass
    return caps


def select_accel(caps: dict[str, object], *, want_venus: bool) -> str:
    override = str(caps.get("accel_override") or "").strip()
    if override:
        return override
    if caps.get("kvm"):
        if want_venus and caps.get("honor_guest_pat"):
            return "kvm,honor-guest-pat=on"
        return "kvm"
    return "tcg,thread=multi"


def select_cpu(caps: dict[str, object], arch: str, *, want_venus: bool) -> str:
    accel = select_accel(caps, want_venus=want_venus)
    if arch == "aarch64":
        return "host" if _accel_is_kvm(accel) else "cortex-a57"
    return ""


def select_display(
    caps: dict[str, object],
    *,
    want_gl: bool,
    requested: str | None = None,
) -> str:
    displays = set(caps.get("displays") or [])
    if requested:
        if want_gl and "gl=" not in requested and requested.split(",")[0] in (
            "gtk",
            "sdl",
            "egl-headless",
        ):
            return f"{requested},gl=on"
        return requested

    sys_name = platform.system()
    if sys_name == "Darwin":
        if "cocoa" in displays:
            return "cocoa"
    has_gui_env = bool(os.environ.get("WAYLAND_DISPLAY") or os.environ.get("DISPLAY"))
    if has_gui_env:
        # Prefer GTK (now seamless with virtio-tablet), fall back to SDL.
        for cand in ("gtk", "sdl"):
            if cand in displays:
                return f"{cand},gl=on" if want_gl else cand
    if "egl-headless" in displays:
        return "egl-headless,gl=on" if want_gl else "egl-headless"
    return "none"


def select_audio_driver(caps: dict[str, object], *, requested: str | None = None) -> str:
    drivers = set(caps.get("audiodevs") or [])
    if requested:
        if requested in drivers or requested == "none":
            return requested
        print(
            f"a20: host QEMU lacks audio driver '{requested}', probing fallback",
            file=sys.stderr,
        )
    if platform.system() == "Darwin" and "coreaudio" in drivers:
        return "coreaudio"
    xdg = os.environ.get("XDG_RUNTIME_DIR", "")
    if "pipewire" in drivers and xdg and (Path(xdg) / "pipewire-0").exists():
        return "pipewire"
    if "pa" in drivers and xdg and (Path(xdg) / "pulse" / "native").exists():
        return "pa"
    if "alsa" in drivers and Path("/dev/snd").is_dir():
        return "alsa"
    return "none"


def select_gpu(
    caps: dict[str, object],
    arch: str,
    *,
    want_3d: bool,
    want_venus: bool,
    hostmem: str = "256M",
    quiet: bool = False,
) -> str:
    if want_venus:
        if caps.get("venus_pci"):
            return f"virtio-gpu-gl-pci,blob=true,venus=true,hostmem={hostmem}"
        if not quiet:
            print(
                f"a20: host QEMU/GPU lacks Venus on {arch}; falling back from Venus",
                file=sys.stderr,
            )
        want_3d = True

    if want_3d:
        if arch == "x86_64" and caps.get("virgl_pci"):
            return "virtio-gpu-gl-pci"
        if arch == "aarch64":
            if caps.get("virgl_mmio"):
                return "virtio-gpu-gl-device,bus=virtio-mmio-bus.7"
            if caps.get("virgl_pci"):
                return "virtio-gpu-gl-pci"
        if not quiet:
            print(
                f"a20: host QEMU/GPU lacks virgl 3D on {arch}; falling back to 2D virtio-gpu",
                file=sys.stderr,
            )

    if arch in ("x86_64", "loongarch64", "ppc64le"):
        return "virtio-gpu-pci"
    return "virtio-gpu-device,bus=virtio-mmio-bus.7"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--arch", default="x86_64")
    ap.add_argument(
        "--mode",
        choices=("summary", "accel", "cpu", "gpu", "display", "audio", "audio-device", "venus-active"),
        default="summary",
    )
    ap.add_argument("--qemu-bin", default="")
    ap.add_argument("--libpath", default="")
    ap.add_argument("--accel", default="")
    ap.add_argument("--gpu-3d", action="store_true")
    ap.add_argument("--venus", action="store_true")
    ap.add_argument("--hostmem", default="256M")
    ap.add_argument("--requested", default="")
    args = ap.parse_args(argv)

    caps = _probe_static_caps(
        args.arch,
        qemu_bin=args.qemu_bin,
        libpath=args.libpath,
        accel_override=args.accel,
    )
    if args.mode == "summary":
        print(json.dumps(caps, indent=2))
        return 0
    if args.mode == "accel":
        print(select_accel(caps, want_venus=args.venus))
        return 0
    if args.mode == "cpu":
        print(select_cpu(caps, args.arch, want_venus=args.venus))
        return 0
    if args.mode == "gpu":
        print(
            select_gpu(
                caps,
                args.arch,
                want_3d=args.gpu_3d,
                want_venus=args.venus,
                hostmem=args.hostmem,
            )
        )
        return 0
    if args.mode == "venus-active":
        print("1" if (args.venus and caps.get("venus_pci")) else "0")
        return 0
    if args.mode == "display":
        if args.arch in ("x86_64", "aarch64"):
            gpu_dev = select_gpu(
                caps,
                args.arch,
                want_3d=args.gpu_3d,
                want_venus=args.venus,
                hostmem=args.hostmem,
                quiet=True,
            )
            want_gl = "virtio-gpu-gl-" in gpu_dev
        else:
            want_gl = bool(args.gpu_3d or args.venus)
        print(select_display(caps, want_gl=want_gl, requested=args.requested or None))
        return 0
    if args.mode == "audio":
        print(select_audio_driver(caps, requested=args.requested or None))
        return 0
    if args.mode == "audio-device":
        if args.arch == "aarch64" and caps.get("virtio_sound_mmio"):
            print("-device virtio-sound-device,bus=virtio-mmio-bus.3,audiodev=a20audio")
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
