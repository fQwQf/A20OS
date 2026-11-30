#!/usr/bin/env python3
"""Offline QEMU gate for the sensitive-action audit trail and auditd.

Runs /bin/native-audit-rv.  The test triggers a failed mount and a netfilter
reset, then spawns auditd with exactly CAP_AUDIT_READ to drain the kernel ring
into /var/log/a20-audit.log.  The log must contain the mount (type=13) and
netfilter (type=20) records.  A caps=0 child must be denied audit_read while a
CAP_AUDIT_READ child succeeds.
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
        print(f"audit_trail_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-3000:]).decode(errors="replace"), file=sys.stderr)
        return False

    try:
        if not wait_for(b"[telnetd] listening", args.timeout):
            return 2
        time.sleep(1.5)
        # Existing smokes generate module, kexec, ptrace and userns-map
        # records before the audit consumer drains the ring.  The final
        # fixture adds the mount and netfilter records itself.
        # a20-userdel emits an authentication record through auth_cli's
        # unified sink; the remaining smokes cover the kernel event classes.
        proc.stdin.write(b"mkdir -p /var/log; "
                         b"/bin/a20-userdel a20-audit-probe >/dev/null 2>&1; "
                         b"/bin/busybox insmod /bin/sh >/dev/null 2>&1; "
                         b"/bin/busybox rmmod a20_no_such >/dev/null 2>&1; "
                         b"/bin/kexec_probe >/dev/null 2>&1; "
                         b"/bin/ptrace_smoke >/dev/null 2>&1; "
                         b"/bin/userns_test >/dev/null 2>&1; "
                         b"/bin/native-audit-rv; echo A20_AUDIT_RC=$?\n")
        proc.stdin.flush()
        if not wait_for(b"AUDIT_TRAIL: PASS", 40):
            return 3
        if not wait_for(b"A20_AUDIT_RC=0", 10):
            print("audit_trail_probe: test exited non-zero", file=sys.stderr)
            return 4
        proc.stdin.write(b"poweroff\n")
        proc.stdin.flush()
        wait_for(b"power down", 10)
        print("AUDIT_TRAIL_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
