"""Round-trip a Btrfs extent-tree-v2 volume with multiple populated roots."""
import argparse
from pathlib import Path
import re
import tempfile

from btrfs_linux_guest import linux_boot
from btrfs_remap_test import leave_pending_log
from btrfs_stripe_tree_test import dump
from diskfs_smoke import guest, image, run


def populated_roots(disk, tree, item):
    roots = set()
    for body in dump(disk, tree).split(' ROOT_ITEM ')[1:]:
        index = int(body.split(')', 1)[0])
        if item in body:
            roots.add(index)
    return roots


def groups(disk):
    return {int(start): int(root) for start, root in re.findall(
        r'\((\d+) BLOCK_GROUP_ITEM \d+\).*?\n\s+block group used \d+ chunk_objectid (\d+)',
        dump(disk, 11))}


def check(work, args):
    disk = work / 'extent-v2.img'
    image(disk, 768)
    run('mkfs.btrfs', '-q', '-O', 'extent-tree-v2', '--num-global-roots', '3', disk)

    def linux(script):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, script, [disk])

    linux('''mount -o nodiscard /dev/vda /mnt
btrfs subvolume create /mnt/live
dd if=/dev/zero of=/mnt/fill bs=1M count=160
dd if=/dev/urandom of=/mnt/live/payload bs=65536 count=40
(cd /mnt/live && sha256sum payload > sums)
umount /mnt
''')
    before = groups(disk)
    for tree, item in [(2, ' EXTENT_ITEM '), (7, ' EXTENT_CSUM '), (10, ' FREE_SPACE_INFO ')]:
        assert populated_roots(disk, tree, item) - {0}, dump(disk, tree)
    boot = [(disk, False)]
    with guest(args.a20_kernel, boot) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro /dev/vda /mnt/test')
        cmd('(cd /mnt/test/live && sha256sum -c sums) && '
            'a20-btrfs scrub start -r /mnt/test >/scrub && grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
        cmd('umount /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs snapshot -r live saved && a20-btrfs snapshot live copied && '
            'echo A20 > copied/payload && (cd saved && sha256sum -c sums)')
        cmd('fallocate -l 201326592 grown && test "$(stat -c %s grown)" = 201326592')
        cmd('cd / && umount /mnt/test')
    after = groups(disk)
    assert any(start not in before and index != 0 for start, index in after.items()), (before, after)
    run('btrfs', 'check', '--readonly', '--check-data-csum', disk)

    name, digest = leave_pending_log(work, args, [disk])
    with guest(args.a20_kernel, boot) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro,nologreplay /dev/vda /mnt/test && '
            f'test ! -e /mnt/test/live/{name} && umount /mnt/test')
        cmd('mount -t btrfs /dev/vda /mnt/test && cd /mnt/test && '
            f'(cd live && echo "{digest}  {name}" | sha256sum -c -) && ! test -e saved/{name}')
        cmd('a20-btrfs delete copied && rm grown && (cd saved && sha256sum -c sums) && cd / && umount /mnt/test')
    linux('''btrfs check --readonly --check-data-csum /dev/vda
mount -o nodiscard /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
test ! -e /mnt/copied
test ! -e /mnt/grown
echo Linux > /mnt/live/linux-update
umount /mnt
''')
    with guest(args.a20_kernel, [(disk, True)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro /dev/vda /mnt/test && '
            'grep -qx Linux /mnt/test/live/linux-update && (cd /mnt/test/saved && sha256sum -c sums)')
    print('PASS extent-tree-v2 multi-root reads, allocation, scrub, snapshots and Linux log replay', flush=True)

    replica = work / 'replica.img'
    image(replica, 768)
    devices = [(disk, False), (replica, False)]
    with guest(args.a20_kernel, devices) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs device add /dev/vdb . && a20-btrfs balance start -dconvert=raid1,soft .')
        cmd('a20-btrfs filesystem df . | grep "^Data  RAID1 " && '
            '(cd saved && sha256sum -c sums) && cd / && umount /mnt/test')
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, '''btrfs device scan
btrfs check --readonly --check-data-csum /dev/vda
mount -o ro /dev/vda /mnt
btrfs filesystem df /mnt | grep "Data, RAID1:"
(cd /mnt/saved && sha256sum -c sums)
umount /mnt
''', [disk, replica])
    with guest(args.a20_kernel, devices) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs balance start -dconvert=single,soft . && a20-btrfs device remove 1 . && '
            '(cd saved && sha256sum -c sums) && cd / && umount /mnt/test')
    assert populated_roots(replica, 7, ' EXTENT_CSUM ') - {0}
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, '''btrfs check --readonly --check-data-csum /dev/vda
mount -o ro /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
umount /mnt
''', [replica])
    print('PASS extent-tree-v2 device add, RAID1 conversion and evacuation preserve nonzero roots', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('a20_kernel', type=Path)
    parser.add_argument('linux_kernel', type=Path)
    parser.add_argument('linux_initrd', type=Path)
    parser.add_argument('--module', action='append', default=[], help='initramfs module path in load order')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        check(Path(temp), args)
