#!/usr/bin/env python3
"""Offline QEMU gate for the minimal security.capability exec transition.

Boots the dev image, runs /bin/file_cap_test as root, and requires the child
executed as uid 1000 to receive CAP_NET_BIND_SERVICE from the file's
revision-2 security.capability xattr, followed by a no-attribute control run.
"""
from __future__ import annotations

import argparse
import os
import select
import subprocess
import sys
import time
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--qemu", default="qemu-system-riscv64")
    ap.add_argument("--kernel", required=True, type=Path)
    ap.add_argument("--fat32", required=True, type=Path)
    ap.add_argument("--memory", default="1G")
    ap.add_argument("--timeout", type=float, default=120.0)
    args = ap.parse_args()

    cmd = [
        args.qemu, "-machine", "virt", "-bios", "default",
        "-global", "virtio-mmio.force-legacy=false",
        "-m", args.memory, "-nographic", "-smp", "1",
        "-drive", f"file={args.fat32},if=none,format=raw,id=x0",
        "-device", "virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0",
        "-kernel", str(args.kernel),
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    buf = bytearray()

    def wait_for(needle: bytes, timeout: float) -> bool:
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            ready, _, _ = select.select([proc.stdout], [], [], 0.5)
            if ready:
                data = os.read(proc.stdout.fileno(), 4096)
                if not data:
                    break
                buf.extend(data)
            if needle in buf:
                return True
        print(f"file_cap_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-2500:]).decode(errors="replace"), file=sys.stderr)
        return False

    try:
        if not wait_for(b"[telnetd] listening", args.timeout):
            return 2
        time.sleep(1.5)
        proc.stdin.write(b"/bin/file_cap_test; echo A20_FILECAP_RC=$?\n")
        proc.stdin.flush()
        if not wait_for(b"FILE_CAP_TEST: PASS", 30):
            return 3
        if b"FILE_CAP_TEST: child PASS" not in buf or \
           b"FILE_CAP_TEST: no-file-cap child PASS" not in buf:
            print("file_cap_probe: child assertions missing", file=sys.stderr)
            return 4
        if not wait_for(b"A20_FILECAP_RC=0", 10):
            print("file_cap_probe: test exited non-zero", file=sys.stderr)
            return 5
        proc.stdin.write(b"poweroff\n")
        proc.stdin.flush()
        wait_for(b"power down", 10)
        print("FILE_CAP_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
