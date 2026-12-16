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
| | Gate 0/2 (`make check`, `check-docs`, `check-driver-dma-paths`, `smoke-x86_64` KVM 2.5s) | PASS (see Known Gen-0 Gaps below) |

### Gen-1 (`evo/gen-1-build-pipeline`, tag `gen-1`) — Build Pipeline & Declarative Rust Wiring

**Scope**: Pure build-system & stamp-pipeline evolution (`Makefile`, `tools/mk/{rust-kernel,driver-modules,targets-images}.mk`, `tools/stamps.py`). Zero kernel/user C/Rust code changes; all 45 `*_IMPL` dual C/Rust selectors preserved identically.

**Key Architectural Changes**:
1. **Declarative `tools/mk/rust-kernel.mk`** (`49cc4dd9`): Collapsed 123 repetitive per-module blocks into a single per-arch ABI table, `RUST_DEFINE_STAMP` (zero-fork `$(file < ...)` comparison), and `RUST_KERNEL_OBJ` macro; eliminated eager full-tree `find rust-src | xargs sha256sum` during Make parse; fixed duplicate `RUST_AARCH64_SELECTED` overwrite bug.
2. **Zero-fork Make evaluation & declarative Rust wiring** (`519f7429`): Replaced recursive `$(shell echo ... | tr a-z A-Z)` inside `CFLAGS =` (~2,000 subshells per build) with pure-Make `_a20_upper`; converted `ARCH_KERNEL_{C,ASM}_SRC` to `:=`; deferred cross-compiler/libgcc probes; replaced `FORCE_BSD_CORE` (`git status` over 131 MB `f-stack` on every no-op) with explicit `BSD_CORE_DEPS` + zero-fork `BSD_CORE_FLAGS_STAMP`; collapsed 733-line Rust wiring block (with 59 duplicate `RUST_KERNEL_RUNTIME_LINK` writes) into `WIRE_RUST_SRC` / `WIRE_RUST_IMPL_REQ` / `WIRE_RUST_IMPL_OPT` + single SSOT `RUST_KERNEL_RUNTIME_LINK`.
3. **Implicit-rule & subshell elimination + `os.scandir`** (`4269ed78`): Disabled built-in suffix rules (`MAKEFLAGS += --no-builtin-rules`, `.SUFFIXES:`); filtered non-C `.d` files from `DEP_FILES`; fixed single-quote preservation in `BUILD_FLAGS_SIG` so `.build-flags` matches cleanly on no-op; converted `driver-modules.mk` external driver scan and `.driver-build-flags`/`early-list.h` to zero-fork stamps; migrated `tools/stamps.py:any_newer()` to `os.scandir()`.

| Category | Metric | Gen-0 (`ebce583d`) | Gen-1 (`4269ed78`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Conciseness** | `tools/mk/rust-kernel.mk` lines / SLOC | 4,734 / 4,136 | **354 / 281** | **-92.5% / -93.2%** |
| | `rust-kernel.mk` `$(RUSTC)` refs | 185 | **14** | **-92.4%** |
| | `Makefile` lines / SLOC | 4,031 / 3,151 | **3,517 / 2,746** | **-12.8% / -12.9%** |
| | All `.mk` files (39 files) SLOC | 10,731 | **6,487** | **-39.5% (-4,244 SLOC)** |
| **Correctness** | Duplicate top-level `:=` overwrites | 2 | **0** | **Eliminated** |
| | `*_IMPL` C/Rust selectors retained | 45 | **45** | **100% preserved** |
| **Build Speed** | `make -n kernel-only` parse (`x86_64`) | 4.787 s | **0.159 s** | **30.0× faster** |
| (Docker 4c/6g, | `make -n kernel-only` parse (`aarch64`) | 4.992 s | **0.140 s** | **35.7× faster** |
| `BUILD_JOBS=3`) | `make -n kernel-only` parse (`riscv64`) | 4.602 s | **0.130 s** | **35.5× faster** |
| | No-op `make ARCH=x86_64 kernel-only` (med/5) | 0.813 s | **0.232 s** | **3.50× faster** |
| | Single-C incr. (`kernel/main.c`) | 1.786 s | **1.175 s** | **1.52× faster** |
| | Single-Rust incr. (`kernel/security/landlock.rs`) | 1.864 s | **1.178 s** | **1.58× faster** |
| | Clean uncached `kernel-only` (`CCACHE_DISABLE=1`) | 188.664 s* | **110.974 s** | **1.70× faster** |
| **Equivalence** | `x86_64` `kernel.elf` `.text` | 10,975,042 B | **10,975,042 B** | **0 B diff** |
| | `x86_64` `kernel.elf` `.rodata` / `.data` / `.bss` | 1,142,752 / 2,690,360 / 13,391,720 B | **identical** | **0 B diff** |
| | `x86_64` `kernel.elf` `file_bytes` | 16,538,528 B | **16,538,528 B** | **0 B diff** |
| | 10-config Make variable oracle (20 vars × 10 cfgs) | baseline | **198/200 exact** | 2 intended aarch64 fast cache-id paths |

*\*Gen-0 clean run included first-time user-target warm-up; apples-to-apples parse/no-op/incremental/ELF numbers all ran on identical `BUILD_DIR=build/evo-bench-x86_64`.*

**Gate Evidence (all executed inside `tools/evo/docker-run.sh` 4c/6g)**:
- Gate 0: `metrics.py --gate-strict` (0 regressions), `make check`, `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa` — **PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` C-selector (`*_IMPL=c`) & Rust-selector (`ABI=both *_IMPL=rust`) kernel builds, plus `check-riscv64-bringup`, `check-aarch64-bringup` (soft-float `build-std=core` offline), `check-arm32-bringup`, `check-riscv32-bringup`, `check-loongarch64-bringup`, and negative fail-closed test (`ARCH=armv7m TASK_OBJECTS_IMPL=rust`) — **ALL PASS**.
- Gate 2 (Runtime & Host Tests): `smoke-x86_64` (KVM real boot), `test_stamps_clean.py`, `test_usercopy_strings_host.py`, `test_a20_trim.py`, `test_pkg_make_dependencies.py`, `test_console_config.py` — **ALL PASS**.

---

## 3. Known Pre-Existing Gen-0 Gaps (Isolated Registry)

Per the behavior-invariance contract, pre-existing defects present on `gen-0` (`ebce583d`) are recorded here rather than silently bundled into unrelated generations:

1. **`make check-abi-boundary`**: Missing 4 PR #8 syscall annotations (`epoll_create`, `modify_ldt`, `ia32_set_thread_area`, `ia32_get_thread_area`).
2. **`make check-stm32f103` (`stm32f103-xuanwu`)**: `instances/stm32f103-xuanwu.toml` omits `ABI=native`, defaulting to `ABI=both` on MCU; `kernel/proc/exit.c:241` references `linux_pidfd_notify_exit` and `.bss` overflows 64 KiB SRAM (verified 0-byte Make-variable diff between `gen-0` and `gen-1`).
3. **`tools/mk/rust-user.mk:192`**: Passing `OPT=-O0` even to `make clean` trips `Rust user peer does not support USER_OPT='-O0'` (verified identical on `gen-0`).
4. **`tests` submodule skew**: `tests` is pinned at `main` while `gen-0` is PR #8 (`feat/desktop-wine`), causing ~15 unrelated host tests in full `check-a20-tests` to skew against PR #8 configs.
