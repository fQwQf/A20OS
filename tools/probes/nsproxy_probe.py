#!/usr/bin/env python3
"""Offline QEMU gate for the atomic namespace proxy.

Runs /bin/native-nsproxy-rv.  The parent creates one A20_NS_PROXY carrying a
fresh mount, pid-for-children and user namespace, then installs all three with
a single ns_apply.  A caps=0 child holding the same handle must be refused
before any of its namespace inodes move.  The test prints NSPROXY: PASS only
after every /proc/self/ns inode changed together.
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
        print(f"nsproxy_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-2500:]).decode(errors="replace"), file=sys.stderr)
        return False

    try:
        if not wait_for(b"[telnetd] listening", args.timeout):
            return 2
        time.sleep(1.5)
        proc.stdin.write(b"/bin/native-nsproxy-rv; echo A20_NSPROXY_RC=$?\n")
        proc.stdin.flush()
        if not wait_for(b"NSPROXY: PASS", 30):
            print("nsproxy_probe: atomic proxy switch did not pass",
                  file=sys.stderr)
            return 3
        if not wait_for(b"A20_NSPROXY_RC=0", 10):
            print("nsproxy_probe: nsproxy test exited non-zero",
                  file=sys.stderr)
            return 4
        proc.stdin.write(b"poweroff\n")
        proc.stdin.flush()
        wait_for(b"power down", 10)
        print("NSPROXY_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
