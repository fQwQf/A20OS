"""Check the AArch64 BusyBox kernel against disposable disk images."""
import argparse
import os
from contextlib import contextmanager
from pathlib import Path
import secrets
import shutil
import subprocess
import tempfile

import pexpect


ROOT = Path(__file__).resolve().parents[2]
FORMATS = ("ext4", "vfat", "ntfs", "iso9660", "littlefs", "btrfs")
SERVICE_FORMATS = ("ext4", "vfat", "ntfs", "iso9660", "btrfs")
EXPECTED = b"first\nsecond\n"


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def image(path, mib):
    with path.open("xb") as f:
        f.truncate(mib << 20)


def prepare(work, service):
    seed = work / "seed"
    seed.mkdir()
    hello = seed / "HELLO.TXT"
    hello.write_bytes(b"seed\n")
    image(work / "ext4", 96)
    run("mkfs.ext4", "-qF", "-b", "4096", "-O", "^orphan_file",
        "-E", "lazy_itable_init=0,lazy_journal_init=0", "-d", seed, work / "ext4")
    image(work / "vfat", 96)
    run("mkfs.fat", "-F", "32", work / "vfat")
    run("mcopy", "-i", work / "vfat", hello, "::HELLO.TXT")
    image(work / "ntfs-empty", 96)
    run("mkntfs", "-FQ", work / "ntfs-empty", stdout=subprocess.DEVNULL)
    run("cp", "--sparse=always", work / "ntfs-empty", work / "ntfs")
    run("ntfscp", "-f", work / "ntfs", hello, "/HELLO.TXT")
    run("genisoimage", "-quiet", "-o", work / "iso9660", seed)
    lfs = ROOT / "kernel/external/littlefs"
    run("cc", "-O2", "-I", lfs, ROOT / "tools/fs/mkfs_lfs.c", lfs / "lfs.c",
        lfs / "lfs_util.c", "-o", work / "mkfs_lfs")
    run(work / "mkfs_lfs", work / "littlefs", "4")
    image(work / "btrfs", 192)
    run("mkfs.btrfs", "-q", "-r", seed, work / "btrfs")
    if service:
        tools = work / "tools"
        tools.mkdir()
        shutil.copy2(service, tools / "ufsd")
        run("make", "-s", "-C", ROOT / "user", "ARCH=aarch64", "btrfs-special-probe")
        shutil.copy2(ROOT / "build/user/aarch64/btrfs-special-probe", tools / "special-probe")
        image(work / "tools.img", 192)
        run("mkfs.btrfs", "-q", "-r", tools, work / "tools.img")


@contextmanager
def guest(kernel, disks, extra_args=()):
    args = ["-machine", "virt", "-cpu", "cortex-a57", "-m", "1G", "-smp", "1",
            "-nographic", "-monitor", "none", "-global", "virtio-mmio.force-legacy=false",
            "-kernel", str(kernel)]
    for i, (disk, readonly) in enumerate(disks):
        drive = f"file={disk},format=raw,if=none,id=d{i}"
        args += ["-drive", drive + (",readonly=on" if readonly else ""),
                 "-device", f"virtio-blk-device,drive=d{i},bus=virtio-mmio-bus.{i}"]
    vm = pexpect.spawn("qemu-system-aarch64", args + list(extra_args), encoding="utf-8",
                       codec_errors="replace", timeout=90)
    try:
        if vm.expect([r"A20OS login:", r"(?m)^# "]) == 0:
            password = secrets.token_hex(12)
            vm.sendline("root")
            for prompt in ("New root password:", "Retype new password:", "Password:"):
                vm.expect_exact(prompt)
                vm.sendline(password)
            vm.expect_exact("# ")

        def execute(command):
            vm.sendline(command + '; echo status-"$?"-end')
            vm.expect(r"\r\nstatus-(\d+)-end\r\n")
            if vm.match[1] != "0":
                raise RuntimeError(f"{command}\n{vm.before}")
            vm.expect_exact("# ")

        yield execute
    finally:
        vm.close(force=True)


def check_host(fs, disk, original):
    if fs == "iso9660":
        if disk.read_bytes() != original.read_bytes():
            raise RuntimeError("ISO9660 image changed during the read-only test")
        return
    if fs == "littlefs":
        return  # checked by remounting through the VFS
    if fs == "vfat":
        run("fsck.fat", "-n", disk)
        persisted = run("mtype", "-i", disk, "::DATA.TXT", capture_output=True).stdout
    elif fs == "ext4":
        run("e2fsck", "-fn", disk)
        persisted = run("debugfs", "-R", "cat /DATA.TXT", disk, capture_output=True).stdout
    elif fs == "ntfs":
        run("ntfsfix", "-n", disk)
        persisted = run("ntfscat", disk, "/DATA.TXT", capture_output=True).stdout
    else:
        run("btrfs", "check", "--readonly", "--check-data-csum", disk)
        with tempfile.TemporaryDirectory(dir=disk.parent) as restored:
            run("btrfs", "restore", disk, restored)
            persisted = (Path(restored) / "DATA.TXT").read_bytes()
    if persisted != EXPECTED:
        raise RuntimeError(f"{fs}: host read back {persisted!r}")


def check(work, kernel, fs, service=False, empty=False):
    disks = [(work / "tools.img", True)] if service else []
    disk = work / "guest.img"
    original = work / ("ntfs-empty" if empty else fs)
    if fs != "ramfs":
        run("cp", "--sparse=always", original, disk)
        disks.append((disk, False))
    mount = f"mount -t {fs} {'none' if fs == 'ramfs' else '/dev/vda'} /mnt/check"
    with guest(kernel, disks) as cmd:
        cmd("mkdir -p /mnt/check /mnt/tools")
        if service:
            cmd("mount -t btrfs -o ro /dev/vda /mnt/tools")
            name = "fat" if fs == "vfat" else fs
            mount = (f"/mnt/tools/ufsd /mnt/check 1 {name} </dev/null >/dev/null 2>&1 & "
                     "i=0; until grep -q '/mnt/check uxfs' /proc/mounts || [ $i -eq 8 ]; "
                     "do sleep 1; i=$((i+1)); done; grep -q '/mnt/check uxfs' /proc/mounts")
        cmd(mount)
        if fs == "iso9660":
            cmd('test "$(cat /mnt/check/hello.txt)" = seed && ! touch /mnt/check/DENIED')
        else:
            if fs == "littlefs":
                cmd("grep -q 'pair-block commits' /mnt/check/hello.txt")
            elif fs != "ramfs" and not empty:
                cmd('test "$(cat /mnt/check/HELLO.TXT)" = seed')
            cmd("echo first > /mnt/check/DATA.TXT && echo second >> /mnt/check/DATA.TXT"
                " && echo drop > /mnt/check/GONE.TXT && rm /mnt/check/GONE.TXT && sync")
            if not service:
                cmd("mkdir /mnt/check/sub && echo nested > /mnt/check/sub/child"
                    " && ! rmdir /mnt/check/sub && rm /mnt/check/sub/child && rmdir /mnt/check/sub")
            verify = ('test "$(head -n 1 /mnt/check/DATA.TXT)" = first'
                      ' && test "$(tail -n 1 /mnt/check/DATA.TXT)" = second && test ! -e /mnt/check/GONE.TXT')
            cmd(verify)
            if service and fs == "btrfs":
                cmd("mkdir /mnt/check/endpoints && /mnt/tools/special-probe create /mnt/check/endpoints")
                cmd("/mnt/tools/special-probe io /mnt/check/endpoints && /mnt/tools/special-probe unlinked /mnt/check/endpoints")
            if fs != "ramfs":
                cmd("umount /mnt/check")
                cmd(mount)
                cmd(verify)
                if service and fs == "btrfs":
                    cmd("/mnt/tools/special-probe verify /mnt/check/endpoints")
        cmd("umount /mnt/check")
    if fs != "ramfs":
        check_host(fs, disk, original)
    print(f"PASS {fs} ({'ufsd' if service else 'kernel'}{' on empty volume' if empty else ''})", flush=True)


def check_snapshots(work, kernel):
    disk = work / "snapshots.img"
    image(disk, 192)
    seed = work / "reflink-tools"
    seed.mkdir()
    run("make", "-s", "-C", ROOT / "user", "ARCH=aarch64", "btrfs-reflink-probe")
    shutil.copy2(ROOT / "build/user/aarch64/btrfs-reflink-probe", seed / "reflink-probe")
    run("mkfs.btrfs", "-q", "-r", seed, disk)
    with guest(kernel, [(disk, False)]) as cmd:
        cmd("mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test")
        cmd("cd /mnt/test && a20-btrfs create live && echo original > live/data")
        cmd("dd if=/dev/zero of=live/large bs=4096 count=8 && a20-btrfs create live/nested")
        cmd("a20-btrfs quota-enable . && a20-btrfs usage live | grep -q Referenced && a20-btrfs limit 1 live")
        cmd("! dd if=/dev/zero of=live/over-limit bs=4096 count=6 && test ! -s live/over-limit")
        cmd("a20-btrfs limit none live && rm -f live/over-limit")
        cmd("./reflink-probe")
        cmd("a20-btrfs clone live/large copy && cmp copy live/large")
        cmd('a20-btrfs clone-range ref-source copy 4096 4096 8192 && test "$(dd if=copy bs=1 skip=8192 count=1 2>/dev/null)" = b')
        cmd("ln live/data live/alias && ln -s alias live/symlink && chmod 640 live/data")
        cmd("a20-btrfs snapshot -r live saved && a20-btrfs snapshot live writable")
        cmd('test "$(readlink saved/symlink)" = alias && test "$(stat -c %a saved/data)" = 640')
        cmd("echo changed > live/data && rm live/large && echo fork > writable/data")
        cmd('test "$(cat saved/data)" = original && test "$(wc -c < saved/large)" -eq 32768')
        cmd('test "$(cat saved/symlink)" = original && test "$(cat live/alias)" = changed')
        cmd("! touch saved/denied && test -d saved/nested && ! test -e saved/nested/data")
        cmd("a20-btrfs list . | grep -q nested && a20-btrfs list . | grep -q saved")
        cmd("mv writable renamed && mv renamed live/relocated && test -f live/relocated/data")
        cmd("mv live/relocated writable && ! mv live live/nested/cycle")
        cmd("a20-btrfs delete writable && test ! -e writable && a20-btrfs set-default saved")
        cmd("cd / && umount /mnt/test && mount -t btrfs -o ro /dev/vda /mnt/test")
        cmd('test "$(cat /mnt/test/data)" = original && umount /mnt/test')
        cmd("mount -t btrfs -o subvol=/live /dev/vda /mnt/test")
        cmd('test "$(cat /mnt/test/data)" = changed && umount /mnt/test')
        cmd("mount -t btrfs -o subvolid=5 /dev/vda /mnt/test && a20-btrfs set-default /mnt/test")
        cmd("umount /mnt/test")
    run("btrfs", "check", "--readonly", "--check-data-csum", disk)
    print("PASS Btrfs subvolumes, snapshots and default-root switching", flush=True)


def check_btrfs_squota(work, kernel):
    disk = work / "simple-quota.img"
    image(disk, 192)
    run("mkfs.btrfs", "-q", disk)
    with guest(kernel, [(disk, False)]) as cmd:
        cmd("mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test")
        cmd('test "$(a20-btrfs quota-status .)" = disabled && a20-btrfs quota-enable --simple .')
        cmd('test "$(a20-btrfs quota-status .)" = simple && a20-btrfs qgroup create 1/77 .')
        cmd("a20-btrfs qgroup assign 0/5 1/77 . && a20-btrfs create live")
        cmd("dd if=/dev/urandom of=live/data bs=65536 count=1 && : >live/more && sha256sum live/data >expect")
        cmd("a20-btrfs qgroup create 1/88 . && ! a20-btrfs create -i 1/999 bad && test ! -e bad")
        cmd("a20-btrfs snapshot -i 1/77 -r -i 1/88 live saved")
        cmd('test "$(a20-btrfs usage 1/88 .)" = "$(a20-btrfs usage saved)"')
        cmd('owner=$(a20-btrfs show live | cut -d" " -f2) && budget=$(a20-btrfs usage 1/77 . | cut -d" " -f2) && test "$budget" -gt 65536')
        cmd('a20-btrfs limit -e "$budget" 1/77 . && ! dd if=/dev/zero of=live/more bs=65536 count=1')
        cmd('test "$(wc -c <live/more)" -eq 0 && a20-btrfs limit -e none 1/77 . && a20-btrfs delete live')
        cmd('test "$(a20-btrfs usage 0/$owner . | cut -d" " -f2)" -eq 65536 && ! a20-btrfs qgroup destroy 0/$owner .')
        cmd("cd / && umount /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test")
        cmd('sed "s@live/@saved/@" expect | sha256sum -c - && a20-btrfs delete saved && ! a20-btrfs usage 0/$owner .')
        cmd('a20-btrfs qgroup remove 0/5 1/77 . && a20-btrfs qgroup destroy 1/77 . && a20-btrfs qgroup destroy 1/88 .')
        cmd('a20-btrfs quota-disable . && a20-btrfs quota-enable . && test "$(a20-btrfs quota-status .)" = full')
        cmd("a20-btrfs quota-disable . && cd / && umount /mnt/test")
    run("btrfs", "check", "--readonly", "--check-data-csum", disk)
    print("PASS Btrfs simple quotas, hierarchy limits and deleted snapshot owners", flush=True)


def check_btrfs_array(work, kernel):
    members = [work / f"array-{n}.img" for n in range(4)]
    for disk in members:
        image(disk, 192)
    run("mkfs.btrfs", "-q", "-m", "raid1c4", "-d", "raid10", *members)
    with guest(kernel, [(disk, False) for disk in members]) as cmd:
        cmd("mkdir -p /mnt/data /mnt/other")
        cmd("! mount -t btrfs /dev/vda /mnt/data")
        opts = "device=/dev/vdb,device=/dev/vdc,device=/dev/vdd"
        cmd(f"mount -t btrfs -o {opts} /dev/vda /mnt/data")
        cmd('a20-btrfs devices /mnt/data > /tmp/devices && test "$(grep -c /dev/vd /tmp/devices)" = 4')
        cmd("! mount -t btrfs /dev/vdb /mnt/other")
        cmd("cd /mnt/data && dd if=/dev/urandom of=data bs=65536 count=4 && sha256sum data > expected")
        cmd("a20-btrfs snapshot -r . saved && echo changed > data")
        cmd("cd saved && sha256sum -c expected && cd / && umount /mnt/data")
        opts = "device=/dev/vda,device=/dev/vdb,device=/dev/vdc"
        cmd(f"mount -t btrfs -o ro,subvol=saved,{opts} /dev/vdd /mnt/data")
        cmd("cd /mnt/data && sha256sum -c expected && cd / && umount /mnt/data")
        remaining = "device=/dev/vdb,device=/dev/vdc"
        cmd(f"mount -t btrfs -o degraded,{remaining} /dev/vda /mnt/data")
        cmd("cd /mnt/data && echo degraded > data && a20-btrfs snapshot -r . while-degraded")
        cmd("echo later > data && grep -q degraded while-degraded/data && cd / && umount /mnt/data")
        cmd(f"mount -t btrfs -o ro,degraded,subvol=saved,{remaining} /dev/vda /mnt/data")
        cmd('a20-btrfs devices /mnt/data | grep -q missing')
        cmd("cd /mnt/data && sha256sum -c expected && cd / && umount /mnt/data")
    print("PASS Btrfs four-device RAID10 and RAID1C4 snapshot", flush=True)


def check_btrfs_parity(work, kernel):
    for profile, count, missing in (("raid5", 3, 1), ("raid6", 4, 2)):
        disks = [work / f"{profile}-{i}.img" for i in range(count)]
        for disk in disks:
            image(disk, 192)
        run("mkfs.btrfs", "-q", "-d", profile, "-m", profile, *disks)
        devices = ",".join(f"device=/dev/vd{chr(97+i)}" for i in range(1, count))
        with guest(kernel, [(d, False) for d in disks]) as cmd:
            cmd(f"mkdir -p /mnt/data && mount -t btrfs -o {devices} /dev/vda /mnt/data && cd /mnt/data")
            cmd("a20-btrfs create live && cd live && dd if=/dev/urandom of=data bs=65536 count=20")
            cmd("sha256sum data > expected && cd .. && a20-btrfs snapshot -r live before && cd / && umount /mnt/data")
        with guest(kernel, [(d, False) for d in disks[missing:]]) as cmd:
            cmd("mkdir -p /mnt/data && mount -t btrfs -o degraded,device=/dev/vdb /dev/vda /mnt/data && cd /mnt/data")
            cmd("cd before && sha256sum -c expected && cd ../live && dd if=/dev/urandom of=data bs=65536 count=15")
            cmd("sha256sum data > expected && cd .. && a20-btrfs snapshot -r live during && cd / && umount /mnt/data")
        with guest(kernel, [(d, False) for d in disks]) as cmd:
            cmd(f"mkdir -p /mnt/data && mount -t btrfs -o {devices} /dev/vda /mnt/data && cd /mnt/data")
            cmd(f"a20-btrfs filesystem df . | grep -q '^Data  {profile.upper()}' && cd during && sha256sum -c expected")
            cmd("cd .. && a20-btrfs device remove 1 .")
            cmd(f"! a20-btrfs device remove 2 . 2>/tmp/raid-min && grep -q 'Too few remaining devices for {profile.upper()}' /tmp/raid-min")
            cmd("cd before && sha256sum -c expected && cd / && umount /mnt/data")
        # After the removal, the minimum-width parity layout has one data
        # column. Read both generations using only a formerly absent member
        # (or the remaining survivor on the two-device RAID5 layout).
        with guest(kernel, [(disks[1], False)]) as cmd:
            cmd("mkdir -p /mnt/data && mount -t btrfs -o ro,degraded /dev/vda /mnt/data")
            cmd("cd /mnt/data/before && sha256sum -c expected && cd ../during && sha256sum -c expected && cd / && umount /mnt/data")
        print(f"PASS Btrfs {profile.upper()} degraded writes, snapshot recovery and parity after removal", flush=True)


def check_btrfs_degraded(work, kernel):
    disks = [work / f"rebuild-{i}.img" for i in range(3)]
    for disk in disks:
        image(disk, 160)
    run("mkfs.btrfs", "-q", "-d", "raid1", "-m", "raid1", "-O", "squota", *disks[:2])
    with guest(kernel, [(disk, False) for disk in disks]) as cmd:
        cmd("mkdir -p /mnt/data /mnt/other && mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/data")
        cmd("cd /mnt/data && dd if=/dev/urandom of=payload bs=65536 count=8 && sha256sum payload > expected")
        cmd("a20-btrfs snapshot -r . before && cd / && umount /mnt/data")
        cmd("mount -t btrfs -o degraded /dev/vdb /mnt/data && ! mount -t btrfs -o degraded /dev/vda /mnt/other")
        cmd("cd /mnt/data && a20-btrfs devices . | grep -q '^1 .*missing$'")
        cmd("a20-btrfs filesystem df . | grep -q '^Data  RAID1  [1-9][0-9]*  [1-9][0-9]*$'")
        cmd("echo surviving > payload && a20-btrfs snapshot -r . during && echo latest > payload")
        cmd("cd / && umount /mnt/data && mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/data")
        cmd("cd /mnt/data && grep -q latest payload && grep -q surviving during/payload")
        cmd("cd before && sha256sum -c expected && cd / && umount /mnt/data")
    # Boot without the previous survivor. Only the resynchronized mirror and
    # a blank replacement remain. Repair the missing devid and detach again.
    with guest(kernel, [(disks[0], False), (disks[2], False)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs -o degraded /dev/vda /mnt/data && cd /mnt/data")
        cmd("a20-btrfs devices . | grep -q '^2 .*missing$' && grep -q surviving during/payload")
        cmd("grep -q latest payload && cd before && sha256sum -c expected && cd ..")
        cmd("! a20-btrfs device remove missing . && a20-btrfs replace start 2 /dev/vdb .")
        cmd("a20-btrfs devices . | grep -q '^2 .* /dev/vdb$' && a20-btrfs replace status . | grep -q finished")
        cmd("echo rebuilt > payload && a20-btrfs snapshot -r . after && cd / && umount /mnt/data")
    with guest(kernel, [(disks[2], False)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs -o ro,degraded /dev/vda /mnt/data && cd /mnt/data")
        cmd("a20-btrfs filesystem df . | grep -q '^Metadata  RAID1 '")
        cmd("grep -q rebuilt after/payload && grep -q surviving during/payload && cd before && sha256sum -c expected")
        cmd("cd / && umount /mnt/data")
    print("PASS Btrfs degraded writes, stale mirror resync, missing-device replacement and snapshots", flush=True)


def check_btrfs_missing_remove(work, kernel):
    disks = [work / f"missing-{i}.img" for i in range(6)]
    for disk in disks:
        image(disk, 160)
    run("mkfs.btrfs", "-q", "-m", "raid1c4", "-d", "raid1c4", *disks[:4])
    # The kernel sees just two original mirrors and two blank disks.
    with guest(kernel, [(disks[i], False) for i in (0, 2, 4, 5)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs -o degraded,device=/dev/vdb /dev/vda /mnt/data && cd /mnt/data")
        cmd('test "$(a20-btrfs devices . | grep -c missing)" = 2')
        cmd("dd if=/dev/urandom of=payload bs=65536 count=4 && sha256sum payload > expected && a20-btrfs snapshot -r . saved")
        cmd("a20-btrfs replace start 4 /dev/vdc . && a20-btrfs devices . | grep -q '^4 .* /dev/vdc$'")
        cmd("a20-btrfs devices . | grep -q '^2 .*missing$' && a20-btrfs device add /dev/vdd .")
        cmd("a20-btrfs device remove missing . && ! a20-btrfs device remove missing .")
        cmd("a20-btrfs devices . | grep -q '^5 .* /dev/vdd$' && ! a20-btrfs devices . | grep -q missing")
        cmd("cd saved && sha256sum -c expected && cd .. && echo repaired > payload && cd / && umount /mnt/data")
    with guest(kernel, [(disks[5], False)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs -o ro,degraded /dev/vda /mnt/data && cd /mnt/data")
        cmd("grep -q repaired payload && cd saved && sha256sum -c expected && cd / && umount /mnt/data")
    print("PASS Btrfs two missing RAID1C4 members, replacement, addition and removal by missing selector", flush=True)


def check_btrfs_balance(work, kernel):
    disks = [work / f"balance-{i}.img" for i in range(2)]
    for disk in disks:
        image(disk, 192)
    run("mkfs.btrfs", "-q", "-d", "single", "-m", "dup", disks[0])
    with guest(kernel, [(d, False) for d in disks]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs /dev/vda /mnt/data && cd /mnt/data")
        cmd("dd if=/dev/urandom of=data bs=65536 count=20 && sha256sum data > expected")
        cmd("a20-btrfs snapshot -r . saved && echo changed > data && a20-btrfs device add /dev/vdb .")
        cmd("a20-btrfs balance status . | grep -q 'No balance' && ! a20-btrfs balance resume .")
        cmd("! a20-btrfs balance start -dconvert=raid1c3 . && ! a20-btrfs balance start -mconvert=single .")
        cmd("a20-btrfs balance start -dusage=0,limit=1 .")
        cmd("a20-btrfs balance start -dconvert=raid1,soft -mconvert=raid1,soft .")
        cmd("a20-btrfs balance start -dconvert=raid1,soft -mconvert=raid1,soft . | grep -q '0 of 0'")
        cmd("a20-btrfs filesystem df . | grep -q '^Data  RAID1' && ! a20-btrfs filesystem df . | grep -E 'SINGLE|DUP'")
        cmd("a20-btrfs snapshot -r saved another && cd another && sha256sum -c expected && cd / && umount /mnt/data")
    for disk in disks:
        with guest(kernel, [(disk, False)]) as cmd:
            cmd("mkdir -p /mnt/data && mount -t btrfs -o ro,degraded /dev/vda /mnt/data && cd /mnt/data")
            cmd("grep -q changed data && cd saved && sha256sum -c expected && cd ../another && sha256sum -c expected")
            cmd("! a20-btrfs balance start -dusage=0 . && cd / && umount /mnt/data")
    print("PASS Btrfs online balance, profile conversion and snapshots from either mirror", flush=True)


def check_btrfs_device_add(work, kernel):
    source, target, formatted = (work / f"online-{i}.img" for i in range(3))
    image(source, 192)
    image(target, 384)
    # Expose a final partial cache page, as on a sector-aligned partition.
    with target.open("r+b") as f:
        f.truncate((384 << 20) + 512)
    image(formatted, 96)
    run("mkfs.btrfs", "-q", source)
    run("mkfs.ext4", "-qF", "-O", "^orphan_file", formatted)
    with guest(kernel, [(d, False) for d in (source, target, formatted)]) as cmd:
        cmd("mkdir -p /mnt/data /mnt/other && mount -t btrfs -o ro /dev/vda /mnt/data")
        cmd("! a20-btrfs device add /dev/vdb /mnt/data")
        cmd("umount /mnt/data && mount -t btrfs /dev/vda /mnt/data && cd /mnt/data")
        cmd("echo original > note && a20-btrfs snapshot -r . before")
        cmd("mount -t ext4 /dev/vdc /mnt/other && ! a20-btrfs device add /dev/vdc .")
        cmd("umount /mnt/other && ! a20-btrfs device add /dev/vdc .")
        cmd("a20-btrfs device add /dev/vdb . && ! a20-btrfs device add /dev/vdb .")
        cmd("a20-btrfs devices . | grep -q '^2  0  402653184  /dev/vdb$'")
        cmd("echo changed > note && dd if=/dev/urandom of=payload bs=65536 count=144 && sync")
        cmd("sha256sum payload > expected && a20-btrfs devices . | grep -q '^2  [1-9]'")
        cmd('test "$(cat before/note)" = original && cd / && umount /mnt/data')
        cmd("! mount -t btrfs /dev/vda /mnt/data")
        cmd("mount -t btrfs -o device=/dev/vda /dev/vdb /mnt/data && cd /mnt/data")
        cmd('sha256sum -c expected && test "$(cat before/note)" = original')
        cmd("cd / && umount /mnt/data")
    print("PASS Btrfs online device add, snapshot isolation and writes on the new member", flush=True)


def check_btrfs_device_remove(work, kernel):
    source, target, tiny = (work / f"evacuate-{i}.img" for i in range(3))
    seed = work / "evacuate-seed"
    seed.mkdir()
    (seed / "payload").write_bytes(os.urandom(4 << 20))
    image(source, 256)
    image(target, 16)
    image(tiny, 2)
    run("mkfs.btrfs", "-q", "-m", "dup", "-r", seed, source)
    with guest(kernel, [(d, False) for d in (source, target, tiny)]) as cmd:
        cmd("mkdir -p /mnt/data /mnt/test && mount -t btrfs /dev/vda /mnt/data && cd /mnt/data")
        cmd("sha256sum payload > expected && a20-btrfs snapshot -r . saved")
        cmd("a20-btrfs device add /dev/vdc . && ! a20-btrfs device remove 1 . 2>/tmp/err")
        cmd("grep -iq space /tmp/err && sha256sum -c expected && a20-btrfs device remove /dev/vdc .")
        cmd("a20-btrfs device add /dev/vdb . && ! a20-btrfs device remove 99 .")
        cmd("exec 5>live && echo before >&5 && a20-btrfs device remove 1 .")
        cmd("echo after >&5 && exec 5>&- && sync && grep -q after live")
        cmd("a20-btrfs devices . | grep -q '^2  [1-9][0-9]*  16777216  /dev/vdb$'")
        cmd("grep -q '^/dev/vdb /mnt/data btrfs ' /proc/mounts && ! a20-btrfs device remove /dev/vdb .")
        cmd("a20-btrfs device add /dev/vda . && a20-btrfs device remove /dev/vda .")
        cmd("cd saved && sha256sum -c expected && cd / && umount /mnt/data")
        cmd("! mount -t btrfs /dev/vda /mnt/test")
        cmd("mount -t btrfs -o ro /dev/vdb /mnt/data && cd /mnt/data")
        cmd("! a20-btrfs device remove 2 .")
        cmd("sha256sum -c expected && cd saved && sha256sum -c expected && cd / && umount /mnt/data")
    run("btrfs", "check", "--readonly", "--check-data-csum", target)
    print("PASS Btrfs primary device removal, compact relocation, open file and readonly snapshot", flush=True)


def check_btrfs_device_replace(work, kernel):
    source, target, small = (work / f"replace-{i}.img" for i in range(3))
    seed = work / "replace-seed"
    seed.mkdir()
    (seed / "payload").write_bytes(os.urandom(16 << 20))
    image(source, 128)
    image(target, 160)
    image(small, 16)
    run("mkfs.btrfs", "-q", "-m", "dup", "-r", seed, source)
    with guest(kernel, [(d, False) for d in (source, target, small)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs /dev/vda /mnt/data && cd /mnt/data")
        cmd("a20-btrfs replace status . | grep -q 'never started' && ! a20-btrfs replace cancel .")
        cmd("sha256sum payload > expected && a20-btrfs snapshot -r . saved")
        cmd("! a20-btrfs replace start 1 /dev/vda . && ! a20-btrfs replace start 1 /dev/vdc .")
        cmd("! a20-btrfs replace start 99 /dev/vdb . && sha256sum -c expected")
        cmd("(a20-btrfs replace start 1 /dev/vdb . >/tmp/replace-log 2>&1; echo $? >/tmp/replace-rc) & "
            "worker=$!; while [ ! -f /tmp/replace-rc ]; do "
            "case \"$(a20-btrfs replace status .)\" in running*) a20-btrfs replace cancel . && break;; esac; done; "
            "wait $worker && test \"$(cat /tmp/replace-rc)\" = 1 && a20-btrfs replace status . | grep -q canceled")
        cmd("cd / && umount /mnt/data && mount -t btrfs /dev/vda /mnt/data && cd /mnt/data")
        cmd("a20-btrfs replace status . | grep -q canceled && sha256sum -c expected")
        cmd("exec 5>live && echo before >&5 && a20-btrfs replace start -r /dev/vda /dev/vdb .")
        cmd("a20-btrfs replace status . | grep -q 'finished  100.0%' && echo after >&5 && exec 5>&-")
        cmd("a20-btrfs devices . | grep -q '^1  [1-9][0-9]*  134217728  /dev/vdb$'")
        cmd("grep -q '^/dev/vdb /mnt/data btrfs ' /proc/mounts && grep -q after live")
        cmd("echo changed > payload && cd / && umount /mnt/data && ! mount -t btrfs /dev/vda /mnt/data")
    with guest(kernel, [(target, False)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs /dev/vda /mnt/data && cd /mnt/data")
        cmd("a20-btrfs replace status . | grep -q finished && grep -q changed payload")
        cmd("cd saved && sha256sum -c expected && cd .. && a20-btrfs snapshot -r . after")
        cmd("cd / && umount /mnt/data")
    run("btrfs", "check", "--readonly", "--check-data-csum", target)
    print("PASS Btrfs replacement, source detached, open file, persistent status and snapshot", flush=True)


def check_btrfs_metadata_growth(work, kernel):
    seed = work / "metadata-seed"
    seed.mkdir()
    for i in range(5600):
        file = seed / f"f{i}"
        file.touch()
        os.setxattr(file, "user.payload", bytes(3000))
    disk = work / "metadata-growth.img"
    image(disk, 384)
    run("mkfs.btrfs", "-q", "-n", "4k", "-m", "dup", "-r", seed, disk)

    def count_groups():
        tree = run("btrfs", "inspect-internal", "dump-tree", "-t", "chunk", disk,
                   stdout=subprocess.PIPE, text=True)
        return tree.stdout.count("type METADATA|DUP")

    initial = count_groups()
    with guest(kernel, [(disk, False)]) as cmd:
        cmd("mkdir -p /mnt/data && mount -t btrfs /dev/vda /mnt/data")
        cmd("cd /mnt/data && echo original > f17 && a20-btrfs snapshot -r . saved")
        cmd('echo after > f17 && test "$(cat saved/f17)" = original')
        cmd("cd / && umount /mnt/data")
    assert count_groups() > initial
    run("btrfs", "check", "--readonly", "--check-data-csum", disk)
    print("PASS Btrfs metadata block-group growth under snapshot pressure", flush=True)


def check_btrfs_compression(work, kernel):
    seed = work / "compression-seed"
    seed.mkdir()
    (seed / "data").write_bytes(b"guest-compression" * 8192)
    for kind in ("zlib", "lzo", "zstd"):
        disk = work / f"compressed-{kind}.img"
        image(disk, 192)
        run("mkfs.btrfs", "-q", "--compress", kind, "-r", seed, disk)
        with guest(kernel, [(disk, False)]) as cmd:
            cmd(f"mkdir -p /mnt/test && mount -t btrfs -o compress={kind} /dev/vda /mnt/test")
            cmd('cd /mnt/test && test "$(wc -c < data)" -eq 139264 && head -c 17 data | grep -q guest-compression')
            cmd("a20-btrfs snapshot -r . before && dd if=/dev/zero of=data bs=32768 count=2")
            cmd('test "$(head -c 17 before/data)" = guest-compression && cd / && umount /mnt/test')
        run("btrfs", "check", "--readonly", "--check-data-csum", disk)
        dest = work / f"restored-{kind}"
        dest.mkdir()
        run("btrfs", "restore", disk, dest)
        assert (dest / "data").read_bytes() == bytes(65536)
        print(f"PASS Btrfs {kind} compressed write and snapshot", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path, help="AArch64 QEMU virt BusyBox RAMFS kernel")
    parser.add_argument("--ufsd", type=Path, help="also exercise the native AArch64 ufsd executable")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="a20-diskfs-") as directory:
        work = Path(directory)
        prepare(work, args.ufsd)
        for fs in (*FORMATS, "ramfs"):
            check(work, args.kernel, fs)
        check(work, args.kernel, "ntfs", empty=True)
        check_snapshots(work, args.kernel)
        check_btrfs_squota(work, args.kernel)
        check_btrfs_compression(work, args.kernel)
        check_btrfs_metadata_growth(work, args.kernel)
        check_btrfs_array(work, args.kernel)
        check_btrfs_parity(work, args.kernel)
        check_btrfs_balance(work, args.kernel)
        check_btrfs_degraded(work, args.kernel)
        check_btrfs_missing_remove(work, args.kernel)
        check_btrfs_device_add(work, args.kernel)
        check_btrfs_device_remove(work, args.kernel)
        check_btrfs_device_replace(work, args.kernel)
        from btrfs_stream_test import check_streams
        check_streams(work, args.kernel)
        from btrfs_verity_test import check_verity
        check_verity(work, args.kernel)
        if args.ufsd:
            for fs in SERVICE_FORMATS:
                check(work, args.kernel, fs, service=True)


if __name__ == "__main__":
    main()
