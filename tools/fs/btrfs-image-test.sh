#!/bin/sh
# Exercise the production Rust engine against mkfs images, then use an
# independent reader and checker to verify the committed state.
set -eu
linux_arrays=0
case "${1:-}" in
    --linux-arrays) exec unshare --mount --propagation private "$0" --private-arrays ;;
    --private-arrays) linux_arrays=1 ;;
    '') ;;
    *) echo "usage: $0 [--linux-arrays]" >&2; exit 2 ;;
esac
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
loops=
format_array() {
    if [ -n "${BTRFS_TEST_STRIPE_MKFS:-}" ]; then
        "$BTRFS_TEST_STRIPE_MKFS" -O raid-stripe-tree "$@"
    else
        mkfs.btrfs "$@"
    fi
}
attach_members() {
    for img do
        dev=$(losetup --find --show "$img") || return 1
        loops="$loops $dev"
    done
    # losetup returns kernel-owned device paths without whitespace.
    btrfs device scan $loops
}
detach_members() {
    for dev in $loops; do
        btrfs device scan --forget "$dev" >/dev/null 2>&1 || :
        losetup -d "$dev" || return 1
    done
    loops=
}
cleanup() {
    if [ "$linux_arrays" = 1 ]; then
        if mountpoint -q "$tmp/mount"; then umount "$tmp/mount" || return; fi
        detach_members || return
    fi
    rm -rf "$tmp"
}
trap cleanup EXIT
mkdir "$tmp/mount"
mkdir -p "$tmp/seed/many"
printf 'existing\n' >"$tmp/seed/existing"
# Force interior nodes, multiple directory leaves and a data checksum tree.
for n in $(seq 1 350); do printf '%s\n' "$n" >"$tmp/seed/many/file-$n"; done
dd if=/dev/urandom of="$tmp/seed/data" bs=4096 count=16 status=none
make -s -f kernel/fs/diskfs/btrfs/codecs/Makefile OUT="$tmp/codecs" all
"${RUSTC:-rustc}" -L "native=$tmp/codecs" -l static=btrfs-codecs --edition 2021 -C opt-level=2 --test kernel/fs/diskfs/btrfs/btrfs_engine.rs -o "$tmp/test"
"$tmp/test" --exact chunk::dup_stripes_in_separate_holes
for variant in dup single mixed wide-metadata metadata-uuid explicit-holes block-group-tree quota squota xxhash sha256 blake2; do
    profile=$variant
    set --
    if [ "$variant" = block-group-tree ] || [ "$variant" = quota ] || [ "$variant" = squota ]; then
        profile=dup
        set -- -O "$variant"
    fi
    case "$variant" in
        xxhash|sha256|blake2) profile=dup; set -- --checksum "$variant" ;;
        wide-metadata) profile=dup; set -- -O ^skinny-metadata ;;
        metadata-uuid) profile=dup ;;
        explicit-holes) profile=single; set -- -O ^no-holes,^skinny-metadata ;;
        mixed) profile=single; set -- -M ;;
    esac
    img="$tmp/$variant.img"
    truncate -s 192M "$img"
    mkfs.btrfs -q "$@" -d "$profile" -m "$profile" -r "$tmp/seed" "$img"
    if [ "$variant" = metadata-uuid ]; then btrfstune -m "$img"; fi
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::mutations_survive_remount
    btrfs check --readonly --check-data-csum "$img"
    dest="$tmp/restored-$variant"
    mkdir "$dest"
    btrfs restore "$img" "$dest"
    diff -r "$tmp/seed/many" "$dest/many"
    cmp "$tmp/seed/data" "$dest/data"
    test ! -e "$dest/work/gone"
    python3 - "$dest" <<'PY'
import pathlib, sys
root = pathlib.Path(sys.argv[1])
expected = bytearray(b"hello" + bytes(8192 - 5) + b"\xab" * (70000 - 8192))
expected[32000:32006] = b"middle"
assert (root / "work/message").read_bytes() == expected
assert (root / "work/big").read_bytes() == b"Y" * (10 << 20)
PY
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::subvolumes_and_snapshots
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::balance_disk_formats
    btrfs check --readonly --check-data-csum "$img"
    mkdir "$tmp/snapshot-$variant"
    btrfs restore -r 256 "$img" "$tmp/snapshot-$variant"
    cmp "$tmp/seed/data" "$tmp/snapshot-$variant/data"
    if [ "$variant" = dup ]; then
        BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::nocow_overwrites_and_preallocation
        btrfs check --readonly --check-data-csum "$img"
    fi
done
# Enable quotas on an existing volume. Test overlapping higher-level qgroups,
# rollback after EDQUOT, and references dropped when a snapshot disappears.
img="$tmp/hierarchy.img"
truncate -s 192M "$img"
mkfs.btrfs -q -r "$tmp/seed" "$img"
BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::hierarchical_quota_limits
btrfs check --readonly --check-data-csum "$img"
btrfs check --readonly -Q "$img"
for mode in existing new wide; do
    img="$tmp/simple-$mode.img"
    truncate -s 192M "$img"
    set --
    if [ "$mode" = existing ]; then set -- -O squota; fi
    if [ "$mode" = wide ]; then set -- -O squota,^skinny-metadata; fi
    mkfs.btrfs -q "$@" -r "$tmp/seed" "$img"
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::simple_quota_ownership
    python3 tools/fs/btrfs_squota_test.py "$img"
    # btrfs-progs 6.17.1 omits legacy metadata EXTENT_ITEMs from its squota report.
    if [ "$mode" != wide ]; then
        btrfs check --readonly --check-data-csum "$img"
        btrfs check --readonly -Q "$img"
    fi
done
mkdir "$tmp/compressed"
python3 - "$tmp/compressed" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
for name, n in [('small', 1200), ('large', 400123), ('almost', 12100)]:
    (p / name).write_bytes((b'0123456789abcdef' * ((n + 15) // 16))[:n])
PY
for kind in zlib lzo zstd; do
    img="$tmp/compressed-$kind.img"
    truncate -s 192M "$img"
    mkfs.btrfs -q --compress "$kind" -r "$tmp/compressed" "$img"
    BTRFS_TEST_IMAGE="$img" BTRFS_TEST_CODEC="$kind" "$tmp/test" --exact tests::compressed_extents_and_snapshot
    btrfs check --readonly --check-data-csum "$img"
    mkdir "$tmp/current-$kind" "$tmp/before-$kind"
    btrfs restore "$img" "$tmp/current-$kind"
    btrfs restore -r 256 "$img" "$tmp/before-$kind"
    diff -r "$tmp/compressed" "$tmp/before-$kind"
    python3 - "$tmp/compressed" "$tmp/current-$kind" <<'PY'
from pathlib import Path
import sys
seed, current = map(Path, sys.argv[1:])
large = bytearray((seed / 'large').read_bytes())
large[131066:131080] = b'cross boundary'
assert (current / 'large').read_bytes() == large
assert (current / 'small').read_bytes() == (seed / 'small').read_bytes() + bytes(7800) + b'tail'
PY
done
img="$tmp/verity.img"
truncate -s 192M "$img"
mkfs.btrfs -q -r "$tmp/seed" "$img"
BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::verity_integrity_and_recovery
btrfs check --readonly --check-data-csum "$img"
img="$tmp/metadata.img"
truncate -s 192M "$img"
mkfs.btrfs -q -r "$tmp/seed" "$img"
BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::metadata_survives_snapshot
btrfs check --readonly --check-data-csum "$img"
mkdir "$tmp/metadata-before" "$tmp/metadata-after"
btrfs restore -S -x -r 256 "$img" "$tmp/metadata-before"
btrfs restore -S -x "$img" "$tmp/metadata-after"
python3 - "$tmp/metadata-before" "$tmp/metadata-after" <<'PY'
from pathlib import Path
import os, sys
before, after = map(Path, sys.argv[1:])
assert os.getxattr(before / "data", "user.saved") == b"before"
assert os.getxattr(after / "data", "user.saved") == b"after"
assert (before / "sym").readlink() == Path("data")
assert (before / "alias").read_bytes() == (before / "data").read_bytes()
assert not (after / "alias").exists()
PY
# Evacuate a member containing live snapshot data, preserving each profile.
for profile in single dup raid0 raid1 raid10 raid1c3 raid1c4 raid5 raid6; do
    case "$profile" in
        raid1c4) count=5 ;;
        raid1c3|raid10|raid6) count=4 ;;
        raid1|raid0|raid5) count=3 ;;
        *) count=2 ;;
    esac
    set --
    paths=
    for n in $(seq 1 "$count"); do
        img="$tmp/remove-$profile-$n"
        truncate -s 256M "$img"
        paths=${paths:+$paths:}$img
        set -- "$@" "$img"
    done
    format_array -q -d "$profile" -m "$profile" "$@"
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::remove_used_device
    if [ "$linux_arrays" = 1 ]; then
        for img do
            # The departing member's primary and backup labels were cleared.
            if btrfs inspect-internal dump-super "$img" >/dev/null 2>&1; then
                attach_members "$img"
            fi
        done
        set -- $loops
        btrfs check --readonly --check-data-csum "$1"
        mount -t btrfs "$1" "$tmp/mount"
        test "$(head -c 3 "$tmp/mount/payload")" = end
        test "$(wc -c < "$tmp/mount/saved/payload")" = 1310723
        umount "$tmp/mount"
        detach_members
    fi
done
# Preserve enough working space to create another Linux snapshot after packing
# the data and both DUP metadata classes onto a much smaller device.
mkdir "$tmp/compact-seed"
dd if=/dev/urandom of="$tmp/compact-seed/payload" bs=1M count=4 status=none
for layout in 4k:16 16k:32 16k:16; do
    node=${layout%:*}
    size=${layout#*:}
    src="$tmp/compact-src-$node-$size"
    dst="$tmp/compact-dst-$node-$size"
    truncate -s 256M "$src"
    truncate -s "${size}M" "$dst"
    mkfs.btrfs -q -n "$node" -m dup -r "$tmp/compact-seed" "$src"
    if [ "$layout" = 16k:32 ]; then btrfstune -m "$src"; fi
    BTRFS_TEST_MEMBERS="$src:$dst" "$tmp/test" --exact tests::compact_device_removal
    btrfs check --readonly --check-data-csum "$dst"
    if [ "$linux_arrays" = 1 ]; then
        attach_members "$dst"
        set -- $loops
        if [ "$layout" = 16k:16 ]; then
            # Linux's global metadata reserve alone exceeds the free DUP space.
            mount -t btrfs -o ro "$1" "$tmp/mount"
        else
            mount -t btrfs "$1" "$tmp/mount"
            btrfs subvolume snapshot -r "$tmp/mount" "$tmp/mount/linux-copy"
            echo linux > "$tmp/mount/payload"
            cmp "$tmp/compact-seed/payload" "$tmp/mount/linux-copy/payload"
        fi
        cmp "$tmp/compact-seed/payload" "$tmp/mount/saved/payload"
        umount "$tmp/mount"
        btrfs check --readonly --check-data-csum "$1"
        detach_members
    fi
done

for fault in publish wipe; do
    set -- "$tmp/fault-$fault-1" "$tmp/fault-$fault-2" "$tmp/fault-$fault-3"
    truncate -s 192M "$@"
    mkfs.btrfs -q -d raid1 -m raid1 "$@"
    BTRFS_REMOVE_FAULT="$fault" BTRFS_TEST_MEMBERS="$1:$2:$3" "$tmp/test" --exact tests::remove_used_device
done
# Mixed data/metadata groups share their parity roles. Separate metadata
# mirrors can impose a stricter degraded-mount limit than the RAID5 data.
for layout in mixed-raid6 wide-raid5; do
    paths=
    set --
    for n in 1 2 3 4; do
        img="$tmp/$layout-$n"
        truncate -s 256M "$img"
        paths=${paths:+$paths:}$img
        set -- "$@" "$img"
    done
    if [ "$layout" = mixed-raid6 ]; then
        mkfs.btrfs -q -M -d raid6 -m raid6 -O squota --checksum xxhash "$@"
    else
        mkfs.btrfs -q -n 64k -d raid5 -m raid1c3 -O block-group-tree --checksum sha256 "$@"
    fi
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::multi_device_snapshots
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::scrub_snapshot_copies
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::degraded_members
    if [ "$linux_arrays" = 1 ]; then
        attach_members "$@"
        set -- $loops
        btrfs check --readonly --check-data-csum "$1"
        mount -t btrfs "$1" "$tmp/mount"
        btrfs scrub start -B -r "$tmp/mount"
        umount "$tmp/mount"
        detach_members
    fi
done
for features in quota quota,^no-holes squota; do
    img="$tmp/clone-$features.img"
    truncate -s 192M "$img"
    mkfs.btrfs -q -O "$features" "$img"
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::clone_ranges_and_holes
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::nocow_overwrites_and_preallocation
    btrfs check --readonly --check-data-csum "$img"
    btrfs check --readonly -Q "$img"
    dest="$tmp/restored-$features-clones"
    mkdir "$dest"
    btrfs restore "$img" "$dest"
    python3 - "$dest" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
expected = bytearray(bytes(8192) + (b'B' * 4096 + b'C' * 4096) * 2 + bytes(8192) + b'end')
assert (root / 'source').read_bytes() == expected
expected[8195:8202] = b'mutated'
assert (root / 'target').read_bytes() == expected
assert (root / 'inline_copy').read_bytes() == b'prefix' + bytes(8192 - 6) + b'inline'
PY
done
for variant in dup mixed block-group-tree; do
    img="$tmp/grow-$variant.img"
    truncate -s 256M "$img"
    case "$variant" in
        dup) set -- -d single -m dup ;;
        mixed) set -- -M -d single -m single ;;
        block-group-tree) set -- -O block-group-tree ;;
    esac
    mkfs.btrfs -q "$@" "$img"
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::grow_metadata_and_system
    btrfs check --readonly --check-data-csum "$img"
done
# Multi-device regular files exercise logical mapping without loop privileges.
# Fail each primary superblock in turn while growing a live single-device volume.
truncate -s 192M "$tmp/add-source"
truncate -s 384M "$tmp/add-target"
mkfs.btrfs -q "$tmp/add-source"
BTRFS_TEST_MEMBERS="$tmp/add-source:$tmp/add-target" "$tmp/test" --exact tests::online_device_add

if [ "$linux_arrays" = 1 ]; then
    attach_members "$tmp/add-source" "$tmp/add-target"
    set -- $loops
    mount -t btrfs "$2" "$tmp/mount"
    echo expanded > "$tmp/mount/data"
    btrfs subvolume snapshot -r "$tmp/mount" "$tmp/mount/linux-copy"
    echo changed > "$tmp/mount/data"
    test "$(cat "$tmp/mount/linux-copy/data")" = expanded
    umount "$tmp/mount"
    btrfs check --readonly --check-data-csum "$1"
    detach_members
fi

# With --linux-arrays, register disposable loop devices for Linux cross-checks.
for profile in single dup raid0 raid1 raid10 raid1c3 raid1c4 raid5 raid6; do
    case "$profile" in
        raid10|raid1c4|raid6) count=4 ;;
        raid1c3|single|raid5) count=3 ;;
        *) count=2 ;;
    esac
    set --
    paths=
    for n in $(seq 1 "$count"); do
        img="$tmp/$profile-member-$n.img"
        truncate -s 256M "$img"
        set -- "$@" "$img"
        paths=${paths:+$paths:}$img
    done
    format_array -q -d "$profile" -m "$profile" "$@"
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::multi_device_snapshots
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::scrub_snapshot_copies
    BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::degraded_members
    case "$profile" in raid5|raid6) BTRFS_TEST_MEMBERS="$paths" "$tmp/test" --exact tests::parity_member_recovery ;; esac
    target="$tmp/$profile-spare.img"
    truncate -s 272M "$target"
    BTRFS_TEST_MEMBERS="$paths" BTRFS_TEST_TARGET="$target" "$tmp/test" --exact tests::replace_snapshot_device
    BTRFS_TEST_MEMBERS="$paths" BTRFS_BALANCE_PROFILE="$profile" "$tmp/test" --exact tests::balance_snapshot_profiles
    if [ "$linux_arrays" = 1 ]; then
        attach_members "$@"
        set -- $loops
        btrfs check --readonly --check-data-csum "$1"
        mount -t btrfs "$1" "$tmp/mount"
        btrfs replace status -1 "$tmp/mount" | grep -q 'finished'
        btrfs scrub start -B -r "$tmp/mount"
        python3 - "$tmp/mount" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
data = bytearray((i * 73 + i // 251 + i // 65536) % 251 for i in range(840 * 1024 + 197))
assert (root / "saved/striped").read_bytes() == data
data[65530:65547] = b"changed on source"
assert (root / "striped").read_bytes() == data
parity = root / "parity-saved/parity-plain"
if parity.exists():
    expected = bytes(255 ^ (i % 251) for i in range(1179648))
    assert parity.read_bytes() == (root / "parity-plain").read_bytes() == expected
plain = root / "unchecked"
if plain.exists():
    assert plain.read_bytes() == bytes(255 ^ (i % 251) for i in range(196608))
PY
        btrfs subvolume snapshot -r "$tmp/mount" "$tmp/mount/linux-copy"
        sha=$(sha256sum "$tmp/mount/striped" | cut -d' ' -f1)
        echo linux > "$tmp/mount/striped"
        printf '%s  %s\n' "$sha" "$tmp/mount/linux-copy/striped" | sha256sum -c -
        umount "$tmp/mount"
        btrfs check --readonly --check-data-csum "$1"
        detach_members
    fi
done
for features in quota quota,^no-holes squota; do
    img="$tmp/reserve-$features.img"
    truncate -s 256M "$img"
    mkfs.btrfs -q -O "$features" "$img"
    BTRFS_TEST_IMAGE="$img" "$tmp/test" --exact tests::fallocate_and_snapshots
    btrfs check --readonly --check-data-csum "$img"
    btrfs check --readonly -Q "$img"
done
