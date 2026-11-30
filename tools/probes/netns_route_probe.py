#!/usr/bin/env python3
"""Offline QEMU gate for per-network-namespace interfaces and routes.

Runs /resource_ns_test.  Its net section creates a veth pair and an IPv4 route
inside a private network namespace, moves one veth endpoint into a second
namespace, and checks that neither the first namespace nor the initial
namespace sees the other's interfaces or route.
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
    ap.add_argument("--timeout", type=float, default=180.0)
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
        print(f"netns_route_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-4000:]).decode(errors="replace"), file=sys.stderr)
        return False

    try:
        if not wait_for(b"[telnetd] listening", args.timeout):
            return 2
        time.sleep(1.5)
        proc.stdin.write(b"/bin/netns_route_test; echo A20_NETNS_ROUTE_RC=$?\n")
        proc.stdin.flush()
        if not wait_for(b"NETNS_ROUTE: PASS", 90):
            print("netns_route_probe: interface/route assertions missing",
                  file=sys.stderr)
            return 3
        if not wait_for(b"A20_NETNS_ROUTE_RC=0", 10):
            print("netns_route_probe: netns_route_test exited non-zero",
                  file=sys.stderr)
            return 5
        proc.stdin.write(b"poweroff\n")
        proc.stdin.flush()
        wait_for(b"power down", 10)
        print("NETNS_ROUTE_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
