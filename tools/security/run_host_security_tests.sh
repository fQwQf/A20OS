#!/bin/sh
# Unified host-side security test entry.
#
# Every security policy module in this tree has a host test that runs without
# QEMU, a cross compiler or a booted kernel.  They were previously scattered
# across prose ("build it with cc ...") and one keyring script.  This wrapper
# is the single entry `make check-security-host` calls, so a policy change has
# one obvious place to prove itself.
#
# C overrides: CC, CFLAGS.  Rust override: RUSTC.  Output: A20_SECURITY_HOST_OUT
# (default build/security-host).
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=${A20_SECURITY_HOST_OUT:-"$root/build/security-host"}
cc=${CC:-cc}
rustc=${RUSTC:-rustc}
python=${PYTHON:-python3}
cflags=${CFLAGS:--std=gnu11 -O2 -Wall -Wextra -Werror}

mkdir -p "$out"
cd "$root"

echo "SECURITY_HOST: C DAC policy"
# shellcheck disable=SC2086
$cc $cflags -I kernel/include kernel/security/dac.c \
    user/tests/test_dac_host.c -o "$out/dac-host"
"$out/dac-host"

echo "SECURITY_HOST: C authentication policy"
# shellcheck disable=SC2086
$cc $cflags -I user/lib user/tests/test_auth_host.c \
    user/lib/a20auth/auth.c -lcrypt -o "$out/auth-host"
"$out/auth-host"

echo "SECURITY_HOST: C service manifest policy"
# shellcheck disable=SC2086
$cc $cflags -I user/svc user/tests/test_svcmgr_manifest_host.c \
    user/svc/svcmgr_manifest_parse.c -o "$out/svcmgr-manifest-host"
"$out/svcmgr-manifest-host"

echo "SECURITY_HOST: C file-capability decoder"
# shellcheck disable=SC2086
$cc $cflags -I kernel/include kernel/security/file_caps_parse.c \
    user/tests/test_file_caps_host.c -o "$out/file-caps-host"
"$out/file-caps-host"

echo "SECURITY_HOST: C MLS clearance ceiling"
# shellcheck disable=SC2086
$cc $cflags -I kernel/include user/tests/test_mls_ceiling_host.c \
    -o "$out/mls-ceiling-host"
"$out/mls-ceiling-host"

echo "SECURITY_HOST: C Biba integrity"
# shellcheck disable=SC2086
$cc $cflags -I kernel/include user/tests/test_biba_host.c \
    -o "$out/biba-integrity-host"
"$out/biba-integrity-host"

echo "SECURITY_HOST: C namespace proxy bundle"
# nsproxy/netns are compiled against the real task/vfs headers, which pull in
# the architecture IRQ helpers.  Select the matching host arch header and swap
# out the privileged IRQ save/disable helper with arch_local_irq_save().
case "$(uname -m)" in
    x86_64|amd64) nsproxy_arch="-DARCH_HAS_LOCAL_IRQ_SAVE=1 -DCONFIG_NR_CPUS=1 -I kernel/arch/x86_64/include" ;;
    aarch64|arm64) nsproxy_arch="-DARCH_HAS_LOCAL_IRQ_SAVE=1 -DCONFIG_NR_CPUS=1 -I kernel/arch/aarch64/include" ;;
    *) echo "SECURITY_HOST: unsupported host arch $(uname -m) for nsproxy/netns tests" >&2; exit 1 ;;
esac
# shellcheck disable=SC2086
$cc $cflags -fno-builtin $nsproxy_arch -I kernel/include \
    user/tests/test_nsproxy_host.c kernel/proc/nsproxy.c \
    -o "$out/nsproxy-host"
"$out/nsproxy-host"

echo "SECURITY_HOST: C per-netns interface/route state"
# shellcheck disable=SC2086
$cc $cflags -fno-builtin $nsproxy_arch -I kernel/include \
    user/tests/test_netns_host.c kernel/net/core/netns.c \
    -o "$out/netns-host"
"$out/netns-host"

echo "SECURITY_HOST: Rust ELF credential and exec plan"
"$rustc" --edition=2021 --test kernel/mm/elf_core.rs \
    -o "$out/elf-core-host"
"$out/elf-core-host"

echo "SECURITY_HOST: Rust service manifest supervisor"
"$python" tools/a20idl.py user/svc/a20_services.idl \
    "$out/a20_services_idl.c" --rust-output "$out/a20_services_idl.rs"
A20_IDL_RUST_BINDINGS="$out/a20_services_idl.rs" \
    "$rustc" --test --edition=2021 user/svc/svcmgr.rs \
    -o "$out/svcmgr-host"
# The service manager tests share process-wide mock handles and counters.
"$out/svcmgr-host" --test-threads=1

echo "SECURITY_HOST: Rust credential snapshot policy"
"$rustc" --edition=2021 --test kernel/security/cred_state.rs \
    -o "$out/cred-state-host"
"$out/cred-state-host"

echo "SECURITY_HOST: Rust user-namespace policy"
"$rustc" --edition=2021 --test kernel/security/userns_policy.rs \
    -o "$out/userns-policy-host"
"$out/userns-policy-host"

echo "SECURITY_HOST: Rust Landlock policy"
"$rustc" --edition=2021 --test kernel/security/landlock.rs \
    -o "$out/landlock-host"
"$out/landlock-host"

echo "SECURITY_HOST: Rust seccomp policy"
"$rustc" --edition=2021 --test kernel/security/seccomp.rs \
    -o "$out/seccomp-host"
"$out/seccomp-host"

echo "SECURITY_HOST: Rust envelope policy"
"$rustc" --edition=2021 --test kernel/security/envelope_policy.rs \
    -o "$out/envelope-policy-host"
"$out/envelope-policy-host"

echo "SECURITY_HOST: Rust keyring policy"
P3_BUILD_DIR="$out/keyring" sh tools/security/keyring_host_test.sh

echo "SECURITY_HOST_TESTS: PASS"
