#!/usr/bin/env python3
"""Offline QEMU gate for the default authenticated RAMFS console.

The embedded BusyBox rootfs ships /etc/a20/firstboot and a locked root shadow.
This boots the kernel with no disk, answers the first-boot password enrolment,
logs in through /bin/a20-login, checks that the marker disappeared and the
session is uid 0, then checks broker policy and an ordinary user password change.

No network access is required: the kernel ELF already embeds the rootfs.

Example:
    python3 tools/probes/ramfs_console_probe.py \\
        --kernel build/kernel/riscv64-qemu-virt-riscv64-both-*/kernel.elf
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
    ap.add_argument("--arch", choices=("riscv64", "aarch64"), default="riscv64")
    ap.add_argument("--qemu")
    ap.add_argument("--kernel", required=True, type=Path)
    ap.add_argument("--password", default="TestPass123!")
    ap.add_argument("--memory", default="1G")
    ap.add_argument("--timeout", type=float, default=120.0)
    args = ap.parse_args()

    cmd = [
        args.qemu or f"qemu-system-{args.arch}", "-machine", "virt",
        *(["-bios", "default"] if args.arch == "riscv64" else ["-cpu", "cortex-a57"]),
        "-global", "virtio-mmio.force-legacy=false",
        "-m", args.memory, "-nographic", "-smp", "1",
        "-kernel", str(args.kernel),
    ]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    buf = bytearray()

    cursor = 0

    def wait_for(needle: bytes, timeout: float) -> bool:
        nonlocal cursor
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            at = buf.find(needle, cursor)
            if at >= 0:
                cursor = at + len(needle)
                return True
            ready, _, _ = select.select([proc.stdout], [], [], 0.5)
            if ready:
                data = os.read(proc.stdout.fileno(), 4096)
                if not data:
                    break
                buf.extend(data)
        print(f"ramfs_console_probe: timeout waiting for {needle!r}",
              file=sys.stderr)
        print(bytes(buf[-2500:]).decode(errors="replace"), file=sys.stderr)
        return False

    def send(text: str) -> None:
        assert proc.stdin is not None
        proc.stdin.write(text.encode())
        proc.stdin.flush()

    try:
        if not wait_for(b"A20OS login:", args.timeout):
            return 2
        send("root\n")
        if not wait_for(b"New root password:", 30):
            return 3
        send(args.password + "\n")
        if not wait_for(b"Retype new password:", 30):
            return 4
        send(args.password + "\n")
        if not wait_for(b"Password:", 30):
            return 5
        send(args.password + "\n")
        if not wait_for(b"# ", 30):
            return 6
        # Quote the sentinels so the terminal echoing the command line cannot
        # satisfy wait_for() before the shell has actually run it.
        session_start = cursor
        send("test ! -e /etc/a20/firstboot && echo A20_MARKER_\"GONE\"; "
             "id; kill -0 0 && echo A20_KILL0_\"OK\"; "
             "printf '%s\\n%s\\n' '" + args.password + "' '" + args.password +
             "' | /bin/a20-passwd --stdin root; "
             "echo A20_PASSWD_\"RC\"=$?; "
             "test \"$(stat -c %a /bin/a20-su)\" = 755 && "
             "test -z \"$(find /bin -perm -4000)\" && "
             "echo A20_RAMFS_NO_SETUID_\"OK\"; "
             "/bin/a20-su -c 'echo A20_SU_RAMFS_\"OK\"; id' root; "
             "echo A20_RAMFS_LOGIN_\"OK\"\n")
        if not wait_for(b"A20_RAMFS_LOGIN_OK", 20):
            return 7
        output = bytes(buf[session_start:cursor])
        if b"A20_PASSWD_RC=0" not in output:
            print("ramfs_console_probe: a20-passwd through a20-authd failed",
                  file=sys.stderr)
            return 15
        if b"A20_SU_RAMFS_OK" not in output:
            print("ramfs_console_probe: session broker su failed",
                  file=sys.stderr)
            return 16
        if b"A20_RAMFS_NO_SETUID_OK" not in output:
            print("ramfs_console_probe: setuid binary remains in /bin",
                  file=sys.stderr)
            return 17
        def dump_tail() -> None:
            print(bytes(buf[-1200:]).decode(errors="replace"), file=sys.stderr)
        if b"A20_MARKER_GONE" not in output:
            print("ramfs_console_probe: firstboot marker survived",
                  file=sys.stderr)
            dump_tail()
            return 8
        if b"uid=0(root)" not in output:
            print("ramfs_console_probe: login did not produce root",
                  file=sys.stderr)
            dump_tail()
            return 9
        if b"A20_KILL0_OK" not in output:
            print("ramfs_console_probe: kill(0, 0) failed", file=sys.stderr)
            dump_tail()
            return 14
        send("exit\n")
        if not wait_for(b"A20OS login:", 30):
            return 10
        send("root\n")
        if not wait_for(b"Password:", 30):
            return 11
        send(args.password + "\n")
        if not wait_for(b"# ", 30):
            return 12
        send("echo A20_SECOND_LOGIN_\"OK\"\n")
        if not wait_for(b"A20_SECOND_LOGIN_OK", 15):
            return 13
        # Exercise the installed non-setuid passwd client on a real user tty.
        user = "authcheck"
        initial = "Initial9!Password"
        changed = "Changed8!Password"
        send(f"/bin/a20-useradd -m {user} && "
             f"printf '%s\\n' '{initial}' '{initial}' | /bin/a20-passwd --stdin {user} "
             '&& echo A20_USER_"READY"\n')
        if not wait_for(b"A20_USER_READY", 20):
            return 18
        send(f"/bin/a20-su -c 'test \"$(id -un)\" = {user}' {user} && "
             'echo A20_BROKER_"USER"\n')
        if not wait_for(b"A20_BROKER_USER", 15):
            return 31
        send("conf=/etc/a20/auth.conf; cp \"$conf\" /tmp/auth.conf.saved && "
             "sed '/^session_landlock_rule/d' /tmp/auth.conf.saved > \"$conf\" && "
             f"if /bin/a20-su -c true {user}; then echo UNEXPECTED; "
             'else echo A20_EMPTY_RULES_"DENIED"; fi; mv /tmp/auth.conf.saved "$conf"\n')
        if not wait_for(b"Landlock baseline has no allowed directories", 15):
            return 32
        if not wait_for(b"A20_EMPTY_RULES_DENIED", 10):
            return 32
        send("/bin/a20-groupadd gategrp1 & one=$!; /bin/a20-groupadd gategrp2 & two=$!; "
             "wait $one && wait $two && grep -q '^gategrp1:' /etc/group && "
             "grep -q '^gategrp2:' /etc/group && echo A20_CONCURRENT_\"GROUPS\"\n")
        if not wait_for(b"A20_CONCURRENT_GROUPS", 15):
            return 33
        send("exit\n")
        if not wait_for(b"A20OS login:", 20):
            return 19
        send(user + "\n")
        if not wait_for(b"Password:", 10):
            return 20
        send(initial + "\n")
        if not wait_for(b"$ ", 20):
            return 21
        send('/bin/a20-passwd --stdin </dev/null || echo A20_STDIN_"DENIED"\n')
        if not wait_for(b"permission denied", 10) or not wait_for(b"A20_STDIN_DENIED", 10):
            return 34
        send('/bin/a20-passwd && echo A20_OWNER_"CHANGED"\n')
        if not wait_for(b"Current password:", 10):
            return 22
        send(initial + "\n")
        if not wait_for(b"New password:", 10):
            return 23
        send(changed + "\n")
        if not wait_for(b"Retype new password:", 10):
            return 24
        send(changed + "\n")
        if not wait_for(b"A20_OWNER_CHANGED", 20):
            return 25
        send("exit\n")
        if not wait_for(b"A20OS login:", 20):
            return 26
        send(user + "\n")
        if not wait_for(b"Password:", 10):
            return 27
        send(initial + "\n")
        if not wait_for(b"Login incorrect", 15) or not wait_for(b"Password:", 10):
            return 28
        send(changed + "\n")
        if not wait_for(b"$ ", 20):
            return 29
        send(f'test "$(id -un)" = {user} && echo A20_OWNER_"LOGIN"\n')
        if not wait_for(b"A20_OWNER_LOGIN", 10):
            return 30
        print("RAMFS_CONSOLE_PROBE: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
