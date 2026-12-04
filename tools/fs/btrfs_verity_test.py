"""Check Linux fs-verity descriptors, Merkle metadata and v3 snapshot streams."""
import hashlib
import mmap
import shutil
import struct
from diskfs_smoke import ROOT, guest, image, run

# Include empty, single-block, and multiple Merkle levels with partial tails.
CASES = (('empty', 1, 4096, '', 0), ('small', 2, 2048, 'salt', 117),
         ('large', 1, 1024, 'btrfs-test', 601231), ('wide', 2, 4096, '', 520737))


def reference(data, alg, block, salt):
    hashfn = hashlib.sha256 if alg == 1 else hashlib.sha512
    salt = salt.encode()
    prefix = salt.ljust(hashfn().block_size, b'\0') if salt else b''
    def hashes(data):
        return b''.join(hashfn(prefix + data[i:i+block].ljust(block, b'\0')).digest()
                        for i in range(0, len(data), block))
    level = hashes(data)
    levels = []
    while len(level) > hashfn().digest_size:
        level += bytes(-len(level) % block)
        levels.append(level)
        level = hashes(level)
    header = bytearray(256)
    struct.pack_into('<BBBBIQ', header, 0, 1, alg, block.bit_length() - 1, len(salt), 0, len(data))
    header[16:16+len(level)] = level
    header[80:80+len(salt)] = salt
    return b''.join(reversed(levels)), header, hashfn(header).hexdigest()


def seed_verity(seed):
    seed.mkdir()
    run('make', '-s', '-C', ROOT/'user', 'ARCH=aarch64', 'btrfs-verity-probe')
    shutil.copy2(ROOT/'build/user/aarch64/btrfs-verity-probe', seed/'probe')
    (seed/'signature').write_bytes(bytes(i % 253 for i in range(4601)))
    for name, alg, block, salt, size in CASES:
        data = (bytes(range(251)) * ((size + 250)//251))[:size]
        (seed/name).write_bytes(data)
        tree, header, digest = reference(data, alg, block, salt)
        (seed/(name+'.tree')).write_bytes(tree)
        (seed/(name+'.descriptor')).write_bytes(header)
        (seed/(name+'.digest')).write_text(digest + '\n')


def check_copy(cmd, subvol):
    for name, *_ in CASES:
        path = f'{subvol}/{name}'
        cmd(f'cmp {name} {path} && ./probe measure {path} > actual && cmp actual {name}.digest')
        cmd(f'./probe metadata {path} 1 > actual && cmp actual {name}.tree && '
            f'./probe metadata {path} 2 > actual && cmp actual {name}.descriptor')


def check_verity(work, kernel, linux=None):
    seed = work/'verity-seed'
    seed_verity(seed)
    disk = work/'verity.img'
    image(disk, 256)
    run('mkfs.btrfs', '-q', '-r', seed, disk)
    disks = [(disk, False)] + ([(linux, True)] if linux else [])
    with guest(kernel, disks) as cmd:
        cmd('mkdir -p /mnt/verity && mount -t btrfs /dev/vda /mnt/verity && cd /mnt/verity')
        cmd('a20-btrfs create live && mkdir received full && cp empty small large wide live/')
        cmd('ln live/small live/alias && a20-btrfs snapshot -r live original')
        for name, alg, block, salt, _ in CASES:
            cmd(f"./probe enable live/{name} {alg} {block} '{salt}'")
        cmd('a20-btrfs snapshot -r live sealed && a20-btrfs snapshot sealed writable')
        cmd('a20-btrfs verity measure writable/alias && '
            'if echo changed > writable/alias; then false; else cmp small writable/small; fi')
        check_copy(cmd, 'writable')
        cmd('a20-btrfs send -f base.stream original && a20-btrfs receive -f base.stream received')
        cmd('a20-btrfs send --proto 3 -p original -f incremental.stream sealed && '
            'a20-btrfs receive -f incremental.stream received')
        cmd('a20-btrfs send --proto 3 -f full.stream sealed && a20-btrfs receive -f full.stream full')
        cmd('mkdir compatible && a20-btrfs send --proto 2 -f v2.stream sealed && '
            'a20-btrfs receive -f v2.stream compatible && cmp large compatible/sealed/large && '
            './probe unprotected compatible/sealed/large')
        if linux:
            cmd('mkdir imported && mount -t btrfs -o ro /dev/vdb imported')
            check_copy(cmd, 'imported/linux-sealed')
            cmd('umount imported')
        cmd('cd / && umount /mnt/verity && mount -t btrfs /dev/vda /mnt/verity && cd /mnt/verity')
        for subvol in ('full/sealed', 'received/sealed'):
            check_copy(cmd, subvol)
            cmd(f'test "$(stat -c %i {subvol}/alias)" = "$(stat -c %i {subvol}/small)"')
        cmd('a20-btrfs create signatures && cp small signatures/small && '
            './probe enable-signed signatures/small 2 2048 salt && a20-btrfs snapshot -r signatures signed')
        cmd('a20-btrfs send --proto 3 -f signed.stream signed && a20-btrfs receive -f signed.stream full')
        cmd('./probe metadata full/signed/small 3 > actual && cmp actual signature && '
            './probe measure full/signed/small > actual && cmp actual small.digest')
        cmd('a20-btrfs create bitrot && ./probe create-nocow bitrot/bad && '
            'a20-btrfs verity enable bitrot/bad && a20-btrfs snapshot -r bitrot checked')
        cmd('cd / && umount /mnt/verity')
    run('btrfs', 'check', '--readonly', '--check-data-csum', disk)
    # This extent has NODATASUM. Damage one byte on the unmounted, disposable
    # image so only fs-verity can detect it. Locate it without layout assumptions.
    marker = bytes((i*i + 13*i + 51) % 251 for i in range(256))
    with disk.open('r+b') as f, mmap.mmap(f.fileno(), 0) as raw:
        pos = raw.find(marker)
        assert pos >= 0 and raw.find(marker, pos + 1) == -1
        raw[pos] ^= 1
        raw.flush()
    with guest(kernel, [(disk, False)]) as cmd:
        cmd('mkdir -p /mnt/verity && mount -t btrfs /dev/vda /mnt/verity && cd /mnt/verity')
        cmd('./probe corrupt bitrot/bad && ./probe corrupt checked/bad')
        cmd('if a20-btrfs send --proto 3 checked > /dev/null; then false; else true; fi')
        cmd('cd / && umount /mnt/verity')


if __name__ == '__main__':
    import argparse
    import tempfile
    from pathlib import Path
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kernel', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        check_verity(Path(tmp), args.kernel)
    print('PASS Btrfs fs-verity, v3 full/incremental send and corrupt reads')
