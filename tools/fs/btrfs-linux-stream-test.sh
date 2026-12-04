#!/bin/sh
# Run in a Linux mount namespace on a host with loop-mount privileges.
set -eu
if [ "${1:-}" != --private ]; then
    [ "$#" -eq 1 ] || { echo "Usage: $0 A20OS-AArch64-kernel.elf" >&2; exit 2; }
    exec unshare --mount --propagation private "$0" --private "$(realpath "$1")"
fi
kernel=$2
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
mkdir "$tmp/src" "$tmp/dst"
cleanup() {
    for path in "$tmp/src" "$tmp/dst"; do
        if mountpoint -q "$path"; then umount "$path" || return; fi
    done
    rm -rf "$tmp"
}
trap cleanup EXIT
cc -Wall -Wextra -O2 user/tests/test_btrfs_special.c -o "$tmp/special-probe"
truncate -s 384M "$tmp/linux.img"
mkfs.btrfs -q "$tmp/linux.img"
mount -o loop "$tmp/linux.img" "$tmp/src"
(
    cd "$tmp/src"
    for codec in zlib lzo zstd; do
        btrfs subvolume create "work-$codec"
        btrfs property set "work-$codec" compression "$codec"
        yes 0123456789abcdef | head -c 400123 >"work-$codec/data"
        yes abc | head -c 800 >"work-$codec/small"
        btrfs subvolume snapshot -r "work-$codec" "codec-$codec"
        btrfs send --compressed -f "$codec.stream" "codec-$codec"
    done
    btrfs subvolume create live
    touch live/policy
    ln live/policy live/policy-link
    mkdir live/endpoints
    "$tmp/special-probe" create live/endpoints
    mkdir live/folder
    dd if=/dev/urandom of=live/folder/data bs=4096 count=32 status=none
    ln live/folder/data live/alias
    ln -s folder/data live/link
    dd if=/dev/zero of=live/sparse bs=4096 seek=9 count=1 status=none
    echo before >live/old
    chmod 0640 live/old
    btrfs subvolume snapshot -r live linux-one
    btrfs send -f full.stream linux-one
    btrfs send --proto 2 -f full-v2.stream linux-one
    chattr +C live/policy
    dd if=/dev/urandom of=live/policy bs=4096 seek=8 count=3 status=none
    "$tmp/special-probe" update live/endpoints
    mv live/folder live/moved
    rm live/alias live/old
    printf changed | dd of=live/moved/data bs=1 seek=65532 conv=notrunc status=none
    ln live/moved/data live/new-link
    ln -sfn moved/data live/link
    echo after >live/current
    btrfs subvolume snapshot -r live linux-two
    btrfs send -p linux-one -f incremental.stream linux-two
    btrfs send --proto 2 -p linux-one -f policy-linux.stream linux-two
    (cd linux-one && sha256sum folder/data sparse old) >linux-one.sha
    (cd linux-two && sha256sum moved/data sparse current) >linux-two.sha
)
umount "$tmp/src"
python3 tools/fs/btrfs_stream_test.py "$kernel" --work "$tmp" --linux "$tmp/linux.img"
mount -o loop,ro "$tmp/a20.img" "$tmp/src"
lsattr "$tmp/src/policy/linux-two/policy" | grep -q '^[^ ]*C'
test "$(stat -c %s "$tmp/src/incoming/linux-one/policy")" = 0
test "$(stat -c %i "$tmp/src/policy/linux-two/policy")" = "$(stat -c %i "$tmp/src/policy/linux-two/policy-link")"
truncate -s 384M "$tmp/sink.img"
mkfs.btrfs -q "$tmp/sink.img"
mount -o loop "$tmp/sink.img" "$tmp/dst"
for codec in zlib lzo zstd; do
    btrfs receive -f "$tmp/src/returned-$codec.stream" "$tmp/dst"
    for file in data small; do cmp "$tmp/src/encoded/codec-$codec/$file" "$tmp/dst/codec-$codec/$file"; done
    btrfs receive --dump -f "$tmp/src/returned-$codec.stream" | grep -q encoded_write
done
btrfs receive -f "$tmp/src/a.stream" "$tmp/dst"
btrfs receive -f "$tmp/src/b.stream" "$tmp/dst"
"$tmp/special-probe" verify "$tmp/dst/first/endpoints"
"$tmp/special-probe" verify "$tmp/dst/second/endpoints" updated
"$tmp/special-probe" verify "$tmp/src/first/endpoints"
"$tmp/special-probe" verify "$tmp/src/second/endpoints" updated
mkdir "$tmp/dst/cloned"
btrfs receive -f "$tmp/src/cloned.stream" "$tmp/dst/cloned"
(cd "$tmp/dst/cloned/second" && sha256sum -c "$tmp/src/second.sha")
btrfs receive -f "$tmp/src/layout-return.stream" "$tmp/dst"
cmp "$tmp/src/reserved/layout/file" "$tmp/dst/layout/file"
test "$(stat -c %b "$tmp/dst/layout/file")" = 48
python3 -c 'import os, sys; assert os.getxattr(sys.argv[1], "user.stream") == bytes(range(16))' "$tmp/dst/layout/file"
(cd "$tmp/dst/first" && sha256sum -c "$tmp/src/first.sha")
(cd "$tmp/dst/second" && sha256sum -c "$tmp/src/second.sha")
test "$(readlink "$tmp/dst/first/sym")" = dir/data
test "$(stat -c %i "$tmp/dst/first/dir/data")" = "$(stat -c %i "$tmp/dst/first/alias")"
test "$(readlink "$tmp/dst/second/sym")" = moved/data
test "$(stat -c %i "$tmp/dst/second/moved/data")" = "$(stat -c %i "$tmp/dst/second/survivor")"
umount "$tmp/dst"
umount "$tmp/src"
btrfs check --readonly --check-data-csum "$tmp/sink.img"
