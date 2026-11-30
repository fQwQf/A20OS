#!/usr/bin/env python3
"""Offline QEMU gate for the fixed MLS clearance ceiling.

Runs /bin/native-mls-ceiling-rv.  The parent spawns a child through
task_spawn v5 with ceiling level 2; the child must accept level 2 and reject
level 3, extra categories, and lowering.  The parent then raises its own
clearance and verifies that a spawn whose ceiling would start below the
inherited clearance is rejected.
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
        print(f"mls_ceiling_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-2500:]).decode(errors="replace"), file=sys.stderr)
        return False

    try:
        if not wait_for(b"[telnetd] listening", args.timeout):
            return 2
        time.sleep(1.5)
        proc.stdin.write(b"/bin/native-mls-ceiling-rv; echo A20_MLS_RC=$?\n")
        proc.stdin.flush()
        if not wait_for(b"MLS_CEILING: child checked", 30):
            return 3
        if not wait_for(b"MLS_INTEGRITY: PASS", 20):
            print("mls_ceiling_probe: Biba write-up check missing",
                  file=sys.stderr)
            return 6
        if not wait_for(b"A20_MLS_RC=0", 10):
            print("mls_ceiling_probe: ceiling test exited non-zero",
                  file=sys.stderr)
            return 4
        proc.stdin.write(b"poweroff\n")
        proc.stdin.flush()
        wait_for(b"power down", 10)
        print("MLS_CEILING_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
