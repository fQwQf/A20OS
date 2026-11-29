"""Exercise large journal transactions with the AArch64 BusyBox RAMFS kernel.

Run with python3 tools/fs/ext4_journal_batch_test.py /path/to/kernel.elf.
Only sparse temporary images are used. Requires pexpect, QEMU and e2fsprogs.
"""
import argparse
import contextlib
from pathlib import Path
import re
import struct
import subprocess
import tempfile

import pexpect


CASES = ("auto", "auto-large", "tuned", "post-recover-flag", "post-journal",
         "post-commit", "post-checkpoint")


@contextlib.contextmanager
def guest(kernel, disk, log):
    args = ["-M", "virt,gic-version=2", "-cpu", "cortex-a57", "-m", "1G",
            "-nographic", "-monitor", "none",
            # The commit-size trace is a debug-level klog record. Enable it
            # explicitly so the gate observes batching without making every
            # production fsync pay for serial formatting.
            "-append", "a20.log.level=debug",
            "-global", "virtio-mmio.force-legacy=false",
            "-kernel", str(kernel), "-drive", f"if=none,file={disk},format=raw,id=d",
            "-device", "virtio-blk-device,bus=virtio-mmio-bus.0,drive=d"]
    vm = pexpect.spawn("qemu-system-aarch64", args, encoding="utf-8",
                       codec_errors="replace", timeout=90)
    try:
        with log.open("w") as serial:
            vm.logfile_read = serial
            vm.expect_exact("A20OS BusyBox RAMFS")
            vm.expect_exact("# ")
            yield vm
    finally:
        vm.close(force=True)


def run(vm, command):
    vm.sendline(command + "; echo result-$?-end")
    vm.expect(r"\r\nresult-(\d+)-end\r\n")
    if vm.match[1] != "0":
        raise RuntimeError(f"{command} failed\n{vm.before}")


def poweroff(vm):
    vm.sendline("poweroff")
    vm.expect_exact("[SD] POWER_OFF entry")
    vm.expect(pexpect.EOF)
    vm.close()
    assert vm.exitstatus == 0


def prepare_disk(disk, seed, journal_mb):
    with disk.open("wb") as image:
        image.truncate(96 << 20)
    subprocess.run(["mke2fs", "-qF", "-t", "ext4", "-b", "4096", "-J", f"size={journal_mb}",
                    "-O", "^orphan_file", "-E", "lazy_itable_init=0,lazy_journal_init=0",
                    "-d", str(seed), str(disk)], check=True)
    # Start the clean, unchecksummed fixture's next transaction near the end
    # of the log. Its first data group wraps when more than 64 blocks are used.
    block = int(subprocess.check_output(["debugfs", "-R", "bmap <8> 0", str(disk)],
                                        stderr=subprocess.DEVNULL))
    with disk.open("r+b") as image:
        image.seek(block * 4096)
        sb = image.read(1024)
        assert struct.unpack_from(">II", sb) == (0xC03B3998, 4)
        assert struct.unpack_from(">I", sb, 28)[0] == 0
        assert struct.unpack_from(">I", sb, 40)[0] & 0x18 == 0
        blocks = struct.unpack_from(">I", sb, 16)[0]
        image.seek(block * 4096 + 88)
        image.write(struct.pack(">I", blocks - 64))
    return blocks - 64


def verify_external_replay(disk, directory, entries):
    # Recover a copy with e2fsprogs before A20OS can clear the commit.
    copy = directory / "external.img"
    subprocess.run(["cp", "--sparse=always", str(disk), str(copy)], check=True)
    result = subprocess.run(["e2fsck", "-pE", "journal_only", str(copy)],
                            capture_output=True, text=True)
    if result.returncode not in (0, 1):
        raise RuntimeError(result.stdout + result.stderr)
    subprocess.run(["e2fsck", "-fn", str(copy)], check=True, stdout=subprocess.DEVNULL)
    restored = directory / "external"
    restored.mkdir()
    subprocess.run(["debugfs", "-R", f"rdump / {restored}", str(copy)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for i in range(entries):
        assert (restored / f"d{i:03}" / "new").read_bytes() == b"marker\n"


def exercise(kernel, directory, case):
    seed = directory / "seed"
    seed.mkdir()
    crash = case.startswith("post-")
    entries = 300 if crash else 520
    for i in range(entries):
        (seed / f"d{i:03}").mkdir()
    disk = directory / "fs.img"
    head = prepare_disk(disk, seed, 16 if case == "auto-large" else 4)
    mount = "mkdir -p /mnt && mount -t ext4 /dev/vda /mnt"
    log = directory / "write.log"
    with guest(kernel, disk, log) as vm:
        run(vm, mount)
        if case == "auto-large":
            run(vm, "echo batch=60 > /proc/a20/journal && echo batch=auto > /proc/a20/journal")
            run(vm, "grep -q 'batch_blocks: 0 ' /proc/a20/journal")
        if crash or case == "tuned":
            target = 500 if crash else 60
            run(vm, f"echo batch={target} > /proc/a20/journal")
            run(vm, f"grep -q 'batch_blocks: {target} ' /proc/a20/journal")
        run(vm, '(for d in /mnt/d*; do echo marker > "$d/new" || exit 1; done)')
        if crash:
            run(vm, f"echo {case} > /proc/a20/journal")
            vm.sendline("sync")
            vm.expect(r"CRASH-INJECT " + case + r" blocks=(\d+)")
            count = int(vm.match[1])
            assert count > 240
            vm.expect(pexpect.EOF)
        else:
            poweroff(vm)  # shutdown itself must drain the remaining dirty batch
    lines = log.read_text()
    assert f"head {head}, sequence" in lines
    batches = [int(x) for x in re.findall(r"commit \d+: (\d+) metadata blocks", lines)]
    if crash:
        assert not batches, batches  # all markers belong to the interrupted transaction
    else:
        if case == "auto-large":
            assert len(batches) == 1 and batches[0] > 520, batches
        elif case == "auto":
            assert len(batches) > 1
            assert max(batches) > 240, batches
        else:
            assert 60 <= max(batches) < 70, batches
        assert re.search(r"Filesystem /mnt result=0", lines)
        assert "result=-" not in lines and "PANIC" not in lines
    if case == "post-commit":
        verify_external_replay(disk, directory, entries)
    previous = case in ("post-recover-flag", "post-journal")
    check = 'test ! -e "$d/new"' if previous else 'read v < "$d/new" && test "$v" = marker'
    reboot = directory / "reboot.log"
    with guest(kernel, disk, reboot) as vm:
        run(vm, mount)
        run(vm, f'(n=0; for d in /mnt/d*; do {check} || exit 1; n=$((n+1)); '
                f'done; test "$n" -eq {entries})')
        run(vm, "umount /mnt")
        poweroff(vm)
    subprocess.run(["e2fsck", "-fn", str(disk)], check=True, stdout=subprocess.DEVNULL)
    print(case, f"verified={entries}", f"interrupted={count}" if crash else f"commits={batches}",
          "fsck=clean", "independent_replay=ok" if case == "post-commit" else "", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("--case", choices=CASES)
    parser.add_argument("--artifacts", type=Path, help="optional directory for serial logs")
    args = parser.parse_args()
    for case in (args.case,) if args.case else CASES:
        with tempfile.TemporaryDirectory(prefix="jbd2-batch-") as tmp:
            path = Path(tmp)
            try:
                exercise(args.kernel.resolve(), path, case)
            finally:
                if args.artifacts:
                    args.artifacts.mkdir(parents=True, exist_ok=True)
                    for log in path.glob("*.log"):
                        (args.artifacts / f"{case}-{log.name}").write_bytes(log.read_bytes())
