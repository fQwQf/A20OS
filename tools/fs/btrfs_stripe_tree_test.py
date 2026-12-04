"""Round-trip RAID stripe tree volumes and snapshots between ARM64 Linux and A20OS."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from btrfs_linux_guest import linux_boot
from diskfs_smoke import guest, image, run


def dump(disk, tree):
    return run('btrfs', 'inspect-internal', 'dump-tree', '-t', str(tree), disk,
               stdout=subprocess.PIPE).stdout.decode()


def crc32c(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return crc ^ 0xffffffff


def displace(disks):
    # Ordinary Linux devices normally use the chunk's calculated offsets. Move
    # both copies to different free intervals and poison the old addresses so
    # a reader cannot pass by ignoring the tree or always using the other copy.
    tree = dump(disks[0], 12)
    leaf = int(re.search(r'leaf (\d+) items', tree)[1])
    chunks = []
    for body in dump(disks[0], 'chunk').split('CHUNK_ITEM ')[1:]:
        start, length = map(int, re.search(r'^(\d+)\).*?length (\d+)', body, re.S).groups())
        stripes = {int(i): int(p) for i, p in re.findall(r'stripe \d+ devid (\d+) offset (\d+)', body)}
        chunks.append((start, start + length, stripes))
    meta = next(c for c in chunks if c[0] <= leaf < c[1])
    offsets = [meta[2][dev] + leaf - meta[0] for dev in (1, 2)]
    with disks[0].open('rb') as disk:
        disk.seek(offsets[0])
        block = bytearray(disk.read(16384))
    assert struct.unpack_from('<Q', block, 48)[0] == leaf and block[100] == 0
    count = struct.unpack_from('<I', block, 96)[0]
    moves = []
    for i in range(count):
        logical, kind, length, off, size = struct.unpack_from('<QBQII', block, 101 + i * 25)
        assert kind == 230 and size == 32
        for j in range(2):
            at = 101 + off + j * 16
            dev, old = struct.unpack_from('<QQ', block, at)
            chunk = next(c for c in chunks if c[0] <= logical < c[1])
            moves.append((dev, old, length, at, chunk))
    for dev in (1, 2):
        used = [(off, off + length) for d, off, length, _, _ in moves if d == dev]
        used.append((64 << 20, (64 << 20) + 65536))
        for d, old, length, at, chunk in moves:
            if d != dev:
                continue
            start = chunk[2][dev] + (dev - 1) * 65536
            for low, high in sorted(used):
                if start + length <= low:
                    break
                if start < high:
                    start = high
            assert start + length <= chunk[2][dev] + chunk[1] - chunk[0]
            with disks[dev - 1].open('r+b') as disk:
                disk.seek(old)
                payload = disk.read(length)
                assert len(payload) == length
                disk.seek(start)
                disk.write(payload)
                disk.seek(old)
                disk.write(b'\xa5' * length)
            used.append((start, start + length))
            struct.pack_into('<Q', block, at + 8, start)
    def write_leaf(data):
        struct.pack_into('<I', data, 0, crc32c(data[32:]))
        for path, off in zip(disks, offsets):
            with path.open('r+b') as disk:
                disk.seek(off)
                disk.write(data)

    write_leaf(block)
    return struct.unpack_from('<Q', block, moves[0][3] + 8)[0], moves[0][0], block, write_leaf


def check(work, args, profile, count):
    disks = [work / f'{profile}-{i}' for i in range(count)]
    for disk in disks:
        image(disk, 256)
    run('mkfs.btrfs', '-q', '-n', '16384', '-O', 'raid-stripe-tree', '-d', profile,
        '-m', 'dup' if count == 1 else 'raid1', *disks)

    def linux(script):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
                          'btrfs device scan\n' + script, disks)

    linux("""mount /dev/vda /mnt
cd /mnt
btrfs subvolume create live
dd if=/dev/urandom of=live/data bs=65536 count=12
fallocate -l 262144 live/reserved
dd if=/dev/urandom of=live/reserved bs=4096 seek=9 count=3 conv=notrunc
(cd live && sha256sum data reserved > digest)
btrfs subvolume snapshot -r live original
cd /
umount /mnt""")
    damaged = displace(disks) if profile == 'raid1' else None
    if damaged:
        linux('mount -o ro /dev/vda /mnt\n(cd /mnt/original && sha256sum -c digest)\numount /mnt')
    options = ','.join(f'device=/dev/vd{chr(97+i)}' for i in range(1, count))
    mount = 'mount -t btrfs ' + ('-o ' + options + ' ' if options else '') + '/dev/vda /mnt/test'
    if damaged:
        _, _, original, write_leaf = damaged
        # Reseal the leaf each time so the mount checks the stripe records themselves.
        for mode in ('missing', 'bad-device', 'out-of-chunk'):
            invalid = bytearray(original)
            off = 101 + struct.unpack_from('<I', invalid, 101 + 17)[0]
            if mode == 'missing':
                struct.pack_into('<I', invalid, 96, 0)
            else:
                struct.pack_into('<Q', invalid, off + (8 if mode == 'out-of-chunk' else 0), 0)
            write_leaf(invalid)
            with guest(args.a20_kernel, [(d, True) for d in disks]) as cmd:
                cmd('mkdir -p /mnt/test && ! ' + mount.replace(' -o ', ' -o ro,'))
        write_leaf(original)
    with guest(args.a20_kernel, [(d, False) for d in disks]) as cmd:
        cmd('mkdir -p /mnt/test && ' + mount + ' && cd /mnt/test')
        cmd('cd original && sha256sum -c digest && cd ..')
        cmd('a20-btrfs snapshot live writable && a20-btrfs snapshot -r writable saved')
        cmd('dd if=/dev/zero of=writable/data bs=65536 count=20 && '
            'dd if=/dev/zero of=writable/reserved bs=4096 seek=2 count=10 conv=notrunc && '
            '(cd writable && sha256sum data reserved > digest) && echo current > live/data')
        if damaged:
            at, dev = damaged[:2]
            with disks[dev-1].open('r+b', buffering=0) as disk:
                disk.seek(at)
                old = disk.read(1)
                disk.seek(at)
                disk.write(bytes([old[0] ^ 0x35]))
            cmd(f'a20-btrfs scrub start --devid {dev} . >/report && '
                'grep "checksum 1 .*corrected 1  uncorrectable 0" /report')
            with disks[dev-1].open('rb') as disk:
                disk.seek(at)
                assert disk.read(1) == old
            cmd('a20-btrfs balance start -dconvert=raid0 . && (cd saved && sha256sum -c digest)')
            cmd('a20-btrfs balance start -dconvert=raid1 .')
        cmd('a20-btrfs delete original && cd saved && sha256sum -c digest && '
            'cd ../writable && sha256sum -c digest && cd / && umount /mnt/test')
    linux("""mount /dev/vda /mnt
test "$(cat /mnt/live/data)" = current
(cd /mnt/saved && sha256sum -c digest)
(cd /mnt/writable && sha256sum -c digest)
btrfs subvolume snapshot /mnt/saved /mnt/linux-copy
btrfs subvolume delete /mnt/saved
(cd /mnt/linux-copy && sha256sum -c digest)
btrfs subvolume delete /mnt/linux-copy
(cd /mnt/writable && sha256sum -c digest)
umount /mnt""")
    print('PASS Linux/A20OS RAID stripe tree', profile, flush=True)


def check_replay(work, args):
    disks = [work / 'source', work / 'mirror']
    for disk in disks:
        image(disk, 256)
    run('mkfs.btrfs', '-q', '-O', 'raid-stripe-tree', '-d', 'raid1', '-m', 'raid1', *disks)

    def linux(script):
        return linux_boot(work, args.linux_kernel, args.linux_initrd, args.module,
                          'btrfs device scan\n' + script, disks)

    linux("""mount /dev/vda /mnt
btrfs subvolume create /mnt/live
btrfs subvolume snapshot -r /mnt/live /mnt/saved
umount /mnt""")
    for attempt in range(3):
        # A background full commit can win the race with shutdown. Verify the
        # actual super and use a fresh filename on each attempt.
        name = f'replayed-{attempt}'
        log = linux(f"""mount /dev/vda /mnt
dd if=/dev/urandom of=/mnt/live/{name} bs=65536 count=5 conv=fsync
sha256sum /mnt/live/{name}
echo BTRFS_TEST_DONE
poweroff -n -f""")
        with disks[0].open('rb') as disk:
            disk.seek(65536 + 96)
            if int.from_bytes(disk.read(8), 'little'):
                break
    else:
        raise RuntimeError('Linux committed the tree log before shutdown in all three attempts')
    digest = next(line.split()[0].decode() for line in log.splitlines()
                  if line.endswith(f'  /mnt/live/{name}'.encode()))
    verify = f'echo "{digest}  {name}" | sha256sum -c -'
    with guest(args.a20_kernel, [(d, False) for d in disks]) as cmd:
        cmd('mkdir -p /mnt/test && mount -t btrfs -o ro,nologreplay,device=/dev/vdb /dev/vda /mnt/test && '
            f'test ! -e /mnt/test/live/{name} && umount /mnt/test')
        cmd('mount -t btrfs -o device=/dev/vdb /dev/vda /mnt/test && cd /mnt/test/live && ' + verify)
        cmd(f'test ! -e ../saved/{name} && cd / && umount /mnt/test')
    linux(f'mount /dev/vdb /mnt\ncd /mnt/live\n{verify}\ncd /\numount /mnt')
    print('PASS Linux fsync replay on a RAID stripe tree', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('a20_kernel', type=Path)
    parser.add_argument('linux_kernel', type=Path)
    parser.add_argument('linux_initrd', type=Path)
    parser.add_argument('--module', action='append', default=[], help='initramfs module path in load order')
    args = parser.parse_args()
    for profile, count in [('raid1', 2), ('dup', 1), ('raid0', 2), ('raid10', 4),
                           ('raid1c3', 3), ('raid1c4', 4)]:
        with tempfile.TemporaryDirectory() as tmp:
            check(Path(tmp), args, profile, count)
    with tempfile.TemporaryDirectory() as tmp:
        check_replay(Path(tmp), args)
