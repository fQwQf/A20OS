#!/usr/bin/env python3
"""Offline QEMU gate for Landlock (mnt, ino) vnode anchoring.

Runs /bin/native-landlock-vnode-rv.  The parent creates an anchored directory,
spawns a Landlock-confined child, renames the anchor, and installs a fresh
inode at the old path.  The child must read through the renamed path, must be
denied at the old spelling, and must be denied through a hardlink whose parent
directory is not covered.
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
        print(f"landlock_vnode_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-3000:]).decode(errors="replace"), file=sys.stderr)
        return False

    try:
        if not wait_for(b"[telnetd] listening", args.timeout):
            return 2
        time.sleep(1.5)
        proc.stdin.write(b"/bin/native-landlock-vnode-rv; "
                         b"echo A20_LLVNODE_RC=$?\n")
        proc.stdin.flush()
        if not wait_for(b"LANDLOCK_VNODE: child PASS", 30):
            return 3
        if not wait_for(b"LANDLOCK_VNODE: PASS", 10):
            return 4
        if not wait_for(b"A20_LLVNODE_RC=0", 10):
            print("landlock_vnode_probe: test exited non-zero",
                  file=sys.stderr)
            return 5
        proc.stdin.write(b"poweroff\n")
        proc.stdin.flush()
        wait_for(b"power down", 10)
        print("LANDLOCK_VNODE_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
