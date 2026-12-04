"""Round-trip zoned Btrfs snapshots through Linux and A20OS."""
import argparse
import mmap
from pathlib import Path
import re
import tempfile

from btrfs_linux_guest import linux_boot
from btrfs_stripe_tree_test import dump
from diskfs_smoke import guest, image, run


ZONE = 8 << 20
SECTOR = 4096
SUPER = 64 << 10
MACHINE = ["-machine", "virt,highmem-ecam=off"]


def label(path):
    with path.open('rb') as disk:
        disk.seek(SUPER)
        page = disk.read(SECTOR)
    assert page[64:72] == b'_BHRfS_M'
    return page


def write_native_fixture(source, fixture, older, latest):
    # The source is a Linux-formatted emulated zoned volume, which has the
    # same chunk geometry but stores its superblocks at conventional offsets.
    # Populate complete zones so QEMU reports their native write pointers.
    # Both super log zones are full. The newest record precedes a torn
    # record in the second zone. The first commit must reset the older zone.
    spans = [(0, ZONE), (ZONE, ZONE)]
    with source.open('rb') as disk, fixture.open('r+b') as out:
        out.seek(ZONE - SECTOR)
        out.write(older)
        out.seek(2 * ZONE - 2 * SECTOR)
        out.write(latest)
        torn = bytearray(latest)
        torn[0] ^= 0x01
        out.write(torn)
        for start in range(2 * ZONE, source.stat().st_size, ZONE):
            disk.seek(start)
            block = disk.read(ZONE)
            if not block.strip(b'\0'):
                continue
            out.seek(start)
            out.write(block)
            spans.append((start, ZONE))
    return spans


def read_snapshot(cmd, dev):
    cmd('mkdir -p /mnt/test && mount -t btrfs -o ro ' + dev + ' /mnt/test')
    cmd('cd /mnt/test/saved && sha256sum -c digest && '
        'test "$(cat ../live/data)" = current && ! touch forbidden')
    cmd('a20-btrfs scrub start -r .. >/scrub && '
        'grep "uncorrectable 0" /scrub && cd / && umount /mnt/test')


def write_snapshot(cmd, dev, blocks):
    cmd('mount -t btrfs ' + dev + ' /mnt/test && cd /mnt/test')
    cmd('a20-btrfs create a20live && echo ours > a20live/message')
    cmd(f'dd if=/dev/urandom of=a20live/content bs=65536 count={blocks} && '
        '(cd a20live && sha256sum content > sums)')
    cmd('a20-btrfs snapshot -r a20live a20saved && echo changed > a20live/message && '
        'echo current > a20live/content')
    cmd('a20-btrfs snapshot a20saved a20work && echo editable > a20work/message && '
        '(cd a20work && sha256sum -c sums) && '
        '(cd a20saved && sha256sum -c sums && test "$(cat message)" = ours) && '
        'a20-btrfs scrub start -r . >/scrub && grep "uncorrectable 0" /scrub && '
        'cd / && umount /mnt/test')


VERIFY_WRITTEN = """(cd /mnt/a20saved && sha256sum -c sums && test "$(cat message)" = ours)
(cd /mnt/a20work && sha256sum -c sums && test "$(cat message)" = editable)
test "$(cat /mnt/a20live/message)" = changed
test "$(cat /mnt/a20live/content)" = current"""


def check(work, args, profile):
    disk = work / 'emulated.img'
    image(disk, 256)
    run('mkfs.btrfs', '-q', '--param', 'zone-size=8M', '-O', 'zoned',
        '-d', profile, '-m', 'dup', disk)
    older = label(disk)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """mount /dev/vda /mnt
cd /mnt
btrfs subvolume create live
dd if=/dev/urandom of=live/data bs=65536 count=9
(cd live && sha256sum data > digest)
btrfs subvolume snapshot -r live saved
echo current > live/data
cd /
umount /mnt
""", [disk])
    latest = label(disk)
    assert int.from_bytes(older[72:80], 'little') < int.from_bytes(latest[72:80], 'little')

    # A20OS's direct boot on a low ECAM passes the DT to the raw ARM64 Image.
    with guest(args.a20_image, [(disk, True)], MACHINE) as cmd:
        read_snapshot(cmd, '/dev/vda')

    fixture, target = work / 'fixture.img', work / 'zns.img'
    image(fixture, 256)
    image(target, 256)
    spans = write_native_fixture(disk, fixture, older, latest)
    with guest(args.a20_image, [(fixture, True)], MACHINE + nvme_device(target)) as cmd:
        populate(cmd, spans)
        read_snapshot(cmd, '/dev/vdb')
        write_snapshot(cmd, '/dev/vdb', 9)
    with target.open('rb') as media:
        first = media.read(SECTOR)
    assert first[64:72] == b'_BHRfS_M'
    assert int.from_bytes(first[72:80], 'little') > int.from_bytes(latest[72:80], 'little')

    with guest(args.a20_image, [(disk, False)], MACHINE) as cmd:
        cmd('mkdir -p /mnt/test')
        write_snapshot(cmd, '/dev/vda', 140)
    # btrfs-progs 6.17.1's experimental stripe lookup misses the extent
    # offset and selects the first copy of a DUP item. Check that layout
    # with the kernel and checked reads in both OSes.
    data_check = '--check-data-csum' if profile == 'single' else ''
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, f"""
btrfs --param zone-size=8M check --readonly {data_check} /dev/vda
mount /dev/vda /mnt
{VERIFY_WRITTEN}
(cd /mnt/saved && sha256sum -c digest)
umount /mnt
""", [disk])

    verify_native_linux(work, args, target, data_check)
    print('PASS zoned snapshot writes on conventional media and NVMe ZNS', profile, flush=True)


def nvme_device(path):
    return [
        '-device', 'nvme,id=controller,serial=zoned',
        '-drive', f'if=none,id=zns,format=raw,file={path}',
        '-device', 'nvme-ns,bus=controller,drive=zns,nsid=1,zoned=on,zoned.zone_size=8M',
    ]


def populate(cmd, spans):
    # The fresh QEMU namespace starts with empty write pointers on every boot.
    for start, length in spans:
        cmd(f'dd if=/dev/disk0 of=/dev/disk1 bs={SECTOR} '
            f'skip={start // SECTOR} seek={start // SECTOR} count={length // SECTOR} conv=notrunc')


def written_spans(source):
    spans = []
    with source.open('rb') as disk:
        for start in range(0, source.stat().st_size, ZONE):
            used = len(disk.read(ZONE).rstrip(b'\0'))
            if used:
                # Rebuild a QEMU namespace's write pointers from its backing
                # image. Tree blocks are 16 KiB and super records are 4 KiB.
                align = SECTOR if start < 2 * ZONE else 16384
                spans.append((start, (used + align - 1) // align * align))
    return spans


def verify_native_linux(work, args, source, data_check="--check-data-csum", verify=VERIFY_WRITTEN):
    target = work / 'linux-verifier.img'
    image(target, 256)
    populate_linux = [
        f'dd if=/dev/vda of=/dev/nvme0n1 bs={SECTOR} skip={start // SECTOR} '
        f'seek={start // SECTOR} count={length // SECTOR} conv=notrunc'
        for start, length in written_spans(source)
    ]
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, '\n'.join(populate_linux) + f"""
btrfs check --readonly {data_check} /dev/nvme0n1
mount -o ro /dev/nvme0n1 /mnt
(cd /mnt && {verify})
umount /mnt
""", [source], nvme_device(target))


def check_data_zone_reuse(cmd, disk):
    offsets = []
    for marker in (b'a20-reuse-original-bytes', b'a20-reuse-replaced-bytes'):
        cmd('mount -t btrfs /dev/vdb /mnt/test && '
            'dd if=/dev/zero of=/payload bs=65536 count=1 && '
            f'printf %s {marker.decode()} | dd of=/payload bs=4096 seek=1 conv=notrunc && '
            'dd if=/payload of=/mnt/test/scratch bs=65536 count=1 && '
            'cmp /payload /mnt/test/scratch && umount /mnt/test')
        with disk.open('rb') as image_file:
            with mmap.mmap(image_file.fileno(), 0, access=mmap.ACCESS_READ) as media:
                offsets.append(media.find(marker))
        cmd('mount -t btrfs /dev/vdb /mnt/test && '
            'rm /mnt/test/scratch && umount /mnt/test')
    assert offsets[0] >= 0 and offsets[0] == offsets[1], offsets
    print('PASS reset and reuse of an empty data zone', flush=True)


def check_native_linux(work, args):
    source, target = work / 'linux-zns.img', work / 'a20-zns.img'
    image(source, 256)
    image(target, 256)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """
test "$(cat /sys/block/nvme0n1/queue/zoned)" = host-managed
mkfs.btrfs -f -q -d single -m dup /dev/nvme0n1
mount /dev/nvme0n1 /mnt
btrfs subvolume create /mnt/live
echo before >/mnt/live/message
btrfs subvolume snapshot -r /mnt/live /mnt/saved
echo after >/mnt/live/message
btrfs filesystem sync /mnt
umount /mnt
""", [], nvme_device(source))
    spans = written_spans(source)
    with guest(args.a20_image, [(source, True)], MACHINE + nvme_device(target)) as cmd:
        populate(cmd, spans)
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro /dev/vdb /mnt/test && '
            'test "$(cat /mnt/test/saved/message)" = before && '
            'test "$(cat /mnt/test/live/message)" = after && umount /mnt/test')
    print('PASS snapshot created by Linux on a host-managed ZNS namespace', flush=True)

    # Fail the next primary-super write after all COW data and trees are
    # durable. On the next boot the old roots and both snapshots must survive.
    config = work / 'blkdebug.conf'
    next_sector = spans[0][1] // 512
    config.write_text(f'[inject-error]\nevent = "write_aio"\nerrno = "5"\n'
                      f'sector = "{next_sector}"\nonce = "on"\n')
    failed = work / 'failed.img'
    image(failed, 256)
    debug = nvme_device(f'blkdebug:{config}:{failed}')
    with guest(args.a20_image, [(source, True)], MACHINE + debug) as cmd:
        populate(cmd, spans)
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vdb /mnt/test && cd /mnt/test')
        cmd('! a20-btrfs create unpublished && ! a20-btrfs create unavailable')

    recovered = work / 'recovered.img'
    image(recovered, 256)
    with guest(args.a20_image, [(failed, True)], MACHINE + nvme_device(recovered)) as cmd:
        populate(cmd, written_spans(failed))
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro /dev/vdb /mnt/test && '
            'test ! -e /mnt/test/unpublished && test ! -e /mnt/test/unavailable && '
            'test "$(cat /mnt/test/saved/message)" = before && umount /mnt/test')
        check_data_zone_reuse(cmd, recovered)
        write_snapshot(cmd, '/dev/vdb', 9)
    verify_native_linux(work, args, recovered)
    print('PASS restart after a failed zoned superblock publication', flush=True)


def find_bytes(image_file, marker):
    with image_file.open('rb') as disk:
        with mmap.mmap(disk.fileno(), 0, access=mmap.ACCESS_READ) as media:
            return media.find(marker)


def check_partial_reclaim(work, args, profile):
    disk, fixture, target = (work / x for x in ('source.img', 'fixture.img', 'reclaimed.img'))
    for member in (disk, fixture, target):
        image(member, 256)
    run('mkfs.btrfs', '-q', '--param', 'zone-size=8M', '-O', 'zoned',
        '-d', profile, '-m', 'dup', disk)
    older = label(disk)
    marker = b'A20-partially-used-zone-live-extent-marker'
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, f'''mount -o nodiscard /dev/vda /mnt
btrfs subvolume create /mnt/live
dd if=/dev/zero of=/mnt/fill bs=65536 count=72 conv=fsync
mkdir -p /tmp
{{ printf %s {marker.decode()}; dd if=/dev/urandom bs=65536 count=4; }} >/tmp/payload
dd if=/tmp/payload of=/mnt/live/data bs=65536 conv=fsync
(cd /mnt/live && sha256sum data > digest)
btrfs subvolume snapshot -r /mnt/live /mnt/saved
echo current >/mnt/live/data
rm /mnt/fill
umount /mnt
''', [disk])
    old = find_bytes(disk, marker)
    assert old >= 0 and old % ZONE >= 4 << 20, old
    zone = old // ZONE * ZONE
    layout = dump(disk, 'chunk')
    items = layout.split('CHUNK_ITEM ')[1:]
    victim = next(int(item.split(')', 1)[0]) for item in items
                  if re.search(rf'devid 1 offset {zone}\b', item))
    metadata = next(int(item.split(')', 1)[0]) for item in items if 'type METADATA' in item)
    system = next(int(item.split(')', 1)[0]) for item in items if 'type SYSTEM' in item)
    balance = f'a20-btrfs balance start -dvrange={victim}..{victim + ZONE} .'
    verify = '(cd saved && sha256sum -c digest) && test "$(cat live/data)" = current'
    latest = label(disk)
    spans = write_native_fixture(disk, fixture, older, latest)
    if profile == 'single':
        failed, recovered, config, fault_fixture = (work / x for x in
            ('failed.img', 'recovered.img', 'reclaim.conf', 'fault-fixture.img'))
        image(failed, 256)
        image(recovered, 256)
        run('cp', '--sparse=always', fixture, fault_fixture)
        with fault_fixture.open('r+b') as media:
            media.write(latest)
        # The first super record persists the balance request. Fail the next
        # record after the moved data and revised references have been written.
        config.write_text(f'[inject-error]\nevent = "write_aio"\nerrno = "5"\n'
                          f'sector = "{2 * SECTOR // 512}"\nonce = "on"\n')
        with guest(args.a20_image, [(fault_fixture, True)], MACHINE + nvme_device(f'blkdebug:{config}:{failed}')) as cmd:
            populate(cmd, [(0, SECTOR), *spans[2:]])
            cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vdb /mnt/test && cd /mnt/test')
            cmd('! ' + balance)
        with failed.open('rb') as media:
            media.seek(old)
            assert media.read(len(marker)) == marker
        with guest(args.a20_image, [(failed, True)], MACHINE + nvme_device(recovered)) as cmd:
            populate(cmd, written_spans(failed))
            cmd('mkdir -p /mnt/test && mount -t btrfs -o ro,skip_balance /dev/vdb /mnt/test && cd /mnt/test')
            cmd(verify + ' && a20-btrfs balance status . | grep paused && cd / && umount /mnt/test')
        print('PASS unpublished ZNS data relocation preserves the old snapshot and paused request', flush=True)
    with guest(args.a20_image, [(fixture, True)], MACHINE + nvme_device(target)) as cmd:
        populate(cmd, spans)
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vdb /mnt/test && cd /mnt/test && ' + verify)
        cmd(balance + ' | grep "1 of 1 selected"')
        cmd(verify + ' && a20-btrfs scrub start -r . >/scrub && grep "uncorrectable 0" /scrub && '
            'cd / && umount /mnt/test')
        # QEMU requires an NVMe write at the device write pointer. The raw
        # append to the now unallocated zone proves it was reset after commit.
        cmd(f'dd if=/dev/zero of=/dev/disk1 bs={SECTOR} seek={zone // SECTOR} count=1 conv=notrunc')
        cmd('mount -t btrfs /dev/vdb /mnt/test && cd /mnt/test')
        cmd(f'a20-btrfs balance start -mvrange={metadata}..{metadata + ZONE} '
            f'-svrange={system}..{system + ZONE} . | grep "2 of 2 selected"')
        cmd(verify + ' && cd / && umount /mnt/test')
    with target.open('rb') as disk_bytes:
        with mmap.mmap(disk_bytes.fileno(), 0, access=mmap.ACCESS_READ) as media:
            slots = [media.find(marker, start, start + ZONE)
                     for start in range(0, target.stat().st_size, ZONE) if start != zone]
    assert any(pos >= 0 and pos % ZONE < 1 << 20 for pos in slots), slots
    verify_native_linux(work, args, target, '--check-data-csum' if profile == 'single' else '', verify)
    print('PASS compacted live ZNS data, metadata and system groups with snapshots', profile, flush=True)
    if profile == 'single':
        with guest(args.a20_image, [(disk, False)], MACHINE) as cmd:
            cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
            cmd(balance + ' | grep "1 of 1 selected"')
            cmd(verify + ' && cd / && umount /mnt/test')
        linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, f'''
btrfs --param zone-size=8M check --readonly --check-data-csum /dev/vda
mount -o ro /dev/vda /mnt
(cd /mnt && {verify})
umount /mnt
''', [disk])
        print('PASS compacted an emulated zoned data group and verified it in Linux', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('a20_image', type=Path, help='raw ARM64 BusyBox kernel with embedded NVMe')
    parser.add_argument('linux_kernel', type=Path)
    parser.add_argument('linux_initrd', type=Path)
    parser.add_argument('--module', action='append', default=[], help='initramfs module path in load order')
    parser.add_argument('--reclaim', action='store_true', help='also test partial data zone relocation')
    args = parser.parse_args()
    for profile in ('single', 'dup'):
        with tempfile.TemporaryDirectory() as tmp:
            check(Path(tmp), args, profile)
    with tempfile.TemporaryDirectory() as tmp:
        check_native_linux(Path(tmp), args)
    if args.reclaim:
        for profile in ('single', 'dup'):
            with tempfile.TemporaryDirectory() as tmp:
                check_partial_reclaim(Path(tmp), args, profile)
