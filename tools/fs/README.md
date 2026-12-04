# Filesystem & Storage Test Tools (`tools/fs/`)

This directory contains standalone filesystem formatting tools and crash-recovery verification gates used by the smoke testing and image generation pipelines.

## Files

| File | Type | Description | Make Target / Usage |
|------|------|-------------|---------------------|
| `ext4_journal_gate.py` | Python | Multi-architecture ext4 journal recovery gate (asserts clean journal commit) | `smoke-ext4-journal` |
| `ext4_legacy_journal_gate.py` | Python | Ext4 journal recovery regression test on legacy images | `smoke-ext4-legacy-journal` |
| `ext4_unjournaled_recovery_gate.py` | Python | Crash recovery verification on unjournaled ext4 filesystems | `smoke-ext4-unjournaled-recovery` |
| `ext4_xattr_gate.py` | Python | Ext4 extended attributes (`xattr`) persistence and inline/block gate | `smoke-ext4-xattr` |
| `btrfs-image-test.sh` | Host shell/Rust | Verify checksums, compression, snapshots, range cloning, block-group growth, inode metadata and qgroups on single-device images. Exercise nine storage layouts, including degraded mounts, interrupted superblock writes and scrub repairs. Add `--linux-arrays` for Linux loop-device mounts and data checks. | `tools/fs/btrfs-image-test.sh` |
| `btrfs_scrub_test.py` | ARM64 Linux and A20OS QEMU guests | Damage snapshot data on RAID1 and both data and parity on RAID6. Check physical repairs, cancellation, resumption and the final Linux scrub. | `python3 tools/fs/btrfs_scrub_test.py A20_KERNEL LINUX_IMAGE LINUX_INITRD` |
| `btrfs_remap_test.py` | ARM64 Linux and A20OS QEMU guests | Read and modify snapshots relocated by Linux balance. Check block-group growth, last-reference cleanup, failed superblock publication, tree-log replay and online repair of relocated extents. | `python3 tools/fs/btrfs_remap_test.py A20_IMAGE LINUX_IMAGE LINUX_INITRD` |
| `btrfs-linux-snapshot-test.sh` | Linux mount namespace | Modify Linux-created snapshots with the A20OS driver and mount them again on Linux. Pass `--simple` for simple quotas and inherited groups. Requires loop-mount privileges. | `tools/fs/btrfs-linux-snapshot-test.sh` |
| `btrfs_squota_test.py` | Host Python and btrfs-progs | Verify simple-quota totals from allocation owners, tree block headers and group membership. Covers legacy and skinny metadata. | `python3 tools/fs/btrfs_squota_test.py IMAGE` |
| `btrfs_stream_test.py` | AArch64 QEMU | Transfer snapshots through files and pipes, check sparse and preallocated ranges, and reject damaged streams. | `python3 tools/fs/btrfs_stream_test.py KERNEL.elf` |
| `btrfs_verity_test.py` | AArch64 QEMU | Compare SHA-256 and SHA-512 verity metadata against independently computed trees. Restore full and incremental v3 streams and check read and mmap failures after corruption. | `python3 tools/fs/btrfs_verity_test.py KERNEL.elf` |
| `btrfs-linux-stream-test.sh` | Linux mount namespace and AArch64 QEMU | Transfer full, incremental and compressed snapshots in both directions between Linux and A20OS. Requires loop-mount privileges. | `tools/fs/btrfs-linux-stream-test.sh KERNEL.elf` |
| `mkfs_lfs.c` | Host C | Formatter compiling against vendored LittleFS to create LittleFS test disk images | Host build helper in `tools/mk/targets-images.mk` |
| `mkisofs_test.c` | Host C | Synthetic ISO9660 image generator creating complex multi-extent test trees | Host build helper in `tests/tools/mk/targets-gates.mk` |

## Disk filesystem smoke test

From the repository root, build an AArch64 QEMU virt kernel with the BusyBox
RAMFS and the native ufsd executable, then run the disposable-image suite.

```sh
work=$(mktemp -d)
make -j4 ARCH=aarch64 BOARD=qemu-virt-aarch64 ABI=both RAMFS_USER=1 \
  RAMFS_USERLAND=busybox BUILD_DIR="$work/kernel" "$work/kernel/kernel.elf" native-ufsd-arch
python3 tools/fs/diskfs_smoke.py "$work/kernel/kernel.elf" --ufsd build/user/aarch64/ufsd-aarch64
```

The host needs QEMU, Python with pexpect, a C compiler, the AArch64 userspace
toolchain, e2fsprogs, dosfstools, mtools, ntfs-3g, genisoimage and btrfs-progs.
The Btrfs metadata-growth fixture uses user xattrs in the temporary directory. The suite exercises six disk
formats and RAMFS, including a freshly formatted NTFS volume. Writable disk
formats must retain guest changes across unmount and remount. Host tools also
read back the exact bytes for ext4, FAT32, NTFS and Btrfs. ISO9660 must reject
writes. Omit `--ufsd` to run only the kernel cases.

## ext4 journal batching

The kernel chooses a soft commit target for each writable ext4 mount from
its journal geometry and cache page budget. The collector grows on demand.
A transaction may span multiple descriptors and wrap around the journal.
Between filesystem updates the writer commits when it reaches the target.

Write `batch=60` to `/proc/a20/journal` to request a target of 60 metadata
blocks for kernel ext4 mounts, or `batch=auto` to restore automatic sizing.
The default is one quarter of the smaller budget. Explicit targets can use
up to half, leaving headroom for the current operation. Reading the proc file
shows the requested setting. The override lasts until reboot.

To reproduce the regression from the repository root, use a temporary build
directory on a volume with room for the build and a sparse 96 MiB guest image.
The host needs the AArch64 build toolchain, QEMU system emulation, Python
with pexpect, and e2fsprogs.

```sh
work=$(mktemp -d)
make -j4 ARCH=aarch64 BOARD=qemu-virt-aarch64 ABI=linux RAMFS_USER=1 \
  RAMFS_USERLAND=busybox DRIVER_DEPLOYMENT=embedded NET_STACK=native \
  CONFIG_UBSAN=0 CONFIG_SWAP=n BUILD_DIR="$work/kernel" "$work/kernel/kernel.elf"
python3 tools/fs/ext4_journal_batch_test.py "$work/kernel/kernel.elf" --artifacts "$work/serial"
```

The three shutdown cases create 520 files, power off with dirty metadata,
then verify every file after reboot. The 4 MiB and 16 MiB journals exercise
automatic sizing. The third case changes the target to 60 on a mounted volume.
Four further cases interrupt one 324-block transaction spanning the end of
the journal. The 300 new files must all be absent before commit or all readable
after commit. The post-commit case also replays a separate image copy using
e2fsprogs before the guest mounts it. Each case finishes with a read-only
`e2fsck -fn` check.
