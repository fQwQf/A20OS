#!/usr/bin/env bash
# Resource-capped Docker runner for A20OS evolution builds, gates, and benchmarks.
#
# Host safety policy:
#   Container CPU/RAM/swap/PID/OOM limits protect the host workstation from OOM
#   or desktop freezes. They are strictly runner-level caps and NEVER modify
#   A20OS kernel/subsystem hyperparameters.
#
# Usage:
#   tools/evo/docker-run.sh [--target multi|x86_64|aarch64|riscv|base] [--kvm] [--net none|bridge] [--root] -- <cmd...>
#   tools/evo/docker-run.sh --setup-check
#   tools/evo/docker-run.sh --pull [--target multi]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

IMAGE_REPO="${A20_DOCKER_REPO:-ghcr.io/fqwqf/a20os-buildenv}"
TARGET="${A20_DOCKER_TARGET:-multi}"
USE_KVM=0
NET_MODE="${A20_DOCKER_NET:-none}"
AS_ROOT=0
ACTION="run"

# Safe defaults for an 8-thread / 15 GiB RAM workstation (overridable by caller).
CPUS="${A20_DOCKER_CPUS:-4}"
MEMORY="${A20_DOCKER_MEM:-6g}"
MEMORY_SWAP="${A20_DOCKER_MEM_SWAP:-8g}"
PIDS_LIMIT="${A20_DOCKER_PIDS:-2048}"
OOM_SCORE_ADJ="${A20_DOCKER_OOM_SCORE_ADJ:-500}"
BUILD_JOBS="${A20_BUILD_JOBS:-3}"

usage() {
    sed -n '2,15p' "$0"
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target)
            TARGET="$2"
            shift 2
            ;;
        --image)
            IMAGE_OVERRIDE="$2"
            shift 2
            ;;
        --kvm)
            USE_KVM=1
            shift
            ;;
        --net)
            NET_MODE="$2"
            shift 2
            ;;
        --root)
            AS_ROOT=1
            shift
            ;;
        --setup-check)
            ACTION="check"
            shift
            ;;
        --pull)
            ACTION="pull"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            break
            ;;
        *)
            break
            ;;
    esac
done

resolve_image() {
    if [[ -n "${IMAGE_OVERRIDE:-}" ]]; then
        printf '%s' "${IMAGE_OVERRIDE}"
    elif [[ "${TARGET}" == "multi" ]] && docker image inspect "a20os-evo-buildenv:local" >/dev/null 2>&1; then
        printf '%s' "a20os-evo-buildenv:local"
    elif [[ "${TARGET}" == "multi" ]]; then
        printf '%s:latest' "${IMAGE_REPO}"
    else
        printf '%s:%s' "${IMAGE_REPO}" "${TARGET}"
    fi
}

IMAGE="$(resolve_image)"

ensure_docker() {
    if ! command -v docker >/dev/null 2>&1; then
        echo "ERROR: docker CLI not found on PATH." >&2
        exit 127
    fi
    if ! docker info >/dev/null 2>&1; then
        echo "ERROR: cannot talk to Docker daemon (is docker.service running and is $USER in the docker group?)." >&2
        exit 126
    fi
}

if [[ "${ACTION}" == "pull" ]]; then
    ensure_docker
    echo "[evo-docker] Pulling ${IMAGE}..."
    docker pull "${IMAGE}"
    exit 0
fi

if [[ "${ACTION}" == "check" ]]; then
    ensure_docker
    echo "[evo-docker] Docker version: $(docker --version)"
    echo "[evo-docker] Target image:   ${IMAGE}"
    if docker image inspect "${IMAGE}" >/dev/null 2>&1; then
        echo "[evo-docker] Image present:  YES"
    else
        echo "[evo-docker] Image present:  NO (run: $0 --pull --target ${TARGET})"
        exit 2
    fi
    if [[ -r /dev/kvm && -w /dev/kvm ]]; then
        echo "[evo-docker] Host /dev/kvm:  RW available"
    else
        echo "[evo-docker] Host /dev/kvm:  unavailable (TCG only)"
    fi
    echo "[evo-docker] Safety limits:  cpus=${CPUS} mem=${MEMORY} swap=${MEMORY_SWAP} pids=${PIDS_LIMIT} oom_adj=${OOM_SCORE_ADJ} jobs=${BUILD_JOBS}"
    exec "$0" --target "${TARGET}" -- sh -c 'uname -m && gcc --version | head -n1 && clang-19 --version | head -n1 && rustc --version && make --version | head -n1 && qemu-system-x86_64 --version | head -n1'
fi

if [[ $# -eq 0 ]]; then
    echo "ERROR: no command specified." >&2
    usage >&2
    exit 2
fi

ensure_docker

CACHE_ROOT="${A20_DOCKER_CACHE_ROOT:-${HOME}/.cache/a20os-evo-docker}"
HOME_IN_CONTAINER="${CACHE_ROOT}/home"
CCACHE_IN_HOST="${REPO_ROOT}/build/cache/ccache"
RUST_CORE_IN_HOST="${CACHE_ROOT}/rust-target-core"
mkdir -p "${HOME_IN_CONTAINER}" "${CCACHE_IN_HOST}" "${RUST_CORE_IN_HOST}"

DOCKER_ARGS=(
    run --rm --init
    --cpus="${CPUS}"
    --memory="${MEMORY}"
    --memory-swap="${MEMORY_SWAP}"
    --pids-limit="${PIDS_LIMIT}"
    --oom-score-adj="${OOM_SCORE_ADJ}"
    --network="${NET_MODE}"
    -v "${REPO_ROOT}:/src"
    -v "${HOME_IN_CONTAINER}:/tmp/a20-home"
    -v "${RUST_CORE_IN_HOST}:/tmp/a20-rust-core"
    -w /src
    -e HOME=/tmp/a20-home
    -e CARGO_HOME=/tmp/a20-home/.cargo
    -e LC_ALL=C
    -e BSD_CLANG=clang-19
    -e CCACHE_DIR=/src/build/cache/ccache
    -e RUST_AARCH64_CORE_CACHE_ROOT=/tmp/a20-rust-core
    -e A20_BUILD_JOBS="${BUILD_JOBS}"
)

if [[ "${AS_ROOT}" -eq 0 ]]; then
    DOCKER_ARGS+=(--user "$(id -u):$(id -g)")
fi

if [[ "${USE_KVM}" -eq 1 ]]; then
    if [[ -r /dev/kvm && -w /dev/kvm ]]; then
        KVM_GID="$(stat -c '%g' /dev/kvm)"
        DOCKER_ARGS+=(--device /dev/kvm:/dev/kvm --group-add "${KVM_GID}")
    else
        echo "WARN: --kvm requested but /dev/kvm is not RW accessible; running without KVM." >&2
    fi
fi

# Lower host scheduling priority so builds/tests never starve interactive desktop use.
PREFIX=()
if command -v ionice >/dev/null 2>&1; then
    PREFIX+=(ionice -c 2 -n 7)
fi
if command -v nice >/dev/null 2>&1; then
    PREFIX+=(nice -n 10)
fi

exec "${PREFIX[@]}" docker "${DOCKER_ARGS[@]}" "${IMAGE}" "$@"
