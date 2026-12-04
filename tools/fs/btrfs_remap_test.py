"""Round-trip Linux-relocated Btrfs snapshots through A20OS."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import tempfile

from btrfs_linux_guest import linux_boot
from btrfs_scrub_test import raid6_chunks
from btrfs_stripe_tree_test import crc32c, displace, dump
from diskfs_smoke import guest, image, run


PAYLOAD = 40 * 65536
NODE = 16384
VERIFY = 'test "$(cat /mnt/test/live/payload)" = changed && (cd /mnt/test/saved && sha256sum -c sums)'


def chunks(disk, data_only=False):
    layout = []
    for item in dump(disk, 'chunk').split('CHUNK_ITEM ')[1:]:
        if data_only and not re.search(r'\btype DATA(?:\||\s)', item):
            continue
        logical, length = map(int, re.search(r'^(\d+)\).*?length (\d+)', item, re.S).groups())
        offsets = [int(n) for n in re.findall(r'stripe \d+ devid 1 offset (\d+)', item)]
        layout.append((logical, logical + length, offsets))
    return layout


def locations(layout, logical):
    start, _, offsets = next(c for c in layout if c[0] <= logical < c[1])
    return [physical + logical - start for physical in offsets]


def hash_image(path):
    with path.open('rb') as media:
        return hashlib.file_digest(media, 'sha256').digest()


def remap_rows(tree):
    return [tuple(map(int, row)) for row in re.findall(
        r'\((\d+) REMAP (\d+)\).*\n\s+address (\d+)', tree)]


def damage_byte(disk, offset):
    with disk.open('r+b', buffering=0) as media:
        media.seek(offset)
        old = media.read(1)
        media.seek(offset)
        media.write(bytes([old[0] ^ 0x80]))
    return old


def read_byte(disk, offset):
    with disk.open('rb') as media:
        media.seek(offset)
        return media.read(1)


def relocate_snapshot(blocks, filters='-dusage=50 -musage=50'):
    return f"""mount -o nodiscard /dev/vda /mnt
btrfs subvolume create /mnt/live
dd if=/dev/urandom of=/mnt/live/payload bs=65536 count={blocks}
(cd /mnt/live && sha256sum payload > sums)
btrfs subvolume snapshot -r /mnt/live /mnt/saved
echo changed > /mnt/live/payload
btrfs filesystem sync /mnt
btrfs balance start {filters} /mnt
(cd /mnt/saved && sha256sum -c sums)
umount /mnt
"""


def damaged_mapping(disk, layout, tree, data_source):
    leaf = int(re.search(r'leaf (\d+) items', tree)[1])
    offsets = locations(layout, leaf)
    assert offsets
    with disk.open('r+b') as media:
        media.seek(offsets[0])
        original = media.read(NODE)
        assert original[100] == 0 and struct.unpack_from('<Q', original, 48)[0] == leaf
        invalid = bytearray(original)
        count = struct.unpack_from('<I', original, 96)[0]
        for i in range(count):
            logical, kind, _, item, size = struct.unpack_from('<QBQII', original, 101 + i * 25)
            if logical == data_source and kind == 235:
                assert size == 8
                # Source and destination each remain in bounds, but the
                # forward record no longer agrees with its back reference.
                target = struct.unpack_from('<Q', original, 101 + item)[0]
                struct.pack_into('<Q', invalid, 101 + item, target + 4096)
                break
        else:
            raise AssertionError('missing forward record for the payload')
        struct.pack_into('<I', invalid, 0, crc32c(invalid[32:]))
        for off in offsets:
            media.seek(off)
            media.write(invalid)
    return offsets, original


def leave_pending_log(work, args, disks, options='commit=300'):
    for attempt in range(3):
        name = f'pending-{attempt}'
        log = linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, f"""
btrfs device scan
mount -o {options} /dev/vda /mnt
dd if=/dev/urandom of=/mnt/live/{name} bs=4096 count=16 conv=fsync
sha256sum /mnt/live/{name}
echo BTRFS_TEST_DONE
poweroff -n -f
""", disks)
        with disks[0].open('rb') as media:
            media.seek(65536 + 96)
            if int.from_bytes(media.read(8), 'little'):
                digest = next(line.split()[0].decode() for line in log.splitlines()
                              if line.endswith(f'  /mnt/live/{name}'.encode()))
                return name, digest
    raise RuntimeError('Linux committed the fsync updates without leaving a tree log')


def check_pending_log(work, args, disk):
    name, digest = leave_pending_log(work, args, [disk])
    before = hash_image(disk)
    with guest(args.a20_kernel, [(disk, False)]) as cmd:
        cmd('mkdir -p /mnt/test')
        cmd('mount -t btrfs -o ro,nologreplay /dev/vda /mnt/test && '
            f'test ! -e /mnt/test/live/{name} && ' + VERIFY + ' && umount /mnt/test')
    assert hash_image(disk) == before
    with guest(args.a20_kernel, [(disk, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro /dev/vda /mnt/test && ' + VERIFY)
        cmd(f'(cd /mnt/test/live && echo "{digest}  {name}" | sha256sum -c -) && umount /mnt/test')
    with disk.open('rb') as media:
        media.seek(65536 + 96)
        assert int.from_bytes(media.read(8), 'little') == 0
    run('btrfs', 'check', '--readonly', '--check-data-csum', disk)
    print('PASS skip and replay a pending Linux log on a remap-tree volume', flush=True)


def check_writes(work, args, disk, source, profile):
    new = work / 'written.img'
    run('cp', '--sparse=always', disk, new)
    old_data = chunks(new, data_only=True)
    growth = sum(end - start for start, end, offsets in old_data if offsets) + (1 << 20)
    with guest(args.a20_kernel, [(new, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs snapshot saved work && (cd work && sha256sum -c sums)')
        cmd('echo ours > work/payload && (cd saved && sha256sum -c sums)')
        cmd('a20-btrfs create from-a20 && dd if=/dev/urandom of=from-a20/file bs=65536 count=48 && '
            '(cd from-a20 && sha256sum file > sums)')
        cmd('a20-btrfs snapshot -r from-a20 a20snap && echo replaced > from-a20/file && '
            '(cd saved && sha256sum -c sums)')
        cmd(f'fallocate -l {growth} growth && test "$(stat -c %s growth)" = {growth}')
        cmd('cd / && umount /mnt/test')
    assert len(chunks(new, data_only=True)) > len(old_data)
    assert f'({source} REMAP {PAYLOAD})' in dump(new, 13)
    run('btrfs', 'check', '--readonly', '--check-data-csum', new)
    if profile == 'single':
        config = work / 'blkdebug.conf'
        config.write_text('[inject-error]\nevent = "write_aio"\nerrno = "5"\n'
                          'sector = "128"\nonce = "on"\n')
        with guest(args.a20_kernel, [(f'blkdebug:{config}:{new}', False)]) as cmd:
            cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
            cmd('! a20-btrfs delete saved && ! a20-btrfs create unavailable')
        assert f'({source} REMAP {PAYLOAD})' in dump(new, 13)
        run('btrfs', 'check', '--readonly', '--check-data-csum', new)
    with guest(args.a20_kernel, [(new, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('(cd saved && sha256sum -c sums) && a20-btrfs delete saved && '
            '(cd a20snap && sha256sum -c sums) && rm -f growth && '
            'echo cleanup > marker && cd / && umount /mnt/test')
    assert f'({source} REMAP {PAYLOAD})' not in dump(new, 13)
    assert not any(start <= source < end for start, end, _ in chunks(new))
    run('btrfs', 'check', '--readonly', '--check-data-csum', new)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """
mount /dev/vda /mnt
(cd /mnt/a20snap && sha256sum -c sums)
test "$(cat /mnt/work/payload)" = ours
test "$(cat /mnt/from-a20/file)" = replaced
test ! -e /mnt/saved
test ! -e /mnt/unavailable
btrfs subvolume snapshot /mnt/a20snap /mnt/linux-copy
(cd /mnt/linux-copy && sha256sum -c sums)
umount /mnt
""", [new])
    run('btrfs', 'check', '--readonly', '--check-data-csum', new)
    print('PASS remap-tree writes, snapshot reference release and Linux remount', profile, flush=True)


def check_scrub(args, disk, rows, tree, layout, data, profile):
    root = int(re.search(r'leaf (\d+) items', tree)[1])
    metadata = next(dst for _, length, dst in rows if length != PAYLOAD)
    copies = [locations(layout, at) for at in (data, metadata, root)]
    offsets = [locations[0] for locations in copies]
    can_repair = [len(locations) > 1 for locations in copies]
    repairs = sum(can_repair)
    uncorrectable = len(offsets) - repairs
    with guest(args.a20_kernel, [(disk, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('(cd saved && sha256sum -c sums) && a20-btrfs scrub start -r . >/scrub && '
            'grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
        originals = [damage_byte(disk, offset) for offset in offsets]
        cmd('a20-btrfs scrub start -r . >/scrub; test "$?" = 3 && '
            'grep "checksum 3 .*corrected 0" /scrub')
        assert all(read_byte(disk, at) != value for at, value in zip(offsets, originals))
        cmd('a20-btrfs scrub start . >/scrub; status=$?; cat /scrub && '
            f'test "$status" = {3 if uncorrectable else 0} && '
            f'grep "checksum 3 .*corrected {repairs}  uncorrectable {uncorrectable}" /scrub')
        assert [read_byte(disk, at) == old for at, old in zip(offsets, originals)] == can_repair
        cmd('cd / && umount /mnt/test')
    with disk.open('r+b') as media:
        for offset, old, repaired in zip(offsets, originals, can_repair):
            if not repaired:
                media.seek(offset)
                media.write(old)
    print('PASS remap-tree scrub of relocated data, metadata and remap nodes', profile, flush=True)


def check_online_replace(work, args, image_path):
    source = work / 'source-online.img'
    target = work / 'target-online.img'
    run('cp', '--sparse=always', image_path, source)
    image(target, source.stat().st_size >> 20)
    with guest(args.a20_kernel, [(source, False), (target, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs replace start -r 1 /dev/vdb . && a20-btrfs replace status . | grep finished')
        cmd('(cd saved && sha256sum -c sums) && cd / && umount /mnt/test')
    with source.open('rb') as media:
        media.seek(65536 + 64)
        assert media.read(8) == bytes(8)
    run('btrfs', 'check', '--readonly', '--check-data-csum', target)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """
mount /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
btrfs replace status -1 /mnt | grep finished
umount /mnt
""", [target])
    print('PASS online SINGLE replacement of relocated data and metadata', flush=True)


def check(work, args, profile):
    disk = work / 'source.img'
    # Linux allocates new chunks before dropping the old ones. Balancing
    # needs space for two data copies as well as DUP system and metadata.
    image(disk, 1024 if profile == 'dup' else 384)
    run('mkfs.btrfs', '-q', '-d', profile, '-m', 'dup', '-n', str(NODE), disk)
    run('btrfstune', '--convert-to-remap-tree', disk)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
               relocate_snapshot(PAYLOAD // 65536), [disk])
    run('btrfs', 'check', '--readonly', '--check-data-csum', disk)
    tree = dump(disk, 13)
    rows = remap_rows(tree)
    source, target = next((src, dst) for src, length, dst in rows if length == PAYLOAD)
    layout = chunks(disk)
    assert not locations(layout, source), 'Linux retained the old physical stripes'
    destination = locations(layout, target)
    assert len(destination) == (2 if profile == 'dup' else 1)
    before = hash_image(disk)
    with guest(args.a20_kernel, [(disk, False)]) as cmd:
        cmd('mkdir -p /mnt/test')
        cmd('mount -t btrfs -o ro /dev/vda /mnt/test && ' + VERIFY +
            ' && a20-btrfs scrub start -r /mnt/test >/scrub && umount /mnt/test')
        cmd('mount -t btrfs -o ro,subvol=/saved /dev/vda /mnt/test && '
            '(cd /mnt/test && sha256sum -c sums) && umount /mnt/test')
    assert hash_image(disk) == before
    check_scrub(args, disk, rows, tree, layout, target, profile)
    assert hash_image(disk) == before
    check_writes(work, args, disk, source, profile)
    if profile == 'single':
        check_online_replace(work, args, disk)

    offsets, original = damaged_mapping(disk, layout, tree, source)
    with guest(args.a20_kernel, [(disk, True)]) as cmd:
        cmd('mkdir -p /mnt/test && ! mount -t btrfs -o ro /dev/vda /mnt/test')
    with disk.open('r+b') as media:
        for off in offsets:
            media.seek(off)
            media.write(original)
    assert hash_image(disk) == before

    original_bytes = []
    for copies in range(1, len(destination) + 1):
        original_bytes.append(damage_byte(disk, destination[copies - 1]))
        with guest(args.a20_kernel, [(disk, True)]) as cmd:
            cmd('mkdir -p /mnt/test && mount -t btrfs -o ro,subvol=/saved /dev/vda /mnt/test')
            if copies < len(destination):
                cmd('cd /mnt/test && sha256sum -c sums')
            else:
                cmd('cd /mnt/test && ! dd if=payload of=/dev/null bs=4096 count=1')
    print('PASS remap-tree snapshots, damaged mappings and replica checks', profile, flush=True)
    if profile == 'single':
        with disk.open('r+b') as media:
            for off, byte in zip(destination, original_bytes):
                media.seek(off)
                media.write(byte)
        check_pending_log(work, args, disk)


def mirror_offset(dump, logical, devid):
    for item in dump.split('CHUNK_ITEM ')[1:]:
        start, length = map(int, re.search(r'^(\d+)\).*?length (\d+)', item, re.S).groups())
        if start <= logical < start + length:
            offset = re.search(rf'stripe \d+ devid {devid} offset (\d+)', item)
            return int(offset[1]) + logical - start
    raise AssertionError(f'missing chunk for {logical}')


def check_raid1(work, args):
    disks = [work / 'first.img', work / 'second.img']
    for disk in disks:
        image(disk, 768)
    run('mkfs.btrfs', '-q', '-d', 'raid1', '-m', 'raid1', *disks)

    def linux(script, members=disks):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
                          'btrfs device scan\n' + script, members)

    log = linux('btrfstune --convert-to-remap-tree /dev/vda\n' + relocate_snapshot(36, '-dusage=70')
                + 'btrfs inspect-internal dump-tree -t 13 /dev/vda\n'
                  'btrfs inspect-internal dump-tree -t chunk /dev/vda\n')
    layout = log.decode().replace('\r', '')
    _, _, data = next(row for row in remap_rows(layout) if row[1] == 36 * 65536)
    node = int(re.search(r'leaf (\d+) items .*owner REMAP_TREE', layout)[1])
    with guest(args.a20_kernel, [(disks[0], False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o degraded /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs snapshot saved work && dd if=/dev/urandom of=work/extra bs=65536 count=12 && '
            '(cd work && sha256sum extra > more)')
        cmd('a20-btrfs snapshot -r work keep && echo changed > work/extra && cd / && umount /mnt/test')
    name, digest = leave_pending_log(work, args, [disks[0]], 'degraded,commit=300')
    logged = f'(cd live && echo "{digest}  {name}" | sha256sum -c -)'
    offsets = [mirror_offset(layout, at, 2) for at in (data, node)]
    original = [damage_byte(disks[1], offset) for offset in offsets]
    with guest(args.a20_kernel, [(disk, False) for disk in disks]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/test && cd /mnt/test')
        cmd(logged + ' && (cd keep && sha256sum -c sums && sha256sum -c more) && '
            'a20-btrfs scrub start -r . >/scrub && '
            'grep "checksum 0  verify 0 .*uncorrectable 0" /scrub && cd / && umount /mnt/test')
    assert [read_byte(disks[1], offset) for offset in offsets] == original
    target = work / 'target.img'
    image(target, 768)
    with guest(args.a20_kernel, [(disks[1], False), (target, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o degraded /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs replace start -r 1 /dev/vdb . && a20-btrfs replace status . | grep finished && '
            '(cd keep && sha256sum -c sums && sha256sum -c more) && cd / && umount /mnt/test')
    linux(f"""btrfs check --readonly --check-data-csum /dev/vda
mount /dev/vdb /mnt
(cd /mnt/keep && sha256sum -c sums && sha256sum -c more)
test "$(cat /mnt/work/extra)" = changed
(cd /mnt && {logged})
btrfs replace status -1 /mnt | grep finished
umount /mnt
""", [target, disks[1]])
    print('PASS remap-tree RAID1 degraded writes, stale replica resync and missing-source replacement', flush=True)


def check_raid6(work, args):
    disks = [work / f'raid6-{i}.img' for i in range(4)]
    for disk in disks:
        image(disk, 512)
    run('mkfs.btrfs', '-q', '-d', 'raid6', '-m', 'raid1', *disks)

    def linux(script, members=disks):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
                          'btrfs device scan\n' + script, members)

    blocks = 36
    log = linux('btrfstune --convert-to-remap-tree /dev/vda\n' + relocate_snapshot(blocks, '-dusage=70')
                + 'btrfs inspect-internal dump-tree -t 13 /dev/vda\n'
                  'btrfs inspect-internal dump-tree -t chunk /dev/vda\n')
    _, _, target = next(row for row in remap_rows(log.decode().replace('\r', ''))
                        if row[1] == blocks * 65536)
    for start, length, width, stripes in raid6_chunks(log):
        if start <= target < start + length:
            groups = len(stripes) - 2
            stripe, within = divmod(target - start, width)
            row, role = divmod(stripe, groups)
            data, p, q = [(dev, off + row * width + within) for dev, off in
                          (stripes[(row + lane) % len(stripes)] for lane in (role, groups, groups + 1))]
            break
    else:
        raise AssertionError('the relocated payload is not in a RAID6 chunk')

    with guest(args.a20_kernel, [(disk, False) for disk in disks]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o device=/dev/vdb,device=/dev/vdc,device=/dev/vdd '
            '/dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs scrub start -r . >/scrub && grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
        old_data = damage_byte(disks[data[0] - 1], data[1])
        old_q = damage_byte(disks[q[0] - 1], q[1])
        cmd(f'a20-btrfs scrub start --devid {data[0]} . >/scrub && '
            'grep "checksum 1 .*corrected 1  uncorrectable 0" /scrub')
        assert read_byte(disks[data[0] - 1], data[1]) == old_data
        cmd(f'a20-btrfs scrub start --devid {q[0]} . >/scrub && '
            'grep "verify 1 .*corrected 1  uncorrectable 0" /scrub')
        assert read_byte(disks[q[0] - 1], q[1]) == old_q
        old_p = damage_byte(disks[p[0] - 1], p[1])
        cmd(f'a20-btrfs scrub start --devid {p[0]} . >/scrub && '
            'grep "verify 1 .*corrected 1  uncorrectable 0" /scrub')
        assert read_byte(disks[p[0] - 1], p[1]) == old_p
        cmd('(cd saved && sha256sum -c sums) && cd / && umount /mnt/test')
    linux("""btrfs check --readonly --check-data-csum /dev/vda
mount -o ro /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
umount /mnt
""")
    print('PASS remap-tree RAID6 data and P/Q repair', flush=True)

    target_disk = work / 'target.img'
    image(target_disk, 512)
    members = [disk for i, disk in enumerate(disks, 1) if i != data[0]]
    with guest(args.a20_kernel, [(disk, False) for disk in members + [target_disk]]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o degraded,device=/dev/vdb,device=/dev/vdc '
            '/dev/vda /mnt/test && cd /mnt/test')
        cmd(f'a20-btrfs replace start -r {data[0]} /dev/vdd . && a20-btrfs replace status . | grep finished')
        cmd('(cd saved && sha256sum -c sums) && a20-btrfs scrub start -r . >/scrub && '
            '! grep -qE "checksum [1-9]|verify [1-9]|uncorrectable [1-9]" /scrub && cd / && umount /mnt/test')
    linux("""btrfs check --readonly --check-data-csum /dev/vda
mount /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
btrfs replace status -1 /mnt | grep finished
umount /mnt
""", members + [target_disk])
    print('PASS remap-tree RAID6 missing-source replacement', flush=True)
    if args.maintenance:
        members.append(target_disk)
        with guest(args.a20_kernel, [(disk, False) for disk in members]) as cmd:
            cmd('mkdir -p /mnt/test && mount -t btrfs -o device=/dev/vdb,device=/dev/vdc,device=/dev/vdd '
                '/dev/vda /mnt/test && cd /mnt/test')
            cmd(f'a20-btrfs device remove {data[0]} . && (cd saved && sha256sum -c sums) && '
                'a20-btrfs scrub start -r . >/scrub && '
                '! grep -qE "checksum [1-9]|verify [1-9]|uncorrectable [1-9]" /scrub && cd / && umount /mnt/test')
        log = linux('''btrfs check --readonly --check-data-csum /dev/vda
mount -o ro /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
umount /mnt
btrfs inspect-internal dump-tree -t chunk /dev/vda
''', members[:-1])
        assert any(start <= target < start + length and len(stripes) == 3
                   for start, length, _, stripes in raid6_chunks(log)), log
        print('PASS remap-tree RAID6 evacuation rebuilds P/Q across three surviving members', flush=True)


def check_interrupted_balance(work, args):
    source = work / 'prepared.img'
    image(source, 768)
    run('mkfs.btrfs', '-q', '-d', 'single', '-m', 'dup', source)
    run('btrfstune', '--convert-to-remap-tree', source)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """
mount /dev/vda /mnt
btrfs subvolume create /mnt/live
i=0
while test $i -lt 32; do
    dd if=/dev/urandom of=/mnt/live/file-$i bs=65536 count=32 conv=fsync
    i=$((i+1))
done
i=1
while test $i -lt 32; do
    rm /mnt/live/file-$i
    i=$((i+2))
done
(cd /mnt/live && sha256sum file-* > sums)
btrfs subvolume snapshot -r /mnt/live /mnt/keep
btrfs filesystem sync /mnt
umount /mnt
""", [source])
    disk = work / 'interrupted.img'
    for delay in (2, 5, 8):
        run('cp', '--sparse=always', source, disk)
        linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, f"""
mount -o nodiscard,commit=1 /dev/vda /mnt
btrfs balance start -dusage=90,limit=1 /mnt &
sleep {delay}
btrfs filesystem sync /mnt
echo BTRFS_TEST_DONE
poweroff -n -f
""", [disk], ['-set', 'drive.d0.bps=4194304'])
        tree = dump(disk, 13)
        identity = re.search(r'\((\d+) IDENTITY_REMAP \d+\)', tree)
        moved = remap_rows(tree)
        if identity and moved:
            break
    else:
        raise RuntimeError('Linux did not leave both moved and identity ranges in the committed remap tree')

    source_addr, _, target = moved[0]
    layout = chunks(disk)
    obsolete, current, unchanged = [locations(layout, addr)[0]
                                    for addr in (source_addr, target, int(identity[1]))]
    with guest(args.a20_kernel, [(disk, True)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro,nologreplay /dev/vda /mnt/test && cd /mnt/test')
        cmd('(cd keep && sha256sum -c sums) && a20-btrfs scrub start -r . >/scrub && '
            'grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
        damage_byte(disk, obsolete)
        cmd('a20-btrfs scrub start -r . >/scrub && grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
        damaged = [damage_byte(disk, offset) for offset in (current, unchanged)]
        cmd('a20-btrfs scrub start -r . >/scrub; test "$?" = 3 && '
            'grep "checksum 2 .*corrected 0  uncorrectable 2" /scrub')
        cmd('cd / && umount /mnt/test')
    print('PASS scrub of a partially remapped volume with paused Linux balance', flush=True)
    with disk.open('r+b') as media:
        for offset, old in zip((current, unchanged), damaged):
            media.seek(offset)
            media.write(old)
    if args.maintenance:
        resumed = work / 'resumed.img'
        run('cp', '--sparse=always', disk, resumed)
        identity_addr = int(identity[1])
        start, end, _ = next(chunk for chunk in layout if chunk[0] <= identity_addr < chunk[1])
        with guest(args.a20_kernel, [(resumed, False)]) as cmd:
            cmd('mkdir -p /mnt/test && mount -t btrfs -o skip_balance /dev/vda /mnt/test && cd /mnt/test')
            cmd('a20-btrfs balance resume .')
            cmd('a20-btrfs balance status . | grep -q "No balance"')
            cmd(f'a20-btrfs balance start -dvrange={start}..{end} . | grep "1 of 1 selected"')
            cmd('(cd keep && sha256sum -c sums) && a20-btrfs scrub start -r . >/scrub && '
                'grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
            cmd('cd / && umount /mnt/test')
        assert locations(chunks(resumed), identity_addr) != [unchanged]
        run('btrfs', 'check', '--readonly', '--check-data-csum', resumed)
        linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """
mount -o ro /dev/vda /mnt
(cd /mnt/keep && sha256sum -c sums)
umount /mnt
""", [resumed])
        print('PASS A20OS resumes a partially committed Linux remap-tree balance', flush=True)
    replacement = work / 'target.img'
    image(replacement, 768)
    with guest(args.a20_kernel, [(disk, False), (replacement, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o skip_balance /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs balance cancel . && a20-btrfs replace start -r 1 /dev/vdb . && '
            'a20-btrfs replace status . | grep finished && cd / && umount /mnt/test')
    assert read_byte(replacement, obsolete) == bytes(1)
    run('btrfs', 'check', '--readonly', '--check-data-csum', replacement)
    linux_boot(work, args.linux_kernel, args.linux_initrd, args.module, """
mount -o ro /dev/vda /mnt
(cd /mnt/keep && sha256sum -c sums)
umount /mnt
""", [replacement])
    print('PASS replacement copies both identity and relocated ranges after balance cancellation', flush=True)


def check_maintenance(work, args):
    source, replica, survivor = (work / f'{name}.img' for name in ('source', 'replica', 'survivor'))
    image(source, 768)
    image(replica, 256)
    image(survivor, 32)
    run('mkfs.btrfs', '-q', '-d', 'single', '-m', 'dup', source)
    run('btrfstune', '--convert-to-remap-tree', source)

    def linux(script, members):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
                          'btrfs device scan\n' + script, members)

    linux(relocate_snapshot(40), [source])
    payload = next(row for row in remap_rows(dump(source, 13)) if row[1] == PAYLOAD)
    assert any(start <= payload[2] < end and offsets and end - start > survivor.stat().st_size
               for start, end, offsets in chunks(source, data_only=True))
    converted = work / 'converted.img'
    run('cp', '--sparse=always', source, converted)
    with guest(args.a20_kernel, [(converted, False), (replica, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs device add /dev/vdb . && '
            'a20-btrfs balance start -dconvert=raid1,soft -mconvert=raid1,soft -sconvert=raid1,soft .')
        cmd(VERIFY)
        cmd('! a20-btrfs device remove 1 . 2>/tmp/remove && grep -q RAID1 /tmp/remove')
        cmd('cd / && umount /mnt/test')
    log = linux('''btrfs check --readonly --check-data-csum /dev/vda
mount -o ro /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
btrfs filesystem df /mnt
umount /mnt
btrfs inspect-internal dump-tree -t chunk /dev/vda
''', [converted, replica]).decode()
    for kind in ('Data', 'Metadata', 'System'):
        assert f'{kind}, RAID1:' in log, log
    assert 'type METADATA_REMAP|RAID1' in log, log
    print('PASS remap-tree balance converts data, metadata, system and remap metadata to RAID1', flush=True)

    with guest(args.a20_kernel, [(source, False), (survivor, False)]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs /dev/vda /mnt/test && cd /mnt/test')
        cmd('a20-btrfs device add /dev/vdb . && a20-btrfs device remove 1 .')
        cmd('! a20-btrfs devices . | grep -q "^1 " && a20-btrfs devices . | grep -q "^2 .* /dev/vdb$"')
        cmd(VERIFY)
        cmd('a20-btrfs snapshot saved after && (cd after && sha256sum -c sums) && cd / && umount /mnt/test')
    assert payload in remap_rows(dump(survivor, 13))
    run('btrfs', 'check', '--readonly', '--check-data-csum', survivor)
    linux('''mount -o ro /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
(cd /mnt/after && sha256sum -c sums)
umount /mnt
''', [survivor])
    print('PASS compact remap-tree evacuation to a smaller member preserves Linux mappings and snapshots', flush=True)


def check_stripe_tree(work, args):
    source, replica = [work / name for name in ('source.img', 'replica.img')]
    for disk in (source, replica):
        image(disk, 768)
    run('mkfs.btrfs', '-q', '-O', 'raid-stripe-tree', '-d', 'raid1', '-m', 'raid1', source, replica)

    def linux(script, members):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
                          'btrfs device scan\n' + script, members)

    linux('btrfstune --convert-to-remap-tree /dev/vda\n' + relocate_snapshot(40, '-dconvert=single'),
          [source, replica])
    original, length, target = next(row for row in remap_rows(dump(source, 13)) if row[1] == PAYLOAD)
    disks = [(source, False), (replica, False)]
    mount = 'mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/test'

    def has_payload_stripes(start):
        return any(int(addr) < start + length and int(addr) + int(size) > start
                   for addr, size in re.findall(r'\((\d+) RAID_STRIPE (\d+)\)', dump(source, 12)))

    assert has_payload_stripes(original) and not has_payload_stripes(target)
    with guest(args.a20_kernel, [(source, True), (replica, True)]) as cmd:
        cmd('mkdir -p /mnt/test && ' + mount.replace('-o ', '-o ro,') + ' && ' + VERIFY)
    assert has_payload_stripes(original)
    with guest(args.a20_kernel, disks) as cmd:
        cmd('mkdir -p /mnt/test && ' + mount + ' && cd /mnt/test')
        cmd('a20-btrfs balance start -dconvert=raid1,soft -mconvert=raid1,soft .')
        cmd(VERIFY)
        cmd('cd / && umount /mnt/test')

    assert has_payload_stripes(target) and not has_payload_stripes(original)
    _, _, leaf, write_leaf = displace([source, replica])
    linux('''mount -o ro /dev/vda /mnt
(cd /mnt/saved && sha256sum -c sums)
umount /mnt
''', [source, replica])
    missing = bytearray(leaf)
    struct.pack_into('<I', missing, 96, 0)
    write_leaf(missing)
    with guest(args.a20_kernel, [(source, True), (replica, True)]) as cmd:
        cmd('mkdir -p /mnt/test && ! ' + mount.replace('-o ', '-o ro,'))
    write_leaf(leaf)

    with guest(args.a20_kernel, disks) as cmd:
        cmd('mkdir -p /mnt/test && ' + mount + ' && cd /mnt/test')
        cmd(VERIFY)
        cmd('a20-btrfs scrub start -r . >/scrub && grep "checksum 0  verify 0 .*uncorrectable 0" /scrub')
        cmd('a20-btrfs snapshot saved copied && echo A20 > copied/payload')
        cmd('a20-btrfs balance start -dconvert=raid0 . && (cd saved && sha256sum -c sums) && '
            'a20-btrfs balance start -dconvert=raid1 . && (cd saved && sha256sum -c sums)')
        cmd('cd / && umount /mnt/test')

    name, digest = leave_pending_log(work, args, [source, replica])
    with guest(args.a20_kernel, disks) as cmd:
        cmd('mkdir -p /mnt/test && ' + mount.replace('-o ', '-o ro,nologreplay,') + ' && '
            f'test ! -e /mnt/test/live/{name} && ' + VERIFY + ' && umount /mnt/test')
        cmd(mount + ' && cd /mnt/test && ' + VERIFY)
        cmd(f'(cd live && echo "{digest}  {name}" | sha256sum -c -) && test ! -e saved/{name}')
        cmd('a20-btrfs delete saved && cd / && umount /mnt/test')
    assert not has_payload_stripes(target)
    assert (original, length, target) not in remap_rows(dump(source, 13))
    linux(f'''btrfs check --readonly --check-data-csum /dev/vda
mount /dev/vda /mnt
test "$(cat /mnt/live/payload)" = changed
test "$(cat /mnt/copied/payload)" = A20
(cd /mnt/live && echo "{digest}  {name}" | sha256sum -c -)
umount /mnt
''', [source, replica])
    print('PASS remap-tree with RAID stripe tree, displaced replicas, balance, log replay and last snapshot release', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('a20_kernel', type=Path)
    parser.add_argument('linux_kernel', type=Path)
    parser.add_argument('linux_initrd', type=Path)
    parser.add_argument('--module', action='append', default=[], help='initramfs module path in load order')
    parser.add_argument('--raid1', action='store_true',
                        help='also test RAID1 with remap-tree tools in the Linux initramfs')
    parser.add_argument('--raid6', action='store_true',
                        help='also test RAID6 repair with remap-tree tools in the Linux initramfs')
    parser.add_argument('--interrupted-balance', action='store_true',
                        help='also check an image captured during partial relocation')
    parser.add_argument('--maintenance', action='store_true',
                        help='also test A20OS balance conversions and compact member removal')
    parser.add_argument('--stripe-tree', action='store_true',
                        help='also verify a volume with remap-tree and raid-stripe-tree enabled')
    args = parser.parse_args()
    for profile in ('single', 'dup'):
        with tempfile.TemporaryDirectory() as temp:
            check(Path(temp), args, profile)
    if args.raid1:
        with tempfile.TemporaryDirectory() as temp:
            check_raid1(Path(temp), args)
    if args.raid6:
        with tempfile.TemporaryDirectory() as temp:
            check_raid6(Path(temp), args)
    if args.interrupted_balance:
        with tempfile.TemporaryDirectory() as temp:
            check_interrupted_balance(Path(temp), args)
    if args.maintenance:
        with tempfile.TemporaryDirectory() as temp:
            check_maintenance(Path(temp), args)
    if args.stripe_tree:
        with tempfile.TemporaryDirectory() as temp:
            check_stripe_tree(Path(temp), args)
