# A20OS Generational Evolution Ledger

## 0. Evolution Contract & Hard Constraints

- **Immutable Anchor (`Gen-0`)**: tag `gen-0` -> `ebce583d6c073083c8eb8bb662e7270803cefd31` (`feat/desktop-wine`).
- **Evolution Mainline**: branch `evo/main`; each generation develops on `evo/gen-N-<topic>` and promotes via fast-forward / clean merge + annotated tag `gen-N` only after passing all required gates.
- **Behavior Invariance (Veto Rule)**: External contracts (Linux/Native ABI, UAPI/DRM wire layout, syscall return/errno semantics, persistence formats, security invariants, concurrency/cancellation/reaping semantics) MUST remain unchanged. The only allowable behavioral delta is **speed**. Genuine Gen-0 bugs discovered along the way are registered separately and isolated from refactor/perf commits.
- **Dual C + Rust Retention**: Keep all C/Rust `*_IMPL` dual implementations intact; both C and Rust paths are first-class iteration targets.
- **No Host Overfitting**: OS kernel/subsystem hyperparameters (cache sizes, scheduler quanta, slab/PCP sizing, queue depths, timeouts) MUST remain hardware-general and principled — never tuned specifically for the local workstation. Host resource caps live exclusively in `tools/evo/docker-run.sh`.
- **Pareto Strict Improvement**: Every `Gen-N` must strictly improve over `Gen-(N-1)` (and hold non-regression against `Gen-0`) across complexity, performance, conciseness, readability, and architectural rationality — never trading maintainability blowup for marginal speedups or vice versa.

## 1. Docker Host-Safety & Gating Protocol

- **Container Runner**: `tools/evo/docker-run.sh` wraps `ghcr.io/fqwqf/a20os-buildenv:latest` (and per-arch tags) with conservative host caps (`--cpus=4 --memory=6g --memory-swap=8g --pids-limit=2048 --oom-score-adj=500`, `nice -n 10`, `ionice -c 2 -n 7`, default `A20_BUILD_JOBS=3`) plus optional `--kvm` passthrough.
- **Gate 0 (Static & Structural, every commit)**:
  - `make check-manifests check-honesty-policy check-driver-dma-paths check-x86-drvmod-isa check-docs check-abi-boundary check-drm-abi`
  - `python3 tools/evo/metrics.py --working-tree --out build/cand-static.json && python3 tools/evo/metrics.py --compare tools/evo/baselines/gen-<N-1>-static.json build/cand-static.json --gate-strict`
- **Gate 1 (Build Matrix & Footprint)**:
  - Daily per-commit: `x86_64` + `aarch64` + `riscv64` kernel/user + host tests.
  - Promotion to `gen-N`: full `check-build-matrix`, MCU budget checks (`check-stm32f103`), ELF section size diff (`.text/.rodata/.data/.bss`), and clean/incremental/no-op build timings.
- **Gate 2 (Behavior Equivalence)**:
  - Host: `make test`, `make check-security-host`, `make check-integration-host` / `make full-host-tests`.
  - QEMU/KVM: subsystem `smoke-*` suites + stress + Wine/Desktop/Venus/ntsync regressions (zero tolerance for post-PASS panic/fatal/lockup/leak/SKIP/TIMEOUT).
- **Gate 3 (Paired Performance Non-Regression & Gain)**:
  - Interleaved paired runs (`Gen-(N-1)` vs `Gen-N`, plus periodic `Gen-0` anchor checks) via `tools/bench/a20-perf-diff.py` & `summarize-benchmark-pairs.py`; zero default regression allowance.

---

## 2. Generation Records

### Gen-0 (`ebce583d6c07`, tag `gen-0`) — Baseline Snapshot

Captured via `python3 tools/evo/metrics.py --ref gen-0 --out tools/evo/baselines/gen-0-static.json`.

| Category | Metric | Gen-0 Value |
| :--- | :--- | ---: |
| **Build System** | `Makefile` lines / SLOC | 4,031 / 3,151 |
| | `tools/mk/rust-kernel.mk` lines / SLOC | 4,734 / 4,136 |
| | `rust-kernel.mk` `$(RUSTC)` refs / `define` macros | 185 / 1 |
| | All `.mk` files (39 files) lines / SLOC | 13,624 / 10,731 |
| | Duplicate unconditional top-level `:=` overwrites | 2 (`RUST_KERNEL_RUNTIME_LINK`, `RUST_AARCH64_SELECTED`) |
| | `*_IMPL` C/Rust selector count (retained) | 45 |
| **Kernel (excl. external)** | Source files (`.c` / `.h` / `.rs` / `.S`) | 2,019 (881 / 921 / 169 / 48) |
| | Effective SLOC | 450,272 |
| | Files > 1,000 SLOC / > 2,000 SLOC | 90 / 13 |
| | Functions total / > 100 SLOC / CC > 25 | 18,513 / 272 / 542 |
| | Max function SLOC | 586 (`kernel/drvmod/loader.c:drvmod_load_locked@L341`) |
| | Max function cyclomatic complexity | 280 (`kernel/fs/sysfs.c:sysfs_lookup@L735`) |
| | Max brace nesting depth | 13 |
| | C↔Rust FFI `extern "C" fn` / `#[no_mangle]` | 2,337 / 1,878 |
| **Tools** | Python files / SLOC / files > 500 SLOC | 171 / 31,326 / 12 |
| **Build & Gates (Docker 4c/6g)** | `make -n kernel-only` parse (`x86_64` / `aarch64` / `riscv64`) | 4.73 s / 5.01 s / 4.55 s |
| | No-op `make ARCH=x86_64 kernel-only` (median of 5) | 0.826 s |
| | Single-C (`kernel/main.c`) / Single-Rust (`landlock.rs`) incr. rebuild | 1.786 s / 1.864 s |
| | `x86_64` `kernel.elf` `.text` / `.rodata` / `.data` / `.bss` | 10,975,042 / 1,142,752 / 2,690,360 / 13,391,720 B |
| | Gate 0/2 (`make check`, `check-docs`, `check-driver-dma-paths`, `smoke-x86_64` KVM 2.5s) | PASS (known Gen-0 pre-existing gap: `check-abi-boundary` missing 4 PR #8 annotations) |
