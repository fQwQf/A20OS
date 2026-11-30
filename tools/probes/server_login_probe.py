#!/usr/bin/env python3
"""Offline QEMU gate for the server world's first-boot and login path.

This boots the kernel + FAT32 bootstrap root + a server ext4 world image,
waits for a20-login's first-boot prompt, enrols a password through authd,
verifies that /etc/a20/firstboot disappeared, exits, and requires the login
prompt to return.  The Alpine BusyBox login/passwd applets are not on this
path.

It also opens a host-forwarded SSH port and requires password SSH to be
accepted only through Authd: a wrong password must fail, the correct one must
produce a root shell, and /var/log/a20-audit.log must gain an authd verify record
(the LD_PRELOAD shim is the only producer on that path).

It needs no network access: all three artifacts are inputs.  The image is
copied to a temporary file first because first-boot enrolment is persistent.

Example:
    python3 tools/probes/server_login_probe.py \\
        --kernel .kernel-build/riscv64-qemu-virt-riscv64-both-*/kernel.elf \\
        --fat32  .kernel-build/riscv64-qemu-virt-riscv64-both-*/fat32.img \\
        --image  build/images/server-riscv64.img
"""
from __future__ import annotations

import argparse
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def free_tcp_port() -> int:
    holder = socket.socket()
    holder.bind(("127.0.0.1", 0))
    port = holder.getsockname()[1]
    holder.close()
    return port


def wait_tcp_port(port: int, timeout: float) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.5)
    return False


def ssh_run(ssh: str, setsid: str, port: int, password: str,
            command: str, work: Path, tag: str,
            timeout: float = 45.0) -> subprocess.CompletedProcess:
    askpass = work / f"askpass-{tag}.sh"
    askpass.write_text("#!/bin/sh\nprintf '%s\\n' '" + password + "'\n")
    askpass.chmod(0o700)
    env = os.environ.copy()
    env.update(SSH_ASKPASS=str(askpass),
               SSH_ASKPASS_REQUIRE="force", DISPLAY=":0")
    return subprocess.run(
        [setsid, ssh, "-F", "/dev/null",
         "-o", "StrictHostKeyChecking=no",
         "-o", "UserKnownHostsFile=/dev/null",
         "-o", "LogLevel=ERROR",
         "-o", "PreferredAuthentications=password",
         "-o", "PubkeyAuthentication=no",
         "-o", "KbdInteractiveAuthentication=no",
         "-o", "NumberOfPasswordPrompts=1",
         "-o", "ConnectTimeout=15",
         "-p", str(port), "root@127.0.0.1", command],
        capture_output=True, text=True, env=env, timeout=timeout)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--qemu", default="qemu-system-riscv64")
    ap.add_argument("--kernel", required=True, type=Path)
    ap.add_argument("--fat32", required=True, type=Path)
    ap.add_argument("--image", required=True, type=Path)
    ap.add_argument("--password", default="TestPass123!")
    ap.add_argument("--memory", default="1G")
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--ssh-port", type=int, default=0,
                    help="host port forwarded to guest SSH (0 = pick a free port)")
    ap.add_argument("--keep-image", action="store_true")
    args = ap.parse_args()
    ssh_port = args.ssh_port or free_tcp_port()

    tmp = tempfile.mkdtemp(prefix="a20-server-login-")
    image = Path(tmp) / "server.img"
    try:
        shutil.copy2(args.image, image)
        cmd = [
            args.qemu, "-machine", "virt", "-bios", "default",
            "-global", "virtio-mmio.force-legacy=false",
            "-m", args.memory, "-nographic", "-smp", "2",
            "-kernel", str(args.kernel),
            "-append",
            "a20.dhcp=0 a20.ip=10.0.2.15 a20.netmask=255.255.255.0 "
            "a20.gateway=10.0.2.2",
            "-drive", f"file={args.fat32},if=none,format=raw,id=x0",
            "-device", "virtio-blk-device,bus=virtio-mmio-bus.0,drive=x0",
            "-drive", f"file={image},if=none,format=raw,id=xworld",
            "-device", "virtio-blk-device,bus=virtio-mmio-bus.1,drive=xworld",
            "-netdev", f"user,id=net,hostfwd=tcp:127.0.0.1:{ssh_port}-:22",
            "-device", "virtio-net-device,bus=virtio-mmio-bus.4,netdev=net",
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
            print(f"server_login_probe: timeout waiting for {needle!r}",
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
                return 7
            # Quote the sentinels so the echoed command line itself cannot
            # satisfy wait_for() before the shell has executed the command.
            send("test ! -e /etc/a20/firstboot && echo A20_MARKER_\"GONE\"; "
                 "test ! -e /bin/login && test ! -e /usr/bin/passwd && "
                 "test -S /run/a20-authd.sock && test -x /bin/a20-login && "
                 "echo A20_SINGLE_PATH_\"OK\"; "
                 "id; echo A20_SERVER_LOGIN_\"OK\"\n")
            if not wait_for(b"A20_SERVER_LOGIN_OK", 20):
                return 8
            if b"A20_MARKER_GONE" not in buf:
                print("server_login_probe: firstboot marker survived",
                      file=sys.stderr)
                return 9
            if b"A20_SINGLE_PATH_OK" not in buf:
                print("server_login_probe: Alpine login/passwd still present",
                      file=sys.stderr)
                return 17
            if b"uid=0(root)" not in buf:
                print("server_login_probe: login did not produce root",
                      file=sys.stderr)
                return 14

            # Session-switch gate: create a normal account, switch root→user
            # and user→root through the Native broker, and require /bin to
            # contain no setuid-root files.
            send("printf 'SuPass123!\\nSuPass123!\\n' | "
                 "/bin/a20-useradd -m -s /bin/sh -P suuser; "
                 "echo A20_USERADD_\"RC\"=$?\n")
            if not wait_for(b"A20_USERADD_RC=0", 30):
                print("server_login_probe: a20-useradd failed",
                      file=sys.stderr)
                return 25
            # A world-writable directory outside the Landlock baseline proves
            # the deny comes from the session policy, not DAC.
            send("mkdir -p /srv/lltest && chmod 777 /srv/lltest && "
                 "echo A20_LL_DIR_\"OK\"\n")
            if not wait_for(b"A20_LL_DIR_OK", 10):
                print("server_login_probe: cannot prepare Landlock test dir",
                      file=sys.stderr)
                return 36
            # a20-login must apply the same compiled baseline as the broker.
            # --stdin lets the root shell drive a complete non-root login.
            send("printf 'SuPass123!\\n"
                 " test \"$(ulimit -n)\" = 512 && echo A20_LOGIN_NOFILE_\"OK\"; "
                 "test \"$(ulimit -v)\" = 524288 && echo A20_LOGIN_AS_\"OK\"; "
                 "grep -q \"CapBnd:.*0000000000000000\" /proc/self/status && "
                 "echo A20_LOGIN_CAPBND_\"OK\"; "
                 "grep -q \"MlsCeil:.*00000002\" /proc/self/status && "
                 "echo A20_LOGIN_MLS_\"OK\"; "
                 "touch /tmp/a20-ll-login && echo A20_LOGIN_LL_ALLOW_\"OK\"; "
                 "touch /srv/lltest/login 2>/dev/null || "
                 "echo A20_LOGIN_LL_DENY_\"OK\"; exit\\n' | "
                 "/bin/a20-login --stdin suuser\n")
            if not wait_for(b"A20_LOGIN_NOFILE_OK", 30):
                print("server_login_probe: login rlimit baseline not applied",
                      file=sys.stderr)
                return 33
            if not wait_for(b"A20_LOGIN_AS_OK", 20):
                print("server_login_probe: login rlimit AS not applied",
                      file=sys.stderr)
                return 35
            if not wait_for(b"A20_LOGIN_CAPBND_OK", 20):
                print("server_login_probe: login cap_bounding not applied",
                      file=sys.stderr)
                return 34
            if not wait_for(b"A20_LOGIN_MLS_OK", 20):
                print("server_login_probe: login MLS ceiling not applied",
                      file=sys.stderr)
                return 37
            if not wait_for(b"A20_LOGIN_LL_ALLOW_OK", 20):
                print("server_login_probe: login Landlock allow failed",
                      file=sys.stderr)
                return 38
            if not wait_for(b"A20_LOGIN_LL_DENY_OK", 20):
                print("server_login_probe: login Landlock deny missing",
                      file=sys.stderr)
                return 39
            send("/bin/a20-su -c 'echo A20_SU_UID=$(id -u); "
                 "grep -q \"CapBnd:.*0000000000000000\" /proc/self/status && "
                 "echo A20_SU_CAPBND_\"OK\"; "
                 "grep -q \"MlsCeil:.*00000002\" /proc/self/status && "
                 "echo A20_SU_MLS_\"OK\"; "
                 "touch /tmp/a20-ll-su && echo A20_SU_LL_ALLOW_\"OK\"; "
                 "touch /srv/lltest/su 2>/dev/null || "
                 "echo A20_SU_LL_DENY_\"OK\"; "
                 "test \"$(ulimit -n)\" = 512 && echo A20_SU_NOFILE_\"OK\"; "
                 "test \"$(ulimit -v)\" = 524288 && echo A20_SU_AS_\"OK\"; "
                 "echo A20_SU_ROOT_\"OK\"' suuser\n")
            if not wait_for(b"A20_SU_ROOT_OK", 30):
                print("server_login_probe: root->user su failed",
                      file=sys.stderr)
                return 26
            if b"A20_SU_UID=1000" not in buf:
                print("server_login_probe: root->user su did not drop uid",
                      file=sys.stderr)
                return 26
            if b"A20_SU_CAPBND_OK" not in buf:
                print("server_login_probe: cap_bounding baseline not applied",
                      file=sys.stderr)
                return 30
            if b"A20_SU_MLS_OK" not in buf:
                print(bytes(buf[-2500:]).decode(errors="replace"),
                      file=sys.stderr)
                print("server_login_probe: MLS ceiling baseline not applied",
                      file=sys.stderr)
                return 40
            if b"A20_SU_LL_ALLOW_OK" not in buf:
                print(bytes(buf[-2500:]).decode(errors="replace"),
                      file=sys.stderr)
                print("server_login_probe: Landlock allow failed",
                      file=sys.stderr)
                return 41
            if b"A20_SU_LL_DENY_OK" not in buf:
                print("server_login_probe: Landlock deny missing",
                      file=sys.stderr)
                return 42
            if b"A20_SU_NOFILE_OK" not in buf:
                print("server_login_probe: rlimit nofile baseline not applied",
                      file=sys.stderr)
                return 31
            if b"A20_SU_AS_OK" not in buf:
                print("server_login_probe: rlimit AS baseline not applied",
                      file=sys.stderr)
                return 32
            nested = ('/bin/a20-su -c "printf \'%s\\\\n\' \''
                      + args.password
                      + '\' | /bin/a20-su --stdin -c \'echo '
                      + 'A20_SU_UID=$(id -u); echo A20_SU_USER_\\"OK\\"\' '
                      + 'root" suuser\n')
            send(nested)
            if not wait_for(b"A20_SU_USER_OK", 30):
                print("server_login_probe: user->root su failed",
                      file=sys.stderr)
                return 27
            if b"A20_SU_UID=0" not in buf:
                print("server_login_probe: user->root su did not become root",
                      file=sys.stderr)
                return 27
            # A non-root caller with a wrong password must not get root; this
            # also proves the broker did not trust a client-supplied identity.
            wrong = ('/bin/a20-su -c \'printf "%s\\\\n" "WrongPass!" | '
                     '/bin/a20-su --stdin -c "echo A20_WRONG_\\"OK\\"" root; '
                     'echo A20_INNER_"RC"=$?\' suuser\n')
            send(wrong)
            if not wait_for(b"A20_INNER_RC=1", 30):
                print("server_login_probe: wrong-password su did not fail",
                      file=sys.stderr)
                return 29
            if b"A20_WRONG_OK" in buf:
                print("server_login_probe: wrong-password su produced a shell",
                      file=sys.stderr)
                return 29
            send("test \"$(stat -c %a /bin/a20-su)\" = 755 && "
                 "test -z \"$(find /bin -perm -4000)\" && "
                 "echo A20_NO_SETUID_\"OK\"\n")
            if not wait_for(b"A20_NO_SETUID_OK", 20):
                print("server_login_probe: setuid binary remains in /bin",
                      file=sys.stderr)
                return 28

            # Password SSH must be served by a20-authd, not by Dropbear's own
            # shadow lookup.  Clear the audit log, prove a wrong password is
            # rejected, then require the successful login to leave an authd
            # verify record.  The LD_PRELOAD shim is the only producer of that
            # record on this path.
            send("rm -f /var/log/a20-audit.log; echo A20_LOG_\"CLEARED\"\n")
            if not wait_for(b"A20_LOG_CLEARED", 10):
                return 18
            ssh = shutil.which("ssh")
            setsid = shutil.which("setsid")
            if not ssh or not setsid:
                print("server_login_probe: ssh/setsid missing on host",
                      file=sys.stderr)
                return 19
            if not wait_tcp_port(ssh_port, 60):
                print("server_login_probe: guest SSH port never opened",
                      file=sys.stderr)
                return 20
            try:
                denied = ssh_run(ssh, setsid, ssh_port, args.password + "-wrong",
                                 "echo A20_SSH_WRONG_\"ACCEPTED\"", Path(tmp),
                                 "wrong")
                if denied.returncode == 0:
                    print("server_login_probe: wrong password was accepted",
                          file=sys.stderr)
                    return 21
                allowed = ssh_run(
                    ssh, setsid, ssh_port, args.password,
                    "echo A20_SSH_PASSWORD_\"OK\"; id; "
                    "grep -q authd-verify-ok /var/log/a20-audit.log && "
                    "echo A20_SSH_AUTHD_\"OK\"", Path(tmp), "right")
            except subprocess.TimeoutExpired:
                print("server_login_probe: SSH attempt timed out",
                      file=sys.stderr)
                return 23
            if (allowed.returncode != 0 or
                    "A20_SSH_PASSWORD_OK" not in allowed.stdout or
                    "uid=0(root)" not in allowed.stdout):
                print("server_login_probe: password SSH failed",
                      file=sys.stderr)
                print(allowed.stderr[-1500:], file=sys.stderr)
                return 22
            if "A20_SSH_AUTHD_OK" not in allowed.stdout:
                print("server_login_probe: SSH login bypassed authd",
                      file=sys.stderr)
                return 24
            print("SERVER_LOGIN_PROBE: ssh-password-authd PASS")

            # svcmgr must be the owner of authd: killing the daemon has to
            # produce an EXITED event and a fresh ready marker.  If init
            # silently fell back to starting authd directly, this times out.
            send("killall a20-authd 2>/dev/null; "
                 "i=0; while [ ! -e /run/a20-authd.ready ] && [ \"$i\" -lt 50 ]; "
                 "do i=$((i+1)); sleep 0.1 2>/dev/null || sleep 1; done; "
                 "test -e /run/a20-authd.ready && echo A20_AUTHD_\"RESTARTED\"\n")
            if not wait_for(b"A20_AUTHD_RESTARTED", 20):
                print("server_login_probe: authd was not restarted by svcmgr",
                      file=sys.stderr)
                return 15
            if b"SVC_MGR: crash detected name=authd" not in buf:
                print("server_login_probe: svcmgr did not log the authd exit",
                      file=sys.stderr)
                return 16
            send("exit\n")
            if not wait_for(b"A20OS login:", 30):
                return 10
            # The stage-2 shell must accept a second session, not only
            # respawn a dead prompt.
            send("root\n")
            if not wait_for(b"Password:", 30):
                return 11
            send(args.password + "\n")
            if not wait_for(b"# ", 30):
                return 12
            send("echo A20_SECOND_LOGIN_\"OK\"\n")
            if not wait_for(b"A20_SECOND_LOGIN_OK", 15):
                return 13
            print("SERVER_LOGIN_PROBE: PASS")
            return 0
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    finally:
        if args.keep_image:
            print(f"server_login_probe: image kept at {image}", file=sys.stderr)
        else:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
