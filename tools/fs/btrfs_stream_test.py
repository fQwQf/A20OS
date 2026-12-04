"""Exercise native Btrfs send/receive in A20OS with optional Linux streams."""
from pathlib import Path
import struct
import hashlib
import shutil
import subprocess
from diskfs_smoke import ROOT, guest, image, run


def command(kind, attrs=(), version=1):
    if version == 2:
        payload = b''.join((struct.pack('<H', ty) if ty == 19 else struct.pack('<HH', ty, len(value))) + value
                           for ty, value in attrs)
    else:
        payload = b''.join(struct.pack('<HH', kind, len(value)) + value for kind, value in attrs)
    header = struct.pack('<IH', len(payload), kind)
    crc = 0
    for byte in header + bytes(4) + payload:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return header + struct.pack('<I', crc) + payload


def check_streams(work, kernel, linux=None):
    seed = work / 'stream-seed'
    seed.mkdir()
    run('make', '-s', '-C', ROOT / 'user', 'ARCH=aarch64', 'btrfs-special-probe')
    shutil.copy2(ROOT / 'build/user/aarch64/btrfs-special-probe', seed / 'special-probe')
    start = command(1, [(15, b'partial'), (1, bytes(range(16))), (2, (77).to_bytes(8, 'little'))])
    ino = (3, (500).to_bytes(8, 'little'))
    header = b'btrfs-stream\0' + (1).to_bytes(4, 'little')
    create = command(3, [(15, b'file'), ino])
    damaged = bytearray(create)
    damaged[-1] ^= 1
    for name, body in {
        'crc': start + damaged,
        'bad-device': start + command(5, [(15, b'dev'), ino, (5, (0o20600).to_bytes(8, 'little')),
                                          (8, (1 << 32).to_bytes(8, 'little'))]) + command(21),
        'eof': start + create,
        'escape': start + command(3, [(15, b'../escaped'), ino]),
        'symlink': start + command(8, [(15, b'link'), (17, b'../../'), ino])
                   + command(3, [(15, b'link/escaped'), ino])
    }.items():
        (seed / name).write_bytes(header + body)
    u64 = lambda n: struct.pack('<Q', n)
    path = (15, b'file')
    raw = bytes(range(256)) * 64
    layout = [command(1, [(15, b'layout'), (1, bytes(reversed(range(16)))), (2, u64(91))]),
              create,
              command(15, [path, (18, u64(0)), (19, raw)], 2),
              command(23, [path, (25, struct.pack('<I', 1)), (18, u64(65536)), (4, u64(12288))]),
              command(23, [path, (25, struct.pack('<I', 3)), (18, u64(4096)), (4, u64(4096))]),
              command(13, [path, (13, b'user.stream'), (14, bytes(range(16)))]),
              command(3, [(15, b'nocow'), (3, u64(501))]),
              command(15, [(15, b'nocow'), (18, u64(0)), (19, raw)], 2),
              command(24, [(15, b'nocow'), (26, u64(3))]),
              command(3, [(15, b'late-clone'), (3, u64(502))]),
              command(16, [(15, b'late-clone'), (18, u64(0)), (20, bytes(reversed(range(16)))),
                           (21, u64(91)), (22, b'nocow'), (23, u64(0)), (24, u64(len(raw)))]),
              command(24, [(15, b'late-clone'), (26, u64(3))]),
              command(10, [(15, b'alias'), (17, b'file')]),
              command(24, [path, (26, u64(64 | 16))]),
              command(21)]
    v2 = b'btrfs-stream\0' + struct.pack('<I', 2)
    (seed / 'layout.stream').write_bytes(v2 + b''.join(layout))
    parent_uuid = bytes(reversed(range(16)))
    for gen, (name, flags) in enumerate([('unchecked', 1), ('no-cow', 3), ('checked', 0)], 92):
        uuid = bytes([gen]) * 16
        start = command(2, [(15, name.encode()), (1, uuid), (2, u64(gen)),
                            (20, parent_uuid), (21, u64(gen - 1))])
        (seed / (name + '.stream')).write_bytes(v2 + start + command(24, [path, (26, u64(flags))]) + command(21))
        parent_uuid = uuid
    digest = hashlib.sha256(raw[:4096] + bytes(4096) + raw[8192:]).hexdigest()
    disk = work / 'a20.img'
    image(disk, 384)
    run('mkfs.btrfs', '-q', '-r', seed, disk)
    disks = [(disk, False)] + ([(linux, True)] if linux else [])
    with guest(kernel, disks) as cmd:
        cmd('mkdir -p /mnt/out /mnt/src && mount -t btrfs /dev/vda /mnt/out && cd /mnt/out')
        cmd('mkdir rejected && for f in crc eof escape bad-device symlink; do '
            'if a20-btrfs receive -f "$f" rejected; then break; fi; done; test "$f" = symlink && test -z "$(ls -A rejected)"')
        cmd('test ! -e escaped && test ! -e rejected/escaped')
        cmd('mkdir reserved && a20-btrfs receive -f layout.stream reserved')
        cmd(f'echo "{digest}  reserved/layout/file" | sha256sum -c -')
        cmd('test "$(stat -c %b reserved/layout/file)" = 48')
        cmd('a20-btrfs send --proto 2 -f layout-return.stream reserved/layout')
        cmd('mkdir reimport && a20-btrfs receive -f layout-return.stream reimport')
        cmd('test "$(stat -c %b reimport/layout/file)" = 48 && cmp reimport/layout/file reserved/layout/file')
        cmd('cmp reimport/layout/nocow reserved/layout/nocow')
        cmd("lsattr reserved/layout/nocow | grep -q '^[^ ]*C'")
        cmd('cmp reserved/layout/nocow reserved/layout/late-clone && cmp reimport/layout/late-clone reserved/layout/nocow')
        for name in ('unchecked', 'no-cow', 'checked'):
            cmd(f'a20-btrfs receive -f {name}.stream reserved')
            root = 'reserved/' + name
            cmd(f'cmp {root}/file reserved/layout/file && test "$(stat -c %b {root}/file)" = 48 '
                f'&& test "$(stat -c %i {root}/file)" = "$(stat -c %i {root}/alias)"')
            cmd(f'a20-btrfs send --proto 2 -f {name}-returned.stream {root}')
        cmd("lsattr reserved/no-cow/alias | grep -q '^[^ ]*C' && ! lsattr reserved/checked/file | grep -q '^[^ ]*C'")
        cmd('mkdir inherited && chattr +C inherited && mkdir inherited/dir && touch inherited/dir/file')
        cmd("lsattr -d inherited/dir | grep -q '^[^ ]*C' && lsattr inherited/dir/file | grep -q '^[^ ]*C'")
        if linux:
            cmd('mount -t btrfs -o ro /dev/vdb /mnt/src && mkdir incoming')
            cmd('a20-btrfs receive -f /mnt/src/full.stream incoming')
            cmd('./special-probe verify incoming/linux-one/endpoints && ./special-probe verify /mnt/src/linux-one/endpoints')
            cmd('cd incoming/linux-one && sha256sum -c /mnt/src/linux-one.sha && cd /mnt/out')
            cmd('mkdir next && a20-btrfs receive -f /mnt/src/incremental.stream next')
            cmd('./special-probe verify next/linux-two/endpoints updated')
            cmd('cd next/linux-two && sha256sum -c /mnt/src/linux-two.sha && cd /mnt/out')
            cmd('test "$(readlink next/linux-two/link)" = moved/data && test ! -e next/linux-two/old')
            cmd('mkdir v2 && a20-btrfs receive -f /mnt/src/full-v2.stream v2')
            cmd('mkdir policy && a20-btrfs receive -f /mnt/src/policy-linux.stream policy')
            cmd("lsattr policy/linux-two/policy | grep -q '^[^ ]*C' && cmp policy/linux-two/policy-link /mnt/src/linux-two/policy")
            cmd('mkdir encoded')
            for codec in ('zlib', 'lzo', 'zstd'):
                cmd(f'a20-btrfs receive -f /mnt/src/{codec}.stream encoded')
                for file in ('data', 'small'):
                    cmd(f'cmp encoded/codec-{codec}/{file} /mnt/src/codec-{codec}/{file}')
                cmd(f'a20-btrfs send --compressed -f returned-{codec}.stream encoded/codec-{codec}')
        cmd('a20-btrfs create live && mkdir live/dir && dd if=/dev/urandom of=live/dir/data bs=4096 count=64')
        cmd('mkdir permissions && chmod 0777 permissions && ./special-probe unprivileged permissions')
        cmd('./special-probe unlinked live')
        cmd('mkdir live/endpoints && ./special-probe create live/endpoints && ./special-probe verify live/endpoints && ./special-probe io live/endpoints')
        cmd('ln live/dir/data live/alias && ln -s dir/data live/sym && echo before > live/message')
        cmd('a20-btrfs clone live/dir/data live/shared')
        cmd('a20-btrfs snapshot -r live first && a20-btrfs send -f a.stream first')
        cmd('./special-probe verify first/endpoints && ./special-probe io first/endpoints snapshot && ./special-probe isolate first/endpoints ../../live/endpoints/fifo')
        cmd('cd first && sha256sum dir/data message shared > ../first.sha && cd ..')
        cmd('a20-btrfs snapshot -r live twin && a20-btrfs send --proto 2 -p first -f identical.stream twin')
        cmd('test "$(wc -c < identical.stream)" -lt 512')
        cmd('./special-probe update live/endpoints')
        cmd('mv live/dir live/moved && rm live/alias live/sym && ln -s moved/data live/sym && ln live/moved/data live/survivor')
        cmd('printf changed | dd of=live/moved/data bs=1 seek=65533 conv=notrunc && echo after > live/message')
        cmd('a20-btrfs snapshot -r live second && a20-btrfs send --proto 2 -p first -f b.stream second')
        cmd('cd second && sha256sum moved/data message shared > ../second.sha && cd ..')
        cmd('a20-btrfs send -c first -f cloned.stream second')
        cmd('mkdir cloned && a20-btrfs receive -f cloned.stream cloned')
        cmd('./special-probe verify cloned/second/endpoints updated')
        cmd('cd cloned/second && sha256sum -c /mnt/out/second.sha && cd /mnt/out')
        cmd('mkdir piped && a20-btrfs send first | a20-btrfs receive piped')
        cmd('./special-probe verify piped/first/endpoints')
        cmd('cd piped/first && sha256sum -c /mnt/out/first.sha && cd /mnt/out')
        cmd('! a20-btrfs receive -f a.stream piped && test "$(ls -A piped)" = first')
        cmd('test "$(a20-btrfs show piped/first | tail -c 9)" = readonly')
        cmd('test "$(a20-btrfs property get piped/first ro)" = ro=true')
        cmd('! a20-btrfs property get piped/first/dir ro')
        cmd('a20-btrfs property set piped/first ro false && echo local > piped/first/local')
        cmd('a20-btrfs property set piped/first ro true && test "$(cat piped/first/local)" = local')
        cmd('mkdir from-original && a20-btrfs receive -f b.stream from-original && test ! -e from-original/second/local')
        cmd('! a20-btrfs send live > /dev/null')
        cmd('exec 9>live/busy && echo pending >&9 && ! a20-btrfs property set live ro true')
        cmd('exec 9>&- && a20-btrfs property set live ro true && test "$(cat live/busy)" = pending')
        cmd('cd / && umount /mnt/out')
        cmd('mount -t btrfs -o nodatacow /dev/vda /mnt/out && cd /mnt/out && a20-btrfs create nocow-live')
        cmd('dd if=/dev/urandom of=nocow-live/data bs=4096 count=4 && sync && lsattr nocow-live/data | grep -q "^[^ ]*C"')
        cmd('cp nocow-live/data nocow-original && a20-btrfs snapshot -r nocow-live nocow-before')
        cmd('printf modified | dd of=nocow-live/data bs=8 seek=1 conv=notrunc && sync && cmp nocow-before/data nocow-original')
        cmd('cd / && umount /mnt/out && mount -t btrfs -o datasum /dev/vda /mnt/out && cd /mnt/out')
        cmd('touch checked-new && ! lsattr checked-new | grep -q "^[^ ]*C"')
        cmd('lsattr nocow-live/data | grep -q "^[^ ]*C" && test "$(dd if=nocow-live/data bs=8 skip=1 count=1 2>/dev/null)" = modified')
        cmd('cd / && umount /mnt/out')
        cmd('mount -t btrfs -o ro,nodev /dev/vda /mnt/out && /mnt/out/special-probe io /mnt/out/first/endpoints nodev && umount /mnt/out')
        if linux:
            cmd('umount /mnt/src')
    run('btrfs', 'check', '--readonly', '--check-data-csum', disk)
    # Generic GETFLAGS omits NODATASUM. Inspect the raw FILEATTR in the re-export.
    for name, expected in [('unchecked', 1), ('no-cow', 3), ('checked', 0)]:
        filename = name + '-returned.stream'
        dest = work / ('dump-' + name)
        dest.mkdir()
        run('btrfs', 'restore', '--path-regex', f'^/(|{filename})$', disk, dest)
        stream = (dest / filename).read_bytes()
        pos = 17
        attrs = []
        while pos < len(stream):
            length, kind = struct.unpack_from('<IH', stream, pos)
            pos += 10
            if kind == 24:
                payload = stream[pos:pos + length]
                fields = {}
                while payload:
                    key, size = struct.unpack_from('<HH', payload)
                    fields[key] = payload[4:4 + size]
                    payload = payload[4 + size:]
                if fields[15] in (b'alias', b'file'):
                    attrs.append(int.from_bytes(fields[26], 'little') & 3)
            pos += length
        assert attrs and attrs[-1] == expected, (name, attrs)
    for file in ('a.stream', 'b.stream', 'cloned.stream'):
        path = work / ('dump-' + file)
        path.mkdir()
        run('btrfs', 'restore', '--path-regex', f'^/(|{file})$', disk, path)
        dump = run('btrfs', 'receive', '--dump', '-f', path / file,
                   stdout=subprocess.PIPE, text=True).stdout
        assert 'clone ' in dump and ('snapshot ' if file == 'b.stream' else 'subvol ') in dump, dump
    print('PASS Btrfs stream receive, full and incremental send, reflinks and pipe transfer', flush=True)


if __name__ == '__main__':
    import argparse
    import tempfile
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kernel', type=Path)
    parser.add_argument('--work', type=Path, help='keep the generated volume for Linux verification')
    parser.add_argument('--linux', type=Path, help='read-only Linux fixture from btrfs-linux-stream-test.sh')
    args = parser.parse_args()
    if args.work:
        check_streams(args.work, args.kernel, args.linux)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            check_streams(Path(tmp), args.kernel, args.linux)
