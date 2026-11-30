#!/bin/sh
set -eu

root=$(git rev-parse --show-toplevel)
# The shared lease is optional external build tooling.  In a linked worktree
# `.git` is a file, so resolve through the common dir rather than `$root/.git`.
common=$(git rev-parse --path-format=absolute --git-common-dir)
out=${P3_BUILD_DIR:-$root/build/keyring-host}
mkdir -p "$out/host" "$out/tmp"
lease="$common/parallel-rewrite/run-build.sh"
if [ -x "$lease" ]; then
    TMPDIR="$out/tmp" "$lease" build-2 \
        rustc --edition=2021 --test "$root/kernel/security/keyring.rs" \
        -o "$out/host/keyring-tests"
else
    TMPDIR="$out/tmp" rustc --edition=2021 --test \
        "$root/kernel/security/keyring.rs" -o "$out/host/keyring-tests"
fi
"$out/host/keyring-tests"
