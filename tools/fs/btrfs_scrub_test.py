"""Damage a snapshot-only RAID1 sector while mounted and verify A20OS scrub against Linux."""
import argparse
import re
from pathlib import Path
import tempfile

from btrfs_linux_guest import linux_boot
from diskfs_smoke import guest, image, run


MARKER = b'A20_SCRUB_SNAPSHOT_ONLY_35ec07e7'


def offset_of_marker(disk):
    # The guest writes the marker at a sector-aligned file offset.
    with disk.open('rb') as stream:
        while block := stream.read(1 << 20):
            pos = block.find(MARKER)
            if pos >= 0:
                return stream.tell() - len(block) + pos
    return None


def check(work, a20, linux, initrd, modules):
    disks = [work / 'disk1.img', work / 'disk2.img']
    for disk in disks:
        image(disk, 256)
    run('mkfs.btrfs', '-q', '-d', 'raid1', '-m', 'raid1', *disks)
    linux_boot(work, linux, initrd, modules, f"""
btrfs device scan
mount /dev/vda /mnt
cd /mnt
btrfs subvolume create live
dd if=/dev/urandom of=live/large bs=65536 count=54
echo -n {MARKER.decode()} | dd of=live/large bs=4096 seek=27 conv=notrunc
(cd live && sha256sum large > digest)
btrfs subvolume snapshot -r live saved
echo current > live/large
cd /
umount /mnt
""", disks)
    offsets = [offset_of_marker(disk) for disk in disks]
    assert all(pos is not None for pos in offsets)

    def read_marker(index):
        with disks[index].open('rb') as stream:
            stream.seek(offsets[index])
            return stream.read(len(MARKER))

    with guest(a20, [(disk, False) for disk in disks]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/test && cd /mnt/test')
        cmd('cd saved && sha256sum -c digest && cd ..')
        with disks[0].open('r+b', buffering=0) as disk:
            disk.seek(offsets[0])
            disk.write(b'!')
        cmd('a20-btrfs scrub start -B -r --devid 1 . > /scrub; test "$?" = 3 && grep "checksum 1 .*corrected 0" /scrub')
        assert read_marker(0) == b'!' + MARKER[1:]
        cmd('a20-btrfs scrub start -B . > /scrub && grep "devid 1 .*checksum 1 .*corrected 1" /scrub && '
            'grep "devid 2 .*uncorrectable 0" /scrub')
        assert read_marker(0) == read_marker(1) == MARKER
        cmd('a20-btrfs scrub status --devid 1 . | grep "finished .*corrected 1"')
        cmd('a20-btrfs scrub start --devid 1 . >/again 2>&1 & pid=$!; i=0; '
            'until a20-btrfs scrub status --devid 1 . | grep -q running; do '
            'i=$((i+1)); test "$i" -lt 80 || break; done; a20-btrfs scrub cancel . && '
            '! wait $pid && a20-btrfs scrub status --devid 1 . | grep canceled')
        cmd('a20-btrfs scrub resume --devid 1 . | grep "finished .*uncorrectable 0" && cd / && umount /mnt/test')
    with guest(a20, [(disk, True) for disk in disks]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro,nologreplay,device=/dev/vdb /dev/vda /mnt/test')
        cmd('cd /mnt/test && ! a20-btrfs scrub start --devid 1 . && a20-btrfs scrub start -r . && '
            'cd saved && sha256sum -c digest && cd / && umount /mnt/test')
    linux_boot(work, linux, initrd, modules, """
btrfs device scan
btrfs check --readonly --check-data-csum /dev/vda
mount /dev/vda /mnt
(cd /mnt/saved && sha256sum -c digest)
test "$(cat /mnt/live/large)" = current
btrfs scrub start -B -r /mnt
umount /mnt
""", disks)
    print('PASS Linux/A20OS RAID1 online scrub, physical repair, cancellation and resume')


def raid6_chunks(dump):
    for item in dump.decode(errors='replace').split('CHUNK_ITEM ')[1:]:
        header = re.search(r'^(\d+)\).*?length (\d+) owner \d+ stripe_len (\d+) type DATA\|RAID6',
                           item, re.S)
        if not header:
            continue
        start, length, width = map(int, header.groups())
        stripes = [(int(d), int(off)) for d, off in re.findall(r'stripe \d+ devid (\d+) offset (\d+)', item)]
        yield start, length, width, stripes


def parity_columns(dump, device, physical):
    for _, length, width, stripes in raid6_chunks(dump):
        data_count = len(stripes) - 2
        for index, (member, base) in enumerate(stripes):
            rel = physical - base
            if member != device or not 0 <= rel < length // data_count:
                continue
            rotation = rel // width % len(stripes)
            assert (index - rotation) % len(stripes) < data_count
            return [(d, off + rel) for d, off in
                    (stripes[(rotation + role) % len(stripes)] for role in (data_count, data_count + 1))]
    raise AssertionError('snapshot data was not found in a RAID6 chunk')


def check_raid6(work, a20, linux, initrd, modules):
    disks = [work / f'raid6-{i}.img' for i in range(4)]
    for disk in disks:
        image(disk, 256)
    run('mkfs.btrfs', '-q', '-d', 'raid6', '-m', 'raid1', *disks)
    dump = linux_boot(work, linux, initrd, modules, f"""
btrfs device scan
mount /dev/vda /mnt
cd /mnt
btrfs subvolume create live
dd if=/dev/urandom of=live/large bs=65536 count=54
echo -n {MARKER.decode()} | dd of=live/large bs=4096 seek=27 conv=notrunc
(cd live && sha256sum large > digest)
btrfs subvolume snapshot -r live saved
echo current > live/large
cd /
umount /mnt
btrfs inspect-internal dump-tree -t chunk /dev/vda
""", disks)
    matches = [(i, pos) for i, disk in enumerate(disks, 1) if (pos := offset_of_marker(disk)) is not None]
    assert len(matches) == 1
    data = matches[0]
    p, q = parity_columns(dump, *data)

    def damage(column):
        dev, off = column
        with disks[dev - 1].open('r+b', buffering=0) as disk:
            disk.seek(off)
            old = disk.read(1)
            disk.seek(off)
            disk.write(bytes([old[0] ^ 0x9f]))
        return old

    def check_byte(column, expected):
        dev, off = column
        with disks[dev - 1].open('rb') as disk:
            disk.seek(off)
            assert disk.read(1) == expected

    with guest(a20, [(disk, False) for disk in disks]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o device=/dev/vdb,device=/dev/vdc,device=/dev/vdd /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs scrub start -r .')
        original_data, original_q = damage(data), damage(q)
        cmd(f'a20-btrfs scrub start --devid {data[0]} . > /result && grep "checksum 1 .*corrected 1  uncorrectable 0" /result')
        check_byte(data, original_data)
        cmd(f'a20-btrfs scrub start --devid {q[0]} . > /result && grep "verify 1 .*corrected 1  uncorrectable 0" /result')
        check_byte(q, original_q)
        original_p = damage(p)
        cmd(f'a20-btrfs scrub start --devid {p[0]} . > /result && grep "verify 1 .*corrected 1  uncorrectable 0" /result')
        check_byte(p, original_p)
        cmd('cd saved && sha256sum -c digest && cd / && umount /mnt/test')
    linux_boot(work, linux, initrd, modules, """
btrfs device scan
btrfs check --readonly --check-data-csum /dev/vda
mount /dev/vda /mnt
(cd /mnt/saved && sha256sum -c digest)
btrfs scrub start -B -r /mnt
umount /mnt
""", disks)
    print('PASS Linux/A20OS RAID6 data and P/Q repair')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('a20_kernel', type=Path)
    parser.add_argument('linux_kernel', type=Path)
    parser.add_argument('linux_initrd', type=Path)
    parser.add_argument('--module', action='append', default=[], help='initramfs module path in load order')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        for test in (check, check_raid6):
            test(Path(tmp), args.a20_kernel, args.linux_kernel, args.linux_initrd, args.module)
