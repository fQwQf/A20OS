#!/bin/sh
# Run as root on a Linux host that can mount a disposable Btrfs loop image.
set -eu
if [ "${1:-}" != --private-mounts ]; then
    exec unshare --mount --propagation private "$0" --private-mounts "$@"
fi
shift
case "${1:-}" in --simple|'') ;; *) echo "usage: $0 [--simple]" >&2; exit 2 ;; esac
quota_mode=${1:-full}
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
mkdir "$tmp/root"
cleanup() {
    if mountpoint -q "$tmp/root"; then umount "$tmp/root" || return; fi
    rm -rf "$tmp"
}
trap cleanup EXIT
img="$tmp/volume.img"
truncate -s 256M "$img"
mkfs.btrfs -q "$img"
mount -o loop "$img" "$tmp/root"
if [ "$quota_mode" = --simple ]; then
    btrfs quota enable --simple "$tmp/root"
    btrfs qgroup create 1/100 "$tmp/root"
    btrfs qgroup assign 0/5 1/100 "$tmp/root"
fi
btrfs subvolume create "$tmp/root/live"
dd if=/dev/urandom of="$tmp/root/live/large" bs=4096 count=64 status=none
mkdir "$tmp/root/live/many"
for n in $(seq 1 450); do echo "$n" > "$tmp/root/live/many/f$n"; done
btrfs subvolume snapshot -r "$tmp/root/live" "$tmp/root/saved"
btrfs subvolume snapshot "$tmp/root/live" "$tmp/root/clone"
if [ "$quota_mode" = full ]; then
    btrfs quota enable "$tmp/root"
    btrfs quota rescan -W "$tmp/root"
    btrfs qgroup create 1/100 "$tmp/root"
    for subvol in live saved clone; do
        id=$(btrfs inspect-internal rootid "$tmp/root/$subvol")
        btrfs qgroup assign "0/$id" 1/100 "$tmp/root"
        btrfs quota rescan -W "$tmp/root"
    done
fi
echo changed > "$tmp/root/live/many/f12"
cp "$tmp/root/live/large" "$tmp/original"
fallocate -l 65536 "$tmp/root/partly-allocated"
printf initialized | dd of="$tmp/root/partly-allocated" bs=4096 seek=2 conv=notrunc status=none
umount "$tmp/root"
# Exercise lightweight FSID changes on existing shared roots in this variant.
if [ "$quota_mode" = --simple ]; then btrfstune -m "$img"; fi
make -s -f kernel/fs/diskfs/btrfs/codecs/Makefile OUT="$tmp/codecs" all
"${RUSTC:-rustc}" -L "native=$tmp/codecs" -l static=btrfs-codecs --edition 2021 -C opt-level=2 --test kernel/fs/diskfs/btrfs/btrfs_engine.rs -o "$tmp/test"
BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::imported_snapshots
BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::imported_partial_preallocation
btrfs check --readonly --check-data-csum "$img"
if [ "$quota_mode" = --simple ]; then python3 tools/fs/btrfs_squota_test.py "$img"; fi
mount -o loop "$img" "$tmp/root"
cmp "$tmp/root/saved/large" "$tmp/original"
test "$(wc -c < "$tmp/root/live/large")" -eq 100
btrfs subvolume snapshot "$tmp/root/clone" "$tmp/root/second"
btrfs subvolume delete "$tmp/root/clone"
test "$(head -c 13 "$tmp/root/second/large")" = 'changed clone'
if [ "$quota_mode" = full ]; then
    btrfs quota rescan -w "$tmp/root" || btrfs quota rescan -W "$tmp/root"
else
    btrfs filesystem sync "$tmp/root"
    btrfs qgroup show --raw "$tmp/root"
fi
umount "$tmp/root"
btrfs check --readonly --check-data-csum "$img"
# Capture the flushed tree log before a clean unmount commits the current tree.
# Work in a fresh volume to keep the expected last full commit unambiguous.
img="$tmp/log-origin.img"
dirty="$tmp/dirty.img"
truncate -s 256M "$img"
mkfs.btrfs -q "$img"
mount -o loop,commit=600 "$img" "$tmp/root"
btrfs subvolume create "$tmp/root/live"
python3 tools/fs/btrfs_log_test.py seed "$tmp/root"
btrfs subvolume snapshot -r "$tmp/root/live" "$tmp/root/saved"
btrfs filesystem sync "$tmp/root"
python3 tools/fs/btrfs_log_test.py log "$tmp/root"
cp --sparse=always "$img" "$dirty"
umount "$tmp/root"
sha256sum "$dirty" >"$tmp/dirty.sha"
BTRFS_TEST_IMAGE="$dirty" "$tmp/test" --exact tests::readonly_pending_tree_log
sha256sum -c "$tmp/dirty.sha"
cp --sparse=always "$dirty" "$tmp/reference.img"
mount -o loop "$tmp/reference.img" "$tmp/root"
python3 tools/fs/btrfs_log_test.py manifest "$tmp/root" > "$tmp/reference.manifest"
umount "$tmp/root"
BTRFS_TEST_IMAGE="$dirty" "$tmp/test" --exact tests::replay_pending_tree_log
btrfs check --readonly --check-data-csum "$dirty"
mount -o loop "$dirty" "$tmp/root"
test "$(cat "$tmp/root/live/message")" = logged
test "$(cat "$tmp/root/saved/message")" = committed
python3 tools/fs/btrfs_log_test.py manifest "$tmp/root" > "$tmp/replayed.manifest"
diff -u "$tmp/reference.manifest" "$tmp/replayed.manifest"
btrfs scrub start -B -r "$tmp/root"
umount "$tmp/root"
btrfs check --readonly --check-data-csum "$dirty"
# fsync may persist the new inode flag and Merkle items only in the log.
# Record the digest before the crash and compare again after A20OS recovery.
img="$tmp/verity-origin.img"
dirty="$tmp/verity-fsync.img"
truncate -s 192M "$img"
mkfs.btrfs -q "$img"
mount -o loop,commit=600 "$img" "$tmp/root"
dd if=/dev/urandom of="$tmp/root/large" bs=4096 count=145 status=none
cp "$tmp/root/large" "$tmp/root/pending"
btrfs filesystem sync "$tmp/root"
cc -idirafter kernel/include user/tests/test_btrfs_verity.c -o "$tmp/probe"
"$tmp/probe" enable "$tmp/root/pending" 1 1024 snapshot-test
"$tmp/probe" measure "$tmp/root/pending" > "$tmp/native.digest"
cp --sparse=always "$img" "$dirty"
umount "$tmp/root"
BTRFS_TEST_IMAGE="$dirty" "$tmp/test" --exact tests::recover_linux_verity
btrfs check --readonly --check-data-csum "$dirty"
mount -o loop,ro "$dirty" "$tmp/root"
"$tmp/probe" measure "$tmp/root/pending" > "$tmp/recovered.digest"
cmp "$tmp/native.digest" "$tmp/recovered.digest"
cmp "$tmp/root/large" "$tmp/root/pending"
umount "$tmp/root"
