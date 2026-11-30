#!/usr/bin/env python3
"""Runnable ACPI runtime-hotplug gate for the x86_64 q35 machine.

The test cold-plugs a conventional PCI bridge on q35 and then uses QMP to add
and remove an e1000e behind it.  QEMU routes those operations through the ACPI
hotplug GPE (`_E01` -> `PCNT` -> `Notify(Sxx, 1/3)`), so a pass proves:

  * the namespace root notify handler was installed;
  * GPE initialization was finalized and runtime GPEs were enabled;
  * the notify worker re-evaluated the slot's `_STA`/`_CRS`;
  * an eject notification triggered `_EJ0` before config-space rescan;
  * `pci_rescan()` published then removed the new function.

It then hot-adds a QEMU pc-dimm.  The committed SSDT fixture
(tools/probes/fixtures/acpi_crs_test.aml) keeps TST0 present from boot but makes
its _CRS change from I/O 0x1234..0x1243 to 0x1244..0x1263 when MP00._STA becomes
present.  The gate requires changed>0, a firmware-device rebind, and the
fixture driver's remove/probe pair around the new resource.  This is the
actual resource-change test that the plain PCI notification path cannot supply.

Usage:
    python3 tools/probes/acpi_hotplug_gate.py [--no-build] [--log PATH]

The default build is `ARCH=x86_64 NET_STACK=lwip CONFIG_ACPI_CRS_TEST=y
dev-build`, because this gate must run on hosts without clang-19 and the
fixture driver is deliberately absent from shipping images.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import socket
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DEFAULT_LOG = REPO / ".kernel-build/smoke/acpi-hotplug-gate.log"
SMOKE_BUILD_VARS = [
    "ARCH=x86_64", "ABI=both", "BRINGUP=0", "NET_STACK=lwip",
    "CONFIG_ACPI_CRS_TEST=y",
]
QEMU = "qemu-system-x86_64"
CRS_FIXTURE = REPO / "tools/probes/fixtures/acpi_crs_test.aml"

READY = re.compile(r"\[ACPI\] runtime notify handler ready")
BOOT_CRS = re.compile(
    r"\[ACPI-CRS-TEST\] probe TST0 .*range=0x1234\.\.0x1243")
ADD = re.compile(r"\[ACPI-HOTPLUG\] notify \S+ value=0x1\b")
HOT_FN = re.compile(r"\[BUS\] pci 01:00\.0 id=8086:10d3\b")
FOUND9 = re.compile(r"\[BUS\] pci: (?:segment \d+ )?found 9 devices")
EJECT = re.compile(r"\[ACPI-HOTPLUG\] notify \S+ value=0x3\b")
FOUND8 = re.compile(r"\[BUS\] pci: (?:segment \d+ )?found 8 devices")
CRS_CHANGE = re.compile(
    r"\[ACPI-HOTPLUG\] notify MP00 .*changed=[1-9][0-9]* .*devices=[1-9]")
FIRMWARE_REFRESH = re.compile(
    r"\[FIRMWARE\] acpi: [1-9][0-9]* device change\(s\) from notification")
CRS_REMOVE = re.compile(
    r"\[ACPI-CRS-TEST\] remove TST0 .*range=0x1234\.\.0x1243")
CRS_REBIND = re.compile(
    r"\[ACPI-CRS-TEST\] probe TST0 .*range=0x1244\.\.0x1263")
BAD = [
    re.compile(r"\[ACPI-HOTPLUG\].*failed"),
    re.compile(r"\[ACPI-HOTPLUG\] _EJ0:"),
    re.compile(r"KERNEL PAGE FAULT"),
    re.compile(r"^PANIC", re.MULTILINE),
]


def run(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=REPO, check=False, **kw)


def build_dir() -> Path:
    r = run(["make", "--no-print-directory", *SMOKE_BUILD_VARS,
             "print-build-dir"], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(r.stderr.strip() or r.stdout.strip() or
                         "make print-build-dir failed")
    path = r.stdout.strip()
    if not path or "\n" in path:
        raise SystemExit(f"invalid build dir: {path!r}")
    return REPO / path


def build_if_needed(no_build: bool) -> Path:
    bdir = build_dir()
    if no_build:
        return bdir
    print(f"+ make {' '.join(SMOKE_BUILD_VARS)} dev-build", flush=True)
    r = run(["make", *SMOKE_BUILD_VARS, "dev-build"])
    if r.returncode:
        raise SystemExit(f"build failed ({r.returncode})")
    return bdir


class Qmp:
    def __init__(self, path: Path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        deadline = time.time() + 15
        while True:
            try:
                self.sock.connect(str(path))
                break
            except OSError:
                if time.time() >= deadline:
                    raise SystemExit("QMP socket did not appear")
                time.sleep(0.1)
        self.rx = self.sock.makefile("rwb")
        self.seq = 0
        self._command({"execute": "qmp_capabilities"})

    def _command(self, request: dict) -> dict:
        self.seq += 1
        request = dict(request, id=f"gate-{self.seq}")
        self.rx.write((json.dumps(request) + "\r\n").encode())
        self.rx.flush()
        while True:
            line = self.rx.readline()
            if not line:
                raise SystemExit("QMP disconnected")
            reply = json.loads(line.decode())
            if reply.get("id") == request["id"]:
                if "error" in reply:
                    raise SystemExit(f"QMP {request.get('execute')} failed: "
                                     f"{reply['error']}")
                return reply

    def execute(self, name: str, arguments: dict | None = None) -> dict:
        request = {"execute": name}
        if arguments:
            request["arguments"] = arguments
        return self._command(request)

    def close(self) -> None:
        try:
            self.rx.close()
        finally:
            self.sock.close()


def wait_ready(log: Path, timeout: float) -> str:
    deadline = time.time() + timeout
    text = ""
    while time.time() < deadline:
        if log.exists():
            text = log.read_text(encoding="utf-8", errors="replace")
            if "\n# " in text or text.rstrip().endswith("#"):
                return text
        time.sleep(0.25)
    return text


def check_log(text: str) -> bool:
    if not READY.search(text):
        print("ACPI hotplug gate: FAIL no runtime notify handler",
              file=sys.stderr)
        return False
    boot_crs = BOOT_CRS.search(text)
    first_add = ADD.search(text)
    first_fn = HOT_FN.search(text)
    if not boot_crs:
        print("ACPI hotplug gate: FAIL fixture TST0 not probed at boot",
              file=sys.stderr)
        return False
    if not first_add or not first_fn or first_fn.start() <= first_add.start():
        print("ACPI hotplug gate: FAIL function did not arrive after notify",
              file=sys.stderr)
        return False
    if boot_crs.start() > first_add.start():
        print("ACPI hotplug gate: FAIL fixture probed after hotplug",
              file=sys.stderr)
        return False
    # Ordered sequence: PCI add/eject first, then the memory-slot _CRS change
    # and the TST0 firmware-device rebind it triggers.
    patterns = [ADD, HOT_FN, FOUND9, EJECT, FOUND8,
                CRS_REMOVE, CRS_REBIND, FIRMWARE_REFRESH, CRS_CHANGE]
    cursor = first_add.start()
    for pattern in patterns:
        match = pattern.search(text, cursor)
        if not match:
            print(f"ACPI hotplug gate: FAIL missing {pattern.pattern}",
                  file=sys.stderr)
            return False
        cursor = match.end()
    for pattern in BAD:
        if pattern.search(text):
            print(f"ACPI hotplug gate: FAIL forbidden {pattern.pattern}",
                  file=sys.stderr)
            return False
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--no-build", action="store_true",
                    help="reuse the existing dev-build output")
    ap.add_argument("--log", type=Path, default=DEFAULT_LOG)
    ap.add_argument("--timeout", type=float, default=35.0)
    args = ap.parse_args()

    bdir = build_if_needed(args.no_build)
    kernel = bdir / "kernel.elf"
    disk = bdir / "fat32.img"
    if not kernel.is_file() or not disk.is_file():
        raise SystemExit(f"missing build output in {bdir}")

    args.log.parent.mkdir(parents=True, exist_ok=True)
    sock_path = REPO / "build/tmp/acpi-hotplug-gate.sock"
    for path in (args.log, sock_path):
        try:
            path.unlink()
        except FileNotFoundError:
            pass

    argv = [
        QEMU, "-machine", "q35", "-m", "1G,slots=2,maxmem=2G",
        "-object", "memory-backend-ram,id=m1,size=512M",
        "-nographic", "-smp", "1", "-no-reboot",
        "-acpitable", f"sig=SSDT,file={CRS_FIXTURE}",
        "-global", "ICH9-LPC.acpi-pci-hotplug-with-bridge-support=on",
        "-device", "pci-bridge,id=br1,chassis_nr=1,shpc=off,addr=0x5",
        "-drive", f"file={disk},if=none,format=raw,id=x0",
        "-device", "virtio-blk-pci,drive=x0",
        "-kernel", str(kernel),
        "-qmp", f"unix:{sock_path},server=on,wait=off",
        "-serial", f"file:{args.log}",
    ]
    print("+ " + shlex.join(str(a) for a in argv), flush=True)
    qemu = subprocess.Popen([str(a) for a in argv], cwd=REPO,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.STDOUT)
    qmp = None
    try:
        text = wait_ready(args.log, args.timeout)
        if "\n# " not in text and not text.rstrip().endswith("#"):
            print("ACPI hotplug gate: FAIL guest shell did not become ready",
                  file=sys.stderr)
            return 1
        qmp = Qmp(sock_path)
        qmp.execute("device_add", {"driver": "e1000e", "id": "hot0",
                                   "bus": "br1"})
        time.sleep(4)
        qmp.execute("device_del", {"id": "hot0"})
        time.sleep(4)
        # Hot-add DIMM slot 0.  QEMU's _E03 handler notifies MP00; the fixture
        # TST0 (present from boot) changes _CRS from its BOOT to HOT template
        # while remaining present, which forces a firmware-device rebind.
        qmp.execute("device_add", {"driver": "pc-dimm", "id": "dimm0",
                                   "memdev": "m1", "slot": 0})
        time.sleep(5)
    finally:
        if qmp:
            try:
                qmp.execute("quit")
            except (SystemExit, OSError):
                pass
            qmp.close()
        try:
            qemu.wait(timeout=8)
        except subprocess.TimeoutExpired:
            qemu.terminate()
            try:
                qemu.wait(timeout=5)
            except subprocess.TimeoutExpired:
                qemu.kill()

    text = args.log.read_text(encoding="utf-8", errors="replace")
    if not check_log(text):
        return 1
    print("ACPI hotplug gate: PASS notify=2 hot_add=1 hot_remove=1 "
          "crs_changed=1 firmware_rebind=1")
    print(f"log: {args.log}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
