"""Recover an interrupted Linux RAID1 device replacement in A20OS, then remount in Linux."""
import argparse
from pathlib import Path
import tempfile

from btrfs_linux_guest import linux_boot
from diskfs_smoke import guest, image, run


def interrupt_replace(work, linux, initrd, modules, original, remap):
    for disk in original:
        disk.unlink(missing_ok=True)
        image(disk, 384)
    run('mkfs.btrfs', '-q', '-d', 'raid1', '-m', 'raid1', *original[:2])
    convert = 'btrfstune --convert-to-remap-tree /dev/vda' if remap else ''
    relocate = 'btrfs balance start -dusage=85 .; btrfs filesystem sync .' if remap else ''
    log = linux_boot(work, linux, initrd, modules, f"""
btrfs device scan
{convert}
mount /dev/vda /mnt
cd /mnt
btrfs subvolume create live
dd if=/dev/urandom of=live/data bs=65536 count=384
ln live/data live/alias
(cd live && sha256sum data alias > checksum)
btrfs subvolume snapshot -r live saved
echo current > live/data
btrfs filesystem sync .
{relocate}
for rate in /sys/fs/btrfs/*/devinfo/*/scrub_speed_max; do echo 1048576 > "$rate"; done
btrfs replace start -B -r 1 /dev/vdc . >/replace.log 2>&1 &
i=0
until btrfs replace status -1 . | grep -q 'done,'; do
    i=$((i+1))
    test "$i" -lt 30
    sleep 0.2
done
btrfs filesystem sync .
btrfs replace status -1 . | grep 'done,'
i=0
while :; do
    i=$((i+1))
    echo persisted | dd of="live/replayed-$i" conv=fsync
    # Read the current on-disk super, bypassing the block device page cache.
    dd if=/dev/vda of=/super bs=4096 skip=16 count=1 iflag=direct
    set -- $(od -An -tu8 -j 96 -N8 /super)
    test "$1" != 0 && break
    test "$i" -lt 4 || break
done
btrfs replace status -1 . | grep 'done,'
echo "REPLAY_FILE=replayed-$i"
echo BTRFS_TEST_DONE
echo o > /proc/sysrq-trigger
while :; do sleep 1; done
""", original)
    with original[0].open('rb') as source:
        source.seek(65536 + 96)
        dirty = int.from_bytes(source.read(8), 'little') != 0
    filename = next(line.split(b'=', 1)[1].decode() for line in log.splitlines() if line.startswith(b'REPLAY_FILE='))
    return filename, dirty


def check(work, a20, linux, initrd, modules, require_log, remap=False):
    original = [work / name for name in ('source.img', 'mirror.img', 'target.img')]
    # A Linux worker can finish a commit between reading the pointer and
    # shutting down. Check the actual disk state before testing nologreplay.
    for _ in range(3):
        replayed, dirty = interrupt_replace(work, linux, initrd, modules, original, remap)
        if dirty or not require_log:
            break
    else:
        raise RuntimeError('Linux committed the tree log before shutdown in all three attempts')
    print('Linux fsync persisted through ' + ('the tree log' if dirty else 'a full transaction'), flush=True)

    for mode in ('resume', 'missing-source', 'rejoin', 'cancel'):
        disks = [work / (mode + '-' + d.name) for d in original]
        for template, copy in zip(original, disks):
            run('cp', '--sparse=always', template, copy)
        source, mirror, target = disks
        connected = [mirror, target] if mode == 'missing-source' else disks
        with guest(a20, [(d, False) for d in connected]) as cmd:
            cmd('mkdir -p /mnt/fs')
            if mode in ('rejoin', 'cancel'):
                cmd('mount -t btrfs -o degraded,device=/dev/vdb /dev/vda /mnt/fs')
                cmd('cd /mnt/fs && a20-btrfs replace status . | grep suspended && echo kept > paused')
                if mode == 'cancel':
                    cmd('a20-btrfs replace cancel . && a20-btrfs replace status . | grep canceled')
                else:
                    cmd('cd / && umount /mnt/fs && mount -t btrfs -o device=/dev/vdb,device=/dev/vdc /dev/vda /mnt/fs')
                    cmd('cd /mnt/fs && a20-btrfs replace status . | grep finished && test "$(cat paused)" = kept')
            elif mode == 'missing-source':
                cmd('mount -t btrfs -o degraded,device=/dev/vdb /dev/vda /mnt/fs')
                cmd('cd /mnt/fs && a20-btrfs replace status . | grep finished')
            else:
                cmd('mount -t btrfs -o ro,nologreplay,device=/dev/vda,device=/dev/vdb /dev/vdc /mnt/fs')
                cmd('a20-btrfs replace status /mnt/fs | grep running')
                if dirty:
                    cmd(f'test ! -e /mnt/fs/live/{replayed}')
                else:
                    cmd(f'test "$(cat /mnt/fs/live/{replayed})" = persisted')
                cmd('umount /mnt/fs')
                cmd('mount -t btrfs -o device=/dev/vdb,device=/dev/vdc /dev/vda /mnt/fs')
                cmd('cd /mnt/fs && a20-btrfs replace status . | grep finished && grep -q "^/dev/vdc /mnt/fs " /proc/mounts')
            cmd('cd saved && sha256sum -c checksum && cd .. && test "$(cat live/data)" = current')
            cmd(f'test "$(cat live/{replayed})" = persisted')
            cmd('a20-btrfs snapshot -r live after && cd / && umount /mnt/fs')
        if mode == 'resume':
            with source.open('rb') as disk:
                for addr in (65536, 64 << 20):
                    disk.seek(addr + 64)
                    assert disk.read(8) == bytes(8)
        expected = 'canceled' if mode == 'cancel' else 'finished'
        linux_boot(work, linux, initrd, modules, f"""
btrfs device scan
btrfs check --readonly --check-data-csum /dev/vda
mount /dev/vda /mnt
cd /mnt
btrfs replace status -1 . | grep -i {expected}
(cd saved && sha256sum -c checksum)
test "$(cat after/data)" = current
test "$(cat after/{replayed})" = persisted
{'test "$(cat paused)" = kept' if mode in ('rejoin', 'cancel') else ''}
cd /
umount /mnt
""", [source if mode == 'cancel' else target, mirror])
        print(f'PASS Linux/A20OS device replacement ({mode})', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('a20_kernel', type=Path)
    parser.add_argument('linux_kernel', type=Path)
    parser.add_argument('linux_initrd', type=Path, help='ARM64 Linux initramfs containing BusyBox and btrfs-progs')
    parser.add_argument('--module', action='append', default=[], help='module path inside the initramfs, in load order')
    parser.add_argument('--require-tree-log', action='store_true', help='require Linux to leave an uncommitted fsync log')
    parser.add_argument('--remap', action='store_true', help='relocate the snapshot with remap-tree before replacement')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp), args.a20_kernel, args.linux_kernel, args.linux_initrd, args.module, args.require_tree_log,
              args.remap)
