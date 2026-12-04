"""Boot an ARM64 Linux initramfs with a test init script and disposable block devices."""
import shlex
import shutil
import subprocess

from diskfs_smoke import run


def linux_boot(work, kernel, initrd, modules, script, disks, extra_args=()):
    entry = work / 'btrfs-test'
    setup = ['#!/bin/sh', '/bin/busybox --install -s /bin', 'export PATH=/bin:/sbin:/usr/bin:/usr/sbin',
             'set -ex', 'mkdir -p /dev /proc /sys /mnt', 'mount -t devtmpfs devtmpfs /dev',
             'mount -t proc proc /proc', 'mount -t sysfs sysfs /sys']
    setup += ['insmod ' + shlex.quote(path) for path in modules]
    setup += ["grep -qw btrfs /proc/filesystems || modprobe btrfs", script, 'echo BTRFS_TEST_DONE', 'poweroff -f']
    entry.write_text('\n'.join(setup) + '\n')
    entry.chmod(0o755)
    overlay = run('cpio', '-o', '-H', 'newc', '--quiet', cwd=work, input=b'btrfs-test\n',
                  stdout=subprocess.PIPE).stdout
    boot = work / 'boot-initrd'
    with initrd.open('rb') as base, boot.open('wb') as out:
        shutil.copyfileobj(base, out)
        out.write(bytes(-out.tell() % 4))
        out.write(overlay)
    args = ['qemu-system-aarch64', '-M', 'virt', '-cpu', 'max', '-m', '768M', '-smp', '2',
            '-nographic', '-no-reboot', '-monitor', 'none', '-global', 'virtio-mmio.force-legacy=false',
            '-kernel', str(kernel), '-initrd', str(boot), '-append', 'console=ttyAMA0 rdinit=/btrfs-test panic=1']
    for i, disk in enumerate(disks):
        args += ['-drive', f'file={disk},format=raw,if=none,id=d{i}',
                 '-device', f'virtio-blk-device,drive=d{i},bus=virtio-mmio-bus.{i}']
    try:
        proc = run(*args, *extra_args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    except subprocess.TimeoutExpired as e:
        raise RuntimeError((e.stdout or b'')[-4000:].decode(errors='replace')) from e
    if b'\r\nBTRFS_TEST_DONE\r\n' not in proc.stdout:
        raise RuntimeError(proc.stdout[-4000:].decode(errors='replace'))
    return proc.stdout
