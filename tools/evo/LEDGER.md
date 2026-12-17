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

### Gen-2 (`evo/gen-2-kernel-hotpaths`, tag `gen-2`) — Kernel Hot-Paths, Driver `-O2`, & Top Monolith Refactors

**Scope**: Runtime kernel hot-path optimization & structural complexity reduction across driver modules (`tools/mk/driver-modules.mk`, `kernel/drvmod/loader.c`), virtual memory (`kernel/mm/{vma,munmap,fault,vm_internal.h}`), VFS (`kernel/fs/vfs/{dcache.c,dcache_state.rs,stat_perm.c,mount_ops.c}`), FAT32 (`kernel/fs/diskfs/fat32/{fat32_vn,fat32_file}.c`), and sysfs (`kernel/fs/sysfs.c`), plus KVM runtime profiler/interleaved A/B harness (`tools/evo/bench_runtime.py`). All 45 `*_IMPL` C/Rust selectors preserved identically.

**Key Architectural & Performance Changes**:
1. **Driver module `-O2` codegen** (`42e26a9b`): Enabled `-O2 -fno-reorder-blocks-and-partition -fno-builtin` in `DRVMOD_CFLAGS` across all 28 `.a20drv` kernel driver modules (previously `-O0`), shrinking `virtio-blk.a20drv` by -22.5% (45,696 → 35,416 B) while passing `check-x86-drvmod-isa` (zero FP/SIMD).
2. **Incremental VMA `seg_index` & hint locality** (`c3bb475c`, `eacae03a`): Added `mm_seg_index_grow_in_place()`, `mm_seg_index_insert_at()`, and `mm_seg_index_insert_after()` for VMA insert/split/middle-cut; preserved `seg_index_hint` across removals and alternate hits; deduplicated rebuild growth and slot lookup.
3. **File-fault & FAT32 I/O hot-path** (`4799f7a3`, `cfd88f19`, `ad732b68`): Enabled resident-only non-exec fault-around (`create=0`, zero cold I/O amplification) while preserving single-page executable pin contracts; skipped redundant `arch_tlb_flush_local()` (`mov %cr3` VM-exit) on `x86_64` `0 -> V` file-fault PTE installs (Intel SDM Vol. 3A §4.10.2.3); zeroed only the unread tail `[r, len)` in `fat32_vn_readpage()`; switched contiguous FAT32 cluster runs to `bcache_read_bytes_batch()`.
4. **VFS `time_meta` O(K_mnt) mount drop & low-contention `dcache` (C + Rust)** (`6c6c5d97`, `eacae03a`, `a9ddd8d8`): Added intrusive per-mount hash chains (`g_time_meta_mnt_hash[64]`) and splitmix64 avalanche hashing in `stat_perm.c` (eliminating 2,048-bucket scans on `umount`); added bucket-lock-only duplicate fast-path in `vfs_dcache_insert()`, `g_dcache_live_count` early exit & empty-group skip under `g_dcache_lock` in `vfs_dcache_invalidate_all()`, and improved `a20_dcache_hash_key` avalanche mixing in Rust (`kernel/fs/vfs/dcache_state.rs`).
5. **Top-2 kernel monolith refactors** (`5dde99a4`, `b464de78`):
   - `kernel/fs/sysfs.c`: Data-driven `g_sysfs_node_desc[]` + unified `sysfs_emit_dirent()` + lazy `sysfs_gpu_names()` + fixed `gpu_pub` refcount leak (`sysfs_lookup` CC **280 → 21**, file max CC **280 → 24**, functions >100 SLOC **3 → 0**, functions CC>25 **4 → 0**, verified **0 diff across 161 lines** of `/sys` tree/symlinks/values).
   - `kernel/drvmod/loader.c`: Split #1 longest kernel function `drvmod_load_locked` (**586 → 79 SLOC**, CC **191 → 23**) into staged pipeline helpers with unified `drvmod_ctx_cleanup()`, eliminating 32 duplicated error-cleanup blocks and dropping `loader.c` below 1,000 SLOC (0 functions >100 SLOC, 0 functions CC>25).

| Category | Metric | Gen-1 (`44b43eff` / `41edbed0`*) | Gen-2 (`e7e893ce`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Complexity** | `kernel.sloc` | 450,272 | **450,261** | **-11 (BETTER)** |
| (Strict Static | `kernel.files_over_1000_sloc` | 90 | **89** | **-1 (BETTER)** |
| Gate vs `gen-1`) | `kernel.fn_over_100_sloc` | 272 | **268** | **-4 (BETTER)** |
| | `kernel.fn_cc_over_25` | 542 | **536** | **-6 (BETTER)** |
| | `kernel.max_fn_sloc` | 586 (`drvmod_load_locked`) | **500** | **-86 (-14.7%)** |
| | `kernel.max_fn_cc` | 280 (`sysfs_lookup`) | **243** | **-37 (-13.2%)** |
| | `build.impl_selector_count` | 45 | **45** | **100% preserved** |
| **Footprint** | `x86_64` `kernel.elf` `.text` (`CONFIG_UBSAN=0`) | 5,583,106 B | **5,579,010 B** | **-4,096 B (-0.07%)** |
| | `x86_64` `kernel.elf` `.rodata` / `.data` | 1,031,592 / 118,152 B | **1,008,448 / 118,152 B** | **-23,144 B (-2.24%) / 0 B** |
| | `x86_64` `kernel.elf` `.bss` / `file_bytes` | 13,522,792 / 8,385,264 B | **13,588,328 / 8,362,184 B** | **+64 KiB / -23,080 B (-0.28%)** |
| | `virtio-blk.a20drv` (`-O0` → `-O2`) | 45,696 B | **35,416 B** | **-10,280 B (-22.5%)** |
| **KVM Runtime** | `exec_bench` wall / `exec_best_median` | 0.570 s / 1,155.7 µs | **0.418 s / 856.4 µs** | **1.37× / 1.35× faster** |
| (Paired `A,B,B,A×2`, | `vfs_bench` wall / `mount_umount` p50 | 0.146 s / 31.5 µs | **0.114 s / 17.4 µs** | **1.28× / 1.81× faster** |
| `SMP=4`, | `vfs_bench` `create` / `read` / `stat` mean | 41.0 / 26.4 / 7.42 µs | **26.4 / 16.9 / 5.90 µs** | **1.55× / 1.56× / 1.26×** |
| `CONFIG_UBSAN=0`, | `mm_bench` wall / `virtio_blk_wait_ticks` | 0.085 s / 964.7k | **0.074 s / 514.0k** | **1.14× / -47%** |
| 64/64 PASS) | `procfs_stress` wall / `virtio_blk_wait_ticks` | 0.126 s / 4.75M | **0.105 s / 2.20M** | **1.20× / -54%** |
| | `vfs_bench` `vfs_time_meta_probes` | 34,764 | **6,374** | **-81.7% (5.45× fewer)** |
| | `vfs_concurrency` `dcache` cont / wait_ticks | 672 / 9,106 | **104 / 1,360** | **-84.5% / 6.69× less wait** |
| | `vma_lookup_steps` (`vfs_bench` / `mm_stress` / `futex`) | 62,057 / 134,819 / 21,350 | **38,695 / 107,270 / 12,532** | **-37.6% / -20.4% / -41.3%** |
| | `SMP=4` KVM boot (isolated Gen-0 fixes vs raw `gen-1`) | 62–152 s+ (deadlock) | **~2.8 s** | **22×–54× faster** |

*\*Runtime A/B baseline `A` (`build/evo-ab-g1`) is built at `41edbed0` (`gen-1` + the first 2 isolated Gen-0 boot/MSI-X bugfixes) so `A` boots in ~2.8 s without deadlock and measures Gen-2's kernel optimizations honestly. Saved at `tools/evo/baselines/gen-2-runtime-compare-x86_64.json`.*

**Gate Evidence (all executed inside `tools/evo/docker-run.sh` 4c/6g)**:
- Gate 0: `metrics.py --gate-strict` (0 regressions vs `gen-1`), `make check` (136 instances, 43 driver components, all host C/Rust suites), `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa` (28 `ET_REL` modules), `rustc --test kernel/fs/vfs/dcache_state.rs` (6/6) — **ALL PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` `VMA_IMPL=rust` + `VMA_IMPL=c` (`CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`), plus `check-{aarch64,riscv64,arm32,riscv32,loongarch64}-bringup` — **ALL PASS**.
- Gate 2 (Behavior Equivalence): `smoke-x86_64` (2.5s), full 8-workload `CONFIG_UBSAN=1` KVM suite (zero UBSAN/panic), 161-line `/sys` tree/symlink/value + `/proc/modules` + `/proc/drivers` diff vs `gen-1` (**0 differences**), `vfs_concurrency` 20/20 consecutive stress PASS — **ALL PASS**.
- Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`) — **64/64 PASS**.

---

### `gen-3` (Branch `evo/main` — Scheduler `park_lock`, `FRAME_F_PAGECACHE`, MM `fork`/`destroy`/Demand-Fault, & Monolith Refactors)

- **Scope** (4 atomic commits on `evo/gen-3-sched-mm-procfs`, merged fast-forward into `evo/main`):
  1. **Scheduler `park_lock` & `proc_task_may_access` hot-paths + `proc_sched_set` refactor** (`e9f6ca3e`): Eliminated the two redundant consecutive `sched_try_keep_current()` `park_lock` re-acquires in `sched()` (cutting empty-pick `park_lock` round-trips 3 → 1), bypassed `idle->park_lock` on empty/idle picks, added unlocked `g_cpu_switching_out[cpu]` fast-check in `proc_switch_out_finish_pending()` and `proc_switch_complete()`, added lock-free same-thread-group fast path in `proc_task_may_access()`, and decomposed `proc_sched_set()` (247 SLOC / CC 113 → 62 SLOC / CC ≤ 20).
  2. **`FRAME_F_PAGECACHE` O(1) frame filter + MM `fork`/`destroy`/`0->V` demand faults + `vm.c` refactor** (`1fcbce68`): Added `FRAME_F_PAGECACHE` (`0x20`) in `frame_meta_t.flags` (zero memory overhead, PCP fast-free preserved), short-circuiting `mm_file_cache_mapping_get()`, `pt_destroy_user_recursive()` O(N_VMA) scans, and `cow.c` fork snapshots for non-page-cache frames; avoided 24+ KiB of redundant `mm_struct_t` / `seg_index[1024]` zeroing/copying in `mm_create()`, `mm_fork_impl()`, and `mm_seg_index_clear()`; populated `child->seg_index[]` inline during `mm_fork` + incremental `vdso_map_mm()` insertion; removed redundant `vma_get`/`vma_put` bounce in `mm_destroy_impl()`; skipped redundant `x86_64` `invlpg` on proven `0->V` demand faults in `handle_demand_fault_locked()`; decomposed `mm_fork_impl()`, `mm_tlb_invalidate_finish()`, and `mm_destroy_impl()` (0 functions >100 SLOC, 0 CC>25 in `vm.c`).
  3. **Top #1 global monolith refactor (`kernel/cluster/udp_selftest.c`)** (`0acc4a7c`): Decomposed `udp_test_main` (**500 → 44 SLOC**, CC **243 → 22**) and extracted `udp_test_call()` / `udp_test_register_export()` (file 0 >100 SLOC, 0 CC>25).
  4. **Procfs monolith refactor (`kernel/fs/procfs/procfs.c`)** (`7cebc5bd`): Decomposed `procfs_fwrite` (**466 → 22 SLOC**, CC **200 → 12**), `procfs_readlink`, `procfs_freaddir`, `procfs_lookup`, `procfs_priv_create`, and `procfs_loginuid_write` (file >100 SLOC **3 → 0**, CC>25 **6 → 0**).

| Category | Metric | Gen-2 (`5fd234bd`) | Gen-3 (`7cebc5bd`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Complexity** | `kernel.sloc` | 450,261 | **450,255** | **-6 (BETTER)** |
| (Strict Static | `kernel.fn_over_100_sloc` | 268 | **261** | **-7 (BETTER)** |
| Gate vs `gen-2`) | `kernel.fn_cc_over_25` | 536 | **523** | **-13 (BETTER)** |
| | `kernel.max_fn_sloc` | 500 (`udp_test_main`) | **467** | **-33 (-6.6%)** |
| | `kernel.max_fn_cc` | 243 (`udp_test_main`) | **208** | **-35 (-14.4%)** |
| | `build.impl_selector_count` | 45 | **45** | **100% preserved** |
| **Footprint** | `x86_64` `kernel.elf` `file_bytes` / `.data` | 8,625,048 / 118,152 B | **8,623,808 / 116,680 B** | **-1,240 B / -1,472 B** |
| **KVM Runtime** | `mm_bench` wall | 0.063 s | **0.054 s** | **1.18× faster** |
| (Paired `A,B,B,A×2`, | `exec_bench` wall / `exec_best_median` | 0.342 s / 608.4 µs | **0.301 s / 582.3 µs** | **1.14× / 1.04× faster** |
| `SMP=4`, | `exec_bench` `mm_fork_ticks` (`setup` / `clone`) | 15.75M (2.66M / 11.88M) | **12.28M (1.85M / 9.26M)** | **1.28× (1.44× / 1.28×)** |
| `CONFIG_UBSAN=0`, | `exec_bench` `mm_destroy_ticks` | 38.27M | **26.28M** | **1.46× faster** |
| 64/64 PASS) | `net_stress` wall / `mm_fork_ticks` | 0.096 s / 704.2k | **0.087 s / 482.9k** | **1.11× / 1.46× faster** |
| | `vfs_bench` `park_lock` wait_ticks | 6,288 | **3,012** | **2.09× less wait** |
| | `mm_stress` `park_lock` cont / wait_ticks | 2,212 / 11,068 | **1,791 / 6,918** | **-19% / 1.60× less wait** |
| | `vfs_concurrency` `park_lock` cont / wait_ticks | 1,038 / 7,113 | **916 / 4,720** | **-12% / 1.51× less wait** |
| | `futex_stress` wall / `park_lock` wait_ticks | 0.705 s / 299 | **0.685 s / 20** | **1.03× / 14.6× less wait** |

**Gate Evidence**:
- Gate 0: `metrics.py --gate-strict` vs `gen-2` (0 regressions), `make check`, `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa` (28 `ET_REL` modules) — **ALL PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` `VMA_IMPL=rust` + `VMA_IMPL=c` (`CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`), `check-{aarch64,riscv64,arm32,riscv32,loongarch64}-bringup` — **ALL PASS**.
- Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` KVM suite (7/7 non-known-gap workloads PASS, 0 UBSAN/panic) — **ALL PASS**.
- Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`, saved at `tools/evo/baselines/gen-3-runtime-compare-x86_64.json`) — **64/64 PASS**.

---

### `gen-4` (Branch `evo/main` — Direct DMA Block Storage, Inline Page/Block Cache, Batched FAT32 & Monolith Refactors)

- **Scope** (5 atomic commits on `evo/gen-4-block-storage-and-pagecache`, merged fast-forward into `evo/main`):
  1. **Direct DMA for `.a20drv` block modules, single-lock batching & queue refactor** (`7611553b`): Added `dma_try_direct_buf()` in `kernel/drivers/core/driver_hwapi.c` (validating direct-map identity, physical contiguity, `dma_arch_ready()`, and `dma_get_mask(dev)`) and exported it in `kernel/drvmod/framework.c` so `virtio-blk.a20drv` performs 100% zero-copy direct DMA under `CONFIG_DRIVER_MODULE`; eliminated redundant `virtio_blk_complete_used_locked()` scans when idle/done/unchanged; added single-lock batch window submission+kick; deduplicated `virtio_blk_submit_req()` and decomposed `virtio_blk_wait_req()`; added O(1) `active_count` check and bitmask run-check in `kernel/drivers/block/virtio_blk_core.rs`.
  2. **Inline page/block cache warm paths, batched FAT32 writes & FAT32 `readpages`/`writepages`** (`20cb77e2`): Inlined warm bucket-locked hit/pin/put paths in `kernel/fs/page_cache.c` and `kernel/fs/block_cache.c` (removing hot-path FFI & indirect-callback hops); eliminated redundant hash/lock round-trips in `kernel/fs/page_cache_state.rs` (`a20_pagecache_find_hashed`, merged racer+publish bucket-lock scope); implemented contiguous unzeroed cluster run allocation (`fat32_alloc_clusters_raw` / `fat32_extend_chain_run` with error rollback) + 256 KiB batched writes in `fat32_fwrite_unlocked()`, unlocking `pcache_full_overwrite_skips`; wired `.readpages = fat32_vn_readpage` and `.writepages = fat32_vn_writepage` in `g_fat32_vnode_ops` (unlocking canonical page-cache sharing and fault-around for FAT32 binaries/libs).
  3. **Btrfs ioctl monolith decomposition (global #1 CC)** (`3f43a1bd`): Decomposed `kernel/fs/diskfs/btrfs/btrfs.c` `root_ioctl` (CC **208 → 24**), `scrub_ioctl`, and `clone_files`, slashing global `kernel.max_fn_cc` from 208 to 166.
  4. **MM `fault.c` & `mremap.c` monolith decomposition** (`2ce333c3`): Decomposed `kernel/mm/fault.c` and `kernel/mm/mremap.c` to **0 functions >100 SLOC and 0 functions CC>25**; deduplicated `seg`/`vma` file-fault dispatch and unified shared mapping clone/move loops.
  5. **FAT32 / cache / btrfs deduplication & compaction** (`eba684f7`): Deduplicated FAT32 dirent sync, page/block cache range helpers, and btrfs ioctl helpers, pulling `btrfs.c` back below 2,000 SLOC and `kernel.sloc` net negative (-54).

| Category | Metric | Gen-3 (`12239fe4`) | Gen-4 (`eba684f7`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Complexity** | `kernel.sloc` | 450,255 | **450,201** | **-54 (BETTER)** |
| (Strict Static | `kernel.files_over_2000_sloc` | 13 | **13** | **SAME** |
| Gate vs `gen-3`) | `kernel.fn_over_100_sloc` | 261 | **252** | **-9 (BETTER)** |
| | `kernel.fn_cc_over_25` | 523 | **511** | **-12 (BETTER)** |
| | `kernel.max_fn_cc` | 208 (`btrfs_root_ioctl`) | **166** | **-42 (-20.2%)** |
| | `build.impl_selector_count` | 45 | **45** | **100% preserved** |
| **Footprint** | `x86_64` `kernel.elf` `file_bytes` / `.text` | 8,623,808 / 5,745,602 B | **8,632,184 / 5,751,746 B** | +8,376 B / +6,144 B |
| (`CONFIG_UBSAN=0`) | `x86_64` `kernel.elf` `.rodata` / `.data` / `.bss` | 1,076,336 / 116,680 / 13,592,424 B | **1,076,944 / 116,680 / 13,592,424 B** | +608 B / 0 B / 0 B |
| **KVM Runtime** | `net_stress` wall / `mm_file_faults` | 0.0860 s / 18 | **0.0645 s / 2** | **1.33× faster / 9.0× fewer** |
| (Paired `A,B,B,A×2`, | `mm_stress` wall / `virtio_blk_bounce_bytes` | 0.6755 s / 19,345,408 B | **0.5177 s / 0 B** | **1.31× faster / 100% zero-copy** |
| `SMP=4`, | `mm_stress` `virtio_blk_wait_calls` / `wait_parks` | 2,473 / 2,398 | **310 / 235** | **7.98× / 10.20× fewer** |
| `CONFIG_UBSAN=0`, | `mm_stress` `virtio_blk_used_checks` / `wait_ticks` | 14,545 / 169.55M | **1,024 / 62.27M** | **14.20× / 2.72× lower** |
| 64/64 PASS) | `mm_stress` `pcache_full_overwrite_skips` | 0 | **2,160** | **2,160 read-before-writes skipped** |
| | `vfs_concurrency` wall / `mm_file_faults` | 0.0541 s / 11 | **0.0427 s / 2** | **1.26× faster / 5.5× fewer** |
| | `vfs_bench` wall / `virtio_blk_wait_ticks` | 0.1153 s / 3.11M | **0.1033 s / 1.46M** | **1.12× faster / 2.12× lower** |
| | `exec_bench` wall / `mm_file_faults` | 0.2892 s / 27,060 | **0.2811 s / 10,979** | **1.03× faster / 2.46× fewer** |
| | `futex_stress` / `procfs_stress` / `mm_bench` wall | 0.6866 / 0.1050 / 0.0625 s | **0.6842 / 0.1047 / 0.0629 s** | 1.00× / 1.00× / 0.99× (0 B bounce) |

**Gate Evidence**:
- Gate 0: `metrics.py --gate-strict` vs `gen-3` (0 regressions), `make check`, `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa` (28 `ET_REL` modules), `rustc --edition 2021 --test` on `virtio_blk_core.rs` (9/9), `page_cache_state.rs` (26/26), `block_cache_state.rs` (10/10) — **ALL PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` embedded C-selector (`VIRTIO_BLK_CORE_IMPL=c VMA_IMPL=c`) + default Rust build (`CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`), `check-{aarch64,riscv64,arm32,riscv32,loongarch64}-bringup` — **ALL PASS**.
- Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 workloads PASS, 0 UBSAN/panic) — **ALL PASS**.
- Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`, saved at `tools/evo/baselines/gen-4-runtime-compare-x86_64.json`) — **64/64 PASS** (0 B bounce DMA across all 8 workloads).

---

### `gen-5` — VFS Mount-Table Seqlock, Ramfs O(1) Inodes/Vnode Cache, Lock-Free IPC/FD Fast Paths & Monolith Decomposition
- **Tag**: `gen-5` (`evo/main`, `evo/gen-5-vfs-path-fd-epoll-futex`)
- **Theme**: Eliminate global `g_mntns_lock`, `ramfs` O(N) inode scans, and empty-table spinlock acquires on every `open`/`close`/`stat`/`rename`/`futex` hot path, while decomposing top VFS/FS/native-ABI monoliths (including global #1 CC `sys_a20_handle_control`).
- **Key Changes** (4 commits):
  1. **VFS lock-free mntns seqlock, atomic mutation/vfile counters, fast dcache/DAC/walk/rename** (`09f54327`): Packed `mutation_count` + `fileop_count` + `FILEOPS_CLOSED` in `mntns_lifecycle.rs` `AtomicU32` (lock-free `mntns_mutation_enter`/`leave`), added per-namespace `table_seq` seqlock in `mount.c`/`mount_state.rs` and lock-free CAS `vfs_mount_vfile_get`/`put`, lock-free empty-bucket check in `dcache.c`, POSIX all-3-class DAC fast path in `stat_perm.c`, canonical-root fast path in `path_walk_state.rs`, and single-parent fast path in `mutate_state.rs` `a20_vfs_rename_flags`.
  2. **Ramfs O(1) data structures & lock-free stat** (`9c6dcda9`): Replaced O(N) 4,096-entry scans in `kernel/fs/ramfs.c` with 1,024-bucket intrusive inode hash table `g_inum_hash[]`, O(1) intrusive free list `g_inode_free_head`, inline `inode->cached_vn`, hashed directory slots `name_hash`, and lock-free atomic `ramfs_vnode_stat()`.
  3. **O(1) doubly-linked vfile registry & lock-free empty fast paths** (`cc0be81a`): Doubly-linked `g_vfile_registry` for O(1) unlink in `vfile_free()`, lock-free empty early exit in `fs_locks_release_file()`, `a20_event_*`, `fdtable_notify_replaced_slot()`, self-lookup fast path in `fdtable_lookup_file()`, and lock-free empty-bucket skip in `futex_collect_below()`/`a20_futex_requeue_matching()`.
  4. **Monolith decomposition & table-driven compaction** (`8b605bf4`): Decomposed global #1 CC `sys_a20_handle_control` (CC **166 → 22**) and table-drove `terminal_{to,from}_native`/`a20_native_vfs_result` (`sys_native_fs.c` → 0 >100 SLOC / 0 CC>25), table-drove `cgroupfs.c` (→ 0 >100 SLOC / 0 CC>25, <1,000 SLOC), refactored `devfs.c` (`devfs_dir_readdir`, `devfs_open_node`, `devfs_lookup`, `devfs_stat`, pulling `devfs.c` below 2,000 SLOC), `vfs/file.c` (below 1,000 SLOC), `vfs.c` (`vfs_fcntl_vfile`), `eventpoll.c` (`eventpoll_ctl`, `eventpoll_wait`), and `fdtable.c` (`fdtable_dup_to_common` → 0 >100 SLOC / 0 CC>25).

| Category | Metric | Gen-4 (`eba684f7`) | Gen-5 (`8b605bf4`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Complexity** | `kernel.sloc` | 450,201 | **450,195** | **-6 (BETTER)** |
| (Strict Static | `kernel.files_over_1000_sloc` | 89 | **87** | **-2 (BETTER)** |
| Gate vs `gen-4`) | `kernel.files_over_2000_sloc` | 13 | **12** | **-1 (BETTER)** |
| | `kernel.fn_over_100_sloc` | 252 | **240** | **-12 (BETTER)** |
| | `kernel.fn_cc_over_25` | 511 | **498** | **-13 (BETTER)** |
| | `kernel.max_fn_cc` | 166 (`sys_a20_handle_control`) | **138** | **-28 (-16.9%)** |
| | `kernel.ffi_extern_c_fns` | 2,337 | **2,336** | **-1 (BETTER)** |
| | `build.impl_selector_count` | 45 | **45** | **100% preserved** |
| **Footprint** | `x86_64` `kernel.elf` `file_bytes` / `.text` | 8,632,184 / 5,751,746 B | **8,624,624 / 5,745,666 B** | **-7,560 B / -6,080 B** |
| (`CONFIG_UBSAN=0`) | `x86_64` `kernel.elf` `.rodata` / `.data` / `.bss` | 1,076,944 / 116,680 / 13,592,424 B | **1,076,608 / 116,808 / 13,694,824 B** | -336 B / +128 B / +102,400 B |
| **KVM Runtime** | `vfs_bench` wall / `elapsed_ticks` | 0.124 s / 128.53M | **0.105 s / 108.09M** | **1.19× faster** |
| (Paired `A,B,B,A×2`, | `vfs_bench` `vfs_rename_pair` / `syscall_276` | 24.83 µs / 37.54M | **13.50 µs / 16.82M** | **1.84× / 2.23× faster** |
| `SMP=4`, | `vfs_bench` `vfs_mixed` / `vfs_unlink` / `mount_umount` | 8.81 / 5.04 / 31.45 µs | **4.75 / 4.54 / 28.64 µs** | **1.86× / 1.11× / 1.10× faster** |
| `CONFIG_UBSAN=0`, | `vfs_bench` `mntns` cont / `park_lock` wait / `runq` wait | 6 / 2,294 / 860.5 | **0 / 580 / 172.5** | **0 cont / 3.96× / 4.99× lower** |
| 64/64 PASS) | `procfs_stress` `elapsed_ticks` / `mntns` cont | 111.30M / 165 | **100.82M / 0** | **1.10× faster / 100% lock-free** |
| | `procfs_stress` `openat` / `close` / `stat` ticks | 51.04M / 12.10M / 18.01M | **44.08M / 10.25M / 15.64M** | **1.16× / 1.18× / 1.15× faster** |
| | `net_stress` wall / `elapsed_ticks` / `read` / `write` | 0.096 s / 88.78M / 305.9M / 76.6M | **0.085 s / 80.73M / 213.4M / 44.1M** | **1.13× / 1.10× / 1.43× / 1.74×** |
| | `vfs_concurrency` `mntns` cont / wait / `park_lock` wait | 368 / 3,678.5 / 5,752.5 | **46 / 534.0 / 3,052.5** | **8.0× / 6.89× / 1.88× lower** |
| | `exec_bench` `exec_best_median_ns` / `futex_stress` ticks | 555.5 µs / 689.53M | **551.6 µs / 685.10M** | **1.01× / 1.01×** |

**Gate Evidence**:
- Gate 0: `metrics.py --gate-strict` vs `gen-4` (0 regressions; every structural metric strictly better), `make check`, `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa`, `rustc --edition 2021 --test` on `mntns_lifecycle.rs` (6/6), `mount_state.rs` (20/20), `dcache_state.rs` (6/6), `path_walk_state.rs` (6/6), `mutate_state.rs` (5/5), `fdtable_state.rs` (11/11), `eventpoll_state.rs` — **ALL PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` dual alternate (`EVENTPOLL_STATE_IMPL=rust`), default `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, `check-{aarch64,riscv64,arm32,riscv32,loongarch64}-bringup` — **ALL PASS**.
- Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 workloads PASS, 0 UBSAN/panic) — **ALL PASS**.
- Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`, saved at `tools/evo/baselines/gen-5-runtime-compare-x86_64.json`) — **64/64 PASS** (note: unlocking `mntns` exposed `dcache` lock contention `869 -> 2,237` on `vfs_concurrency` and `tasklist` `27,685` remains #1 on `futex_stress` — both queued as top Gen-6 targets).

---

### `gen-6` — Lock-Free Signal/Exit/Tasklist Fast Paths, Stack Socket-Msg Paths & Global SLOC/CC Monolith Decomposition
- **Tag**: `gen-6` (`evo/main`, `evo/gen-6-syscall-signal-tasklist-net`)
- **Theme**: Cut global `tasklist_lock` contention on signal delivery and process exit in half, eliminate false sharing in dcache/futex bucket arrays and heap churn in `sendmsg`/`recvmsg`, and decompose both the global #1/#2 `max_fn_cc` functions (`a20_net_setsockopt_state`, `a20_net_netlink_route_request`) and global #1/#2 `max_fn_sloc` functions (`nd6_input`, `st_check_thread`).
- **Key Changes** (4 atomic commits):
  1. **Lock-free signal/exit/tasklist fast paths & aligned dcache/futex buckets** (`7027ff87`): Replaced O(N) global tasklist walk in `proc_task_is_live_locked()` (`kernel/proc/exit.c`) with O(1) link check, folded `proc_notify_reap_ready` and `exit_parent_bookkeeping` into fewer `tasklist_lock` holds, guarded `CLONE_VFORK`, added single-threaded fast paths in `proc_exec_terminate_siblings`/`proc_exit_group`; eliminated `tasklist_lock` from `signal_queue_one()` fast path (`kernel/proc/signal.c`, extracting `signal_queue_lock_target`); added lock-free empty fast exits in `hyp_bridge_detach_group` (`sys_a20_bridge.c`), `kep.c`, `registry.c`, `udisk.c`, `udriver.c`; 64-byte cache-line-aligned `g_dcache_bucket_locks` (`dcache.c`, avoiding redundant `e->accessed` writes) and `futex_bucket_t` (`futex.c`).
  2. **Stack fast paths & modular decomposition for `sendmsg`/`recvmsg`** (`b0384bb9`): Added stack `local_iov[8]` and `local_cbuf[256]` fast paths in `kernel/abi/linux/sys_socket_msg.c`, skipped `net_sock_lock` ancillary snapshot when `msg_control == NULL`, unified shared `linux_msg_pin_socket`/`linux_msg_load_iov`/`linux_msg_env_charge` and decomposed `linux_recvmsg_with_socket_header` (397 SLOC, CC=109) and `linux_sendmsg_with_socket` (preserving both `CONFIG_LINUX_SCM_RIGHTS_RUST` and C fallback); added stack `local_buf[512]` and decomposed `native_net_message` (204 SLOC, CC=117) in `kernel/abi/native/sys_native_net.c`.
  3. **Net Rust setsockopt/getsockopt & rtnetlink decomposition** (`05c16e48`): Decomposed global #1 CC `a20_net_setsockopt_state` (393 SLOC, CC=138 → 0 >100 SLOC / 0 CC>25 across `socket_options.rs`) and `a20_net_getsockopt_state` (237 SLOC, CC=64) in `kernel/net/socket/socket_options.rs`; decomposed global #2 CC `a20_net_netlink_route_request` (263 SLOC, CC=119) in `kernel/net/control/socket_netlink.rs`.
  4. **Global #1/#2 SLOC monolith decomposition** (`151c3a13`): Decomposed `nd6_input` (467 SLOC, CC=113 → 12 SLOC) in `kernel/net/backends/native/protocol/src/core/ipv6/nd6.c` and `st_check_thread` (464 SLOC, CC=113 → 0 >100 SLOC / 0 CC>25 across `selftest.c`) in `kernel/cluster/selftest.c`.

| Category | Metric | Gen-5 (`8b605bf4`) | Gen-6 (`151c3a13`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Complexity** | `kernel.sloc` | 450,195 | **449,919** | **-276 (BETTER, <450K)** |
| (Strict Static | `kernel.files_over_1000_sloc` | 87 | **86** | **-1 (BETTER)** |
| Gate vs `gen-5`) | `kernel.files_over_2000_sloc` | 12 | **12** | **SAME** |
| | `kernel.fn_over_100_sloc` | 240 | **233** | **-7 (BETTER)** |
| | `kernel.fn_cc_over_25` | 498 | **492** | **-6 (BETTER)** |
| | `kernel.max_fn_sloc` | 467 (`nd6_input`) | **416** | **-51 (-10.9%)** |
| | `kernel.max_fn_cc` | 138 (`a20_net_setsockopt_state`) | **111** | **-27 (-19.6%)** |
| | `build.impl_selector_count` | 45 | **45** | **100% preserved** |
| **Footprint** | `x86_64` `kernel.elf` `file_bytes` / `.text` | 8,624,624 / 6,822,354 B | **8,624,168 / 6,822,234 B** | **-456 B / -120 B** |
| (`CONFIG_UBSAN=0`) | `x86_64` `kernel.elf` `.data` / `.bss` | 141,160 / 13,694,824 B | **141,160 / 13,698,920 B** | 0 B / +4,096 B |
| **KVM Runtime** | `futex_stress` `tasklist` cont / wait / `park_lock` wait | 100 / 25,866 / 1,654 | **48 / 13,302 / 160** | **2.08× / 1.94× / 10.3× lower** |
| (Paired `A,B,B,A×2`, | `vfs_concurrency` wall / `elapsed_ticks` / `runq` wait | 0.043 s / 43.44M / 5,212 | **0.033 s / 40.50M / 2,020** | **1.31× / 1.07× / 2.58× lower** |
| `SMP=4`, | `mm_bench` wall / `elapsed_ticks` / `phase_b_min_ns` | 0.063 s / 545.8K / 1.736 ms | **0.053 s / 526.7K / 1.643 ms** | **1.19× / 1.04× / 1.06×** |
| `CONFIG_UBSAN=0`, | `procfs_stress` `elapsed_ticks` | 114.27M | **101.01M** | **1.13× faster** |
| 64/64 PASS) | `mm_stress` wall / `elapsed_ticks` / `tasklist` cont | 0.540 s / 546.11M / 2 | **0.496 s / 499.91M / 0** | **1.09× / 1.09× / 0 cont** |
| | `net_stress` `elapsed_ticks` / `tasklist` cont / `park_lock` wait | 85.52M / 16 / 458 | **80.75M / 8 / 218** | **1.06× / 2.00× / 2.10×** |
| | `vfs_bench` `vfs_rename_pair` / `p99` / `vfs_unlink_max` | 13.15 / 20.54 / 6.49 µs | **12.20 / 15.62 / 5.13 µs** | **1.08× / 1.32× / 1.26×** |
| | `exec_bench` `tasklist` cont / wait | 2 / 206 | **0 / 0** | **0 cont** |

**Gate Evidence**:
- Gate 0: `metrics.py --gate-strict` vs `gen-5` (0 regressions), `make check`, `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa`, `rustc --edition 2021 --test` on `socket_options.rs` (6/6, 0 warn), `socket_netlink.rs` (23/23, 0 warn), `task_exit.rs` (5/5), `tasklist.rs`, `wait4_state.rs`, `signal_core.rs` — **ALL PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` dual alternate (`LINUX_SCM_RIGHTS_IMPL=c LINUX_MMSG_TXN_IMPL=c NET_SOCKET_QUEUE_IMPL=c TASK_EXIT_IMPL=c WAIT4_IMPL=c`), `CONFIG_CLUSTER_SELFTEST=1 cluster/selftest.o`, `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, `check-{aarch64,riscv64,arm32,riscv32,loongarch64}-bringup` (covering lwIP `nd6.c`) — **ALL PASS**.
- Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 workloads PASS, 0 UBSAN/panic) — **ALL PASS**.
- Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`, saved at `tools/evo/baselines/gen-6-runtime-compare-x86_64.json`) — **64/64 PASS**.

---

### `gen-7` — Lock-Free Slab-Backed `pt_meta`, Zero-False-Sharing Slab/MCS Pools, Tight-Run COW Batching & `pt_audit.c` Split
- **Tag**: `gen-7` (`evo/main`, `evo/gen-7-mm-alloc-slab-pfa-pt`)
- **Theme**: Eliminate slab false sharing & 64-bit hardware division, move `pt_meta_t` (624 B) from 4 KiB PFA pages + 2× global `pfa.lock` to lock-free atomic publication + per-CPU slab, batch PFA refills & `frame_put_many()`, crush `mm_fork_scalar_calls` to 0 via tight-run `1..64` COW batching, and pull `pt.c` below 2,000 SLOC while decomposing `linux_madvise_mm` (CC=103).
- **Key Changes** (5 atomic commits):
  1. **Zero-false-sharing slab & batched PFA** (`55ca8ab5`): Cache-line-aligned `slab_cache_t`, separated read-only `slab_objs_per_slab[]` so `kfree()`/`slab_page_valid()` never bounces `caches[idx].lock`, O(1) `__builtin_clz` size-class lookup, power-of-2 shift/mask replacing 64-bit hardware `DIV` in `slab_alloc_obj_locked`/`slab_free_obj_locked`, page-offset fast-check avoiding `bhdr` load & `arch_read_ra()` on slab `kfree()`, 64-byte header-only zero in `slab_grow()`; bulk power-of-2 chunk refill (`pfa_alloc_order0_refill_locked`) and batched single-IRQ-disable `pfa_put_order0_batch_local` in `frame_put_many()`, decomposing `frame.c` to 0 >100 SLOC / 0 CC>25 (<1,000 SLOC).
  2. **Tight-run `1..64`-page COW batching & fast `pt_destroy_user`** (`5713aadf`): Replaced 2 KiB stack zeroing in `kernel/mm/cow_clone.rs` with `MaybeUninit`, tightened batch window in `kernel/mm/cow.c` to last present PTE (`actual_nr >= 1` while skipping trailing empty slots) and decomposed `cow.c` to 0 >100 SLOC / 0 CC>25; 4-slot empty-run skip + removed dead `mm_pt_note_absent()` in `pt_destroy_user_recursive()` (`kernel/mm/mm.c`); skipped redundant `arch_tlb_flush()` in `mm_destroy_impl()` when `mm->active_cpus == 0` (`kernel/mm/vm.c`).
  3. **Decompose `linux_madvise_mm` (CC 103 → 18) & `oom.c`** (`776b957e`): Decomposed `linux_madvise_mm`, `sys_mmap`, `sys_mincore` (`kernel/abi/linux/sys_mm.c` → 0 >100 SLOC / 0 CC>25) and `swap_out_task_pages` (`kernel/mm/oom.c` → 0 >100 SLOC / 0 CC>25).
  4. **Lock-free slab-backed `pt_meta`, aligned MCS pool & `pt_audit.c` split** (`cc18a112`): Cache-line-aligned `g_pt_mcs_pool[CONFIG_NR_CPUS]` (eliminating cross-CPU false sharing on 56K–85K PT lock ops), switched `pt_meta_t` from 4 KiB PFA pages to `kmalloc`/`kmalloc_atomic` (4× denser), replaced `pfa.lock` in `mm_pt_node_init_mode`/`mm_pt_node_fini` with atomic acquire/release on `pfa.meta[pfn].flags`/`.pt`, decomposed `mm_addrspace_lock`, and extracted cold page-table/stage-2 auditor into `kernel/mm/pt_audit.c` (pulling `kernel/mm/pt.c` from 2,107 → 1,787 SLOC).
  5. **MM cleanup & residual CC>25 decomposition** (`7e2ac739`): Decomposed `swap_register_device_impl` (`swap.c` → 0 >100 SLOC / 0 CC>25), `a20_usercopy_page_access` & `pt_unmap_base_run` (`mm.c`), `mm_brk_locked` & `mm_file_zap_range` (`munmap.c` → 0 >100 SLOC / 0 CC>25), and compacted `frame.c` hist dump / `cow.c` NOMMU stubs / `pt_audit.c`.

| Category | Metric | Gen-6 (`151c3a13`) | Gen-7 (`7e2ac739`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Complexity** | `kernel.sloc` | 449,919 | **449,903** | **-16 (BETTER)** |
| (Strict Static | `kernel.files_over_1000_sloc` | 86 | **86** | **SAME** |
| Gate vs `gen-6`) | `kernel.files_over_2000_sloc` | 12 | **11** | **-1 (`pt.c` <2000)** |
| | `kernel.fn_over_100_sloc` | 233 | **225** | **-8 (BETTER)** |
| | `kernel.fn_cc_over_25` | 492 | **476** | **-16 (BETTER)** |
| | `build.impl_selector_count` | 45 | **45** | **100% preserved** |
| **Footprint** | `x86_64` `kernel.elf` `file_bytes` / `.text` | 8,624,168 / 6,822,234 B | **8,620,560 / 6,815,874 B** | **-3,608 B / -6,360 B** |
| (`CONFIG_UBSAN=0`) | `x86_64` `kernel.elf` `.data` / `.bss` | 141,160 / 13,698,920 B | **141,160 / 13,703,016 B** | 0 B / +4,096 B |
| **KVM Runtime** | `exec_bench` `mm_destroy_ticks` / `exec_best_median_ns` | 23.46M / 559.1 µs | **15.10M / 523.6 µs** | **1.55× / 1.07× faster** |
| (Paired `A,B,B,A×2`, | `exec_bench` `mm_fork_scalar_calls` / wall | 3,534 / 0.248 s | **0 / 0.238 s** | **0 scalar / 1.04×** |
| `SMP=4`, | `mm_bench` `phase_a_ns` (128 MiB madvise) / `mm_destroy` | 580.9 µs / 480 | **454.7 µs / 422** | **1.28× / 1.14× faster** |
| `CONFIG_UBSAN=0`, | `procfs_stress` wall / `elapsed_ticks` / `mm_destroy` | 0.072 s / 75.27M / 156.2K | **0.062 s / 70.11M / 93.6K** | **1.16× / 1.07× / 1.67×** |
| 64/64 PASS) | `net_stress` wall / `slab_cache` wait / `mm_destroy` | 0.095 s / 16,390 / 747.5K | **0.084 s / 0 / 534.7K** | **1.12× / 0 wait / 1.40×** |
| | `vfs_bench` `elapsed_ticks` / `create` / `read` / `stat` | 85.48M / 15.31 / 15.74 / 4.23 µs | **81.71M / 13.15 / 13.69 / 3.97 µs** | **1.05× / 1.16× / 1.15× / 1.06×** |
| | `futex_stress` `mm_fork_ticks` / `mm_destroy_ticks` | 6.32M / 4.04M | **4.78M / 2.63M** | **1.32× / 1.54× faster** |
| | `vfs_concurrency` `mm_destroy` / `park_lock` / `dcache` wait | 162.0K / 9,490 / 7,174 | **110.2K / 2,581 / 988** | **1.47× / 3.68× / 7.26×** |

**Gate Evidence**:
- Gate 0: `metrics.py --gate-strict` vs `gen-6` (0 regressions), `make check`, `check-docs`, `check-driver-dma-paths`, `check-x86-drvmod-isa`, `rustc --edition 2021 --test` on `cow_clone.rs` (0 warn), `vma_region.rs` (5/5), `madvise_policy.rs`, `munmap_txn.rs`, `oom_policy.rs` — **ALL PASS**.
- Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` dual alternate (`VMA_IMPL=rust MM_SHUTDOWN_WRITE_IMPL=rust`), `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, `check-{aarch64,riscv64,arm32,riscv32,loongarch64}-bringup` — **ALL PASS**.
- Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 workloads PASS, 0 UBSAN/panic) — **ALL PASS**.
- Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`, saved at `tools/evo/baselines/gen-7-runtime-compare-x86_64.json`) — **64/64 PASS**.

### Gen-8 (`evo/gen-8-drivers-gpu-drm-exports`, tag `gen-8`) — O(1) Driver Export Resolution, VirtIO-Net Fast Path, DRM/xHCI/ALSA Decomposition

- **Scope & Commits**:
  1. **O(1) FNV-1a driver export hash table, VirtIO-Net TX fast path & probe refactor** (`2daaefcd`): Added a lazily-initialized 2048-slot open-addressed FNV-1a index table for `drv_export_table[]` in `kernel/drvmod/framework.c` (replacing O(N) linear `strcmp` across ~480 kernel exports during `.a20drv` relocation) plus lock-free `g_drv_exports` empty skip and decomposed `sdk_register_locked()` (`130 SLOC / CC=50 → 50 SLOC / CC=23`); in `kernel/drivers/net/virtio_net.c`, eliminated the duplicate `virtio_net_complete_tx_locked()` call in `virtio_net_send_iov_impl()`, replaced 5 per-packet `% net->qsize` integer divisions with power-of-2 `& net->qmask`, added O(1) `tx_hint` slot scan cursor and lock-free `virtio_net_ready()` fast check, decomposed `virtio_net_driver_probe()` (`112 SLOC / CC=27 → 0 >100 SLOC / 0 CC>25`), and pulled `virtio_net.c` below 1,000 SLOC (`1,007 → 999`).
  2. **DRM global #1 CC decomposition & data-driven ioctl dispatch** (`f4c364cc`): Decomposed the last `>= 100 CC` function in the entire kernel, `drm_syncobj_ioctl()` (`364 SLOC, CC=111 → 0 >100 SLOC / CC <= 18`), deduplicated handle-array resolution, decomposed `drm_virtgpu_resource_create_blob()` (`174 SLOC / CC=57`), `drm_virtgpu_execbuffer_prepare()` (`CC=34`), `drm_virtgpu_execbuffer_submit()` (`122 SLOC / CC=42`), and `drm_virtgpu_context_init()` (`107 SLOC / CC=36`), and unified `drm_ioctl_needs_primary_node()` (`CC=29`) + `drm_ioctl_locked()` (`106 SLOC / CC=53`) into a single data-driven `g_drm_ioctl_table[]` (`drm.c` `4,830 → 4,672 SLOC`, `fn_over_100_sloc: 5 → 0`, `max_fn_cc: 111 → 29`).
  3. **xHCI start/probe/wait_event decomposition** (`b17b1843`): Extracted cold `xhci_log_wait_timeout()`, `xhci_init_rings()`, `xhci_arm_interrupter0()`, `xhci_pci_quiesce_msi()`, and `xhci_setup_irq()`, bringing `kernel/drivers/usb/host/xhci.c` below 2,000 SLOC (`2,028 → 1,982 SLOC`, `fn_over_100_sloc: 3 → 0`).
  4. **ALSA timer/PCM/control ioctl decomposition** (`814db518`): Decomposed `alsa_timer_ioctl()` (`221 SLOC / CC=65`), `alsa_pcm_ioctl_core()` (`137 SLOC / CC=57`), `alsa_pcm_writei()` (`CC=32`), and `alsa_control_ioctl()` (`CC=28`), deduplicated `alsa_pcm_wait_tick()` and stream op dispatch, bringing `kernel/drivers/audio/alsa.c` below 2,000 SLOC (`2,101 → 1,985 SLOC`, `0 >100 SLOC`, `0 CC>25`).
- **Structural Gate (`gen-7` → `gen-8`, 0 regressions)**:
  - `kernel.sloc`: `449,903 → 449,614 (-289)`
  - `kernel.files_over_1000_sloc`: `86 → 85 (-1)`
  - `kernel.files_over_2000_sloc`: `11 → 9 (-2)` (first time in single digits)
  - `kernel.fn_over_100_sloc`: `225 → 213 (-12)`
  - `kernel.fn_cc_over_25`: `476 → 464 (-12)`
  - `kernel.max_fn_cc`: **`111 → 91 (-20)`** (zero functions `>= 100 CC` in kernel)
  - `build.impl_selector_count`: `45` (preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`): `8,620,560 → 8,626,736 B` (`.text`: `6,815,746 → 6,817,866 B`, `.bss`: `+4,096 B` for 2048-slot export hash index).
- **Paired Interleaved KVM A/B Runtime (`gen-7` vs `gen-8`, `SMP=4`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-8-runtime-compare-x86_64.json`)**:
  - Aggregate boot time across 32 paired boots (`boot_s`): median `3.038s → 3.016s` (**-22 ms**; mean `3.039s → 3.024s`).
  - `vfs_bench`: wall **1.24×** (`0.104s → 0.084s`), ticks **1.14×** (`102.5M → 90.1M`), `vfs_create_ns_per_op` **1.50×** (`23.2 → 15.5 µs`).
  - `vfs_concurrency`: ticks **1.40×** (`43.6M → 31.3M`), wall `1.01×`.
  - `mm_bench`: ticks **1.11×** (`785,084 → 704,883`).
  - `procfs_stress`: wall **1.12×** (`0.105s → 0.094s`), ticks **1.08×** (`101.4M → 93.9M`).
  - `futex_stress`: wall `1.00×`, ticks `1.01×`; `mm_stress`: wall `0.98×`, ticks `0.98×`.
- **Gate Results**:
  - Gate 0 (Static + Checks): `--gate-strict` vs `gen-7` (0 regressions), `make check check-docs check-driver-dma-paths check-x86-drvmod-isa`, `test_virtio_net_probe_cleanup.py`, `test_virtio_stop_ack.py`, `test_drm_console_owner.py` — **ALL PASS**.
  - Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` dual alternate (`VIRTIO_BLK_CORE_IMPL=c NET_SOCKET_QUEUE_IMPL=c`), `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, 5 cross-arch bringups (`aarch64`, `riscv64`, `arm32`, `riscv32`, `loongarch64`) — **ALL PASS**.
  - Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 PASS, 0 UBSAN/panic) — **ALL PASS**.
  - Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`) — **64/64 PASS**.

---

### Gen-9 (`evo/gen-9-rust-engines-ffi-and-build`, tag `gen-9`) — Zero Kernel Rust Warnings, FFI Cleanup, `socket_poll` `MaybeUninit`, Btrfs & Global Top-3 `max_fn_sloc` Decomposition

- **Scope & Commits**:
  1. **Zero kernel Rust warnings & internal FFI elimination** (`247bd6bb`, `09ed0c7c`): Eliminated all **19/19** pre-existing kernel Rust compiler warnings (`ptrace_state.rs`, `resource_ns_state.rs` with 32-bit `#[cfg(not(target_has_atomic = "64"))]`, `rlimit_policy.rs`, `sys_policy.rs`, `mprotect_txn.rs`, `scm_rights.rs`, `socket_recv.rs`, `socket_poll.rs`, `ext4_mount_state.rs`, `ext4_sync_plan.rs`, `ext4_extent_txn.rs`, `uxfs_ops_state.rs`, `btrfs/scrub.rs`, `procfs_node_state.rs`); removed **16** genuinely internal-only / dead `#[no_mangle] pub extern "C" fn` FFI boundaries (`event_descriptor_state.rs` 10, `eventpoll_state.rs::a20_eventpoll_find_rust`, `fault_status.rs::mm_fault_from_status_cursor_rust`, `ext4_sync_plan.rs::a20_ext4_sync_plan_dirty_blocks_rust`, `page_cache_state.rs::a20_pagecache_account_pin`, `block_cache_state.rs::a20_bcache_evict_transaction` & `a20_bcache_read_batch_plan`) while preserving 100% of host parity test FFI symbols (`vma_region`, `page_cache_state`, `block_cache_state`).
  2. **`socket_poll.rs` `MaybeUninit` + deduplication & `btrfs` `transaction.rs`/`device.rs` decomposition** (`d1b1e4aa`): Replaced 144-byte `zero_view()` stack zeroing in `kernel/net/socket/socket_poll.rs` with `MaybeUninit::<PollView>::uninit()` and unified duplicated channel-backed & legacy poll arms into `#[inline]` helpers (`a20_net_poll_file` **CC=90 → <12**, `0 >100 SLOC`, `0 CC>25`); decomposed global #1 CC `transaction.rs::publish()` (**CC=91**) and `Allocator::new()` (117 SLOC, CC=43), pulling `transaction.rs` below 1,000 SLOC (`1,011 → 991`, `0 >100 SLOC`); decomposed `device.rs::Disk::open()` (194 SLOC, CC=88 → `0 >100 SLOC`).
  3. **Global #1/#2/#3 `max_fn_sloc` decomposition & `<1,000 SLOC` pulls** (`7f2b738c`): Decomposed global #1 `dual_abi_capacity_bench.c::a20_dual_abi_capacity_bench_run` (**416 SLOC, CC=84**), global #2 `sys_core.c::sys_a20_task_spawn` (**382 SLOC, CC=76**, pulling `sys_core.c` below 1,000 SLOC), and global #3 `main.c::init_kthread` (**310 SLOC**), slashing global `kernel.max_fn_sloc` from **416 → 283 (-133, below 300!)**, and compacted `sys_fs.c` sigmask wrappers to pull `sys_fs.c` below 1,000 SLOC.
- **Structural Gate (`gen-8` → `gen-9`, 0 regressions)**:
  - `kernel.sloc`: `449,614 → 449,357 (-257)`
  - `kernel.files_over_1000_sloc`: `85 → 82 (-3)`
  - `kernel.files_over_2000_sloc`: `9 → 9` (SAME)
  - `kernel.fn_over_100_sloc`: `213 → 208 (-5)`
  - `kernel.fn_cc_over_25`: `464 → 462 (-2)`
  - `kernel.max_fn_sloc`: **`416 → 283 (-133, -32.0%)`** (first time below 300)
  - `kernel.max_fn_cc`: `91 → 90 (-1)`
  - `kernel.ffi_extern_c_fns`: **`2,336 → 2,320 (-16)`**
  - `build.impl_selector_count`: `45` (preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`): **`8,626,736 → 8,621,144 B (-5,592 B)`** (`.text`: **`6,817,898 → 6,815,378 B (-2,520 B)`**, `.data`: `141,160 B`, `.bss`: `13,707,112 B`).
- **Paired Interleaved KVM A/B Runtime (`gen-8` vs `gen-9`, `SMP=4`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-9-runtime-compare-x86_64.json`)**:
  - Aggregate boot time across 32 paired boots (`boot_s`): median `3.032s → 3.027s` (mean `3.042s → 3.034s`).
  - `mm_stress`: wall **1.18×** (`0.585s → 0.496s`), clock-invariant ticks **1.17×** (`584.9M → 498.5M`).
  - `vfs_bench`: wall **1.11×** (`0.094s → 0.084s`), ticks **1.14×** (`91.7M → 80.4M`), `vfs_read_ns_per_op` **1.38×** (`17.1 → 12.4 µs`, `p99` **1.96×**), `vfs_stat_ns_per_op` **1.39×** (`4.80 → 3.45 µs`), `vfs_create_ns_per_op` **1.18×** (`p50` **1.58×**), `vfs_rename_pair` **1.09×**.
  - `exec_bench`: wall **1.04×** (`0.270s → 0.261s`), ticks **1.06×** (`275.4M → 259.9M`).
  - `procfs_stress`: ticks **1.04×** (`97.6M → 94.1M`); `futex_stress`: wall `1.00×`, ticks `0.99×`; `vfs_concurrency`: wall `1.00×`.
- **Gate Results**:
  - Gate 0 (Static + Checks + Unit Tests): `--gate-strict` vs `gen-8` (0 regressions), **313/313** Rust unit tests across all 16 modified crates (`btrfs_engine`, `ext4_extent_txn`, `page_cache_state`, `block_cache_state`, `procfs_node_state`, `uxfs_ops_state`, `event_descriptor_state`, `eventpoll_state`, `socket_poll`, `socket_recv`, `scm_rights`, `ptrace_state`, `resource_ns_state`, `rlimit_policy`, `sys_policy`, `vma_region`), `test_vma_region_host.py`, **ZERO Rust kernel warnings** & **ZERO C warnings in modified files**, `DUAL_ABI_BENCH_100K=1` compile check, `make check check-docs check-driver-dma-paths check-x86-drvmod-isa` — **ALL PASS**.
  - Gate 1 (Multi-Arch + Dual C/Rust): `x86_64` dual alternate (`LINUX_SCM_RIGHTS_IMPL=c EXT4_EXTENT_TXN_IMPL=c VMA_IMPL=c VIRTIO_BLK_CORE_IMPL=c NET_SOCKET_QUEUE_IMPL=c`), `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, 5 cross-arch bringups (`aarch64`, `riscv64`, `arm32`, `riscv32`, `loongarch64`) — **ALL PASS**.
  - Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 PASS, 0 UBSAN/panic) — **ALL PASS**.
  - Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs (64 KVM boots, `CONFIG_UBSAN=0`) — **64/64 PASS**.

---

### Gen-10 (`evo/gen-10-grand-unification`, tag `gen-10`) — Unified Switch `park_lock`, RT `runq` Fast-Skip, Deferred Wake/Switch IPIs, Detached Destroy & Global Top-11 CC / `<1,000 SLOC` Grand Cleanup

- **Scope & Commits**:
  1. **Scheduler & process-lifecycle contention unification** (`166ebc54`): Merged `sched()` next-task validation and `context_switch()` publication into a single `next->park_lock` critical section (`sched_publish_and_switch_locked`) and skipped `current->park_lock` on blocking/exiting non-RT/DL tasks (cutting `park_lock` acquisitions on blocking switches `3 → 1`); skipped redundant `sched_rt_throttled_local()` (`RUNQ_LOCK_IRQ` + `timer_get_ticks` + FFI) on non-RT switches and skipped `a20_rt_controller_pick()` / `timer_get_ticks()` inside `sched_runq_pick_local()` when no RT tasks exist (cutting `runq` lock ops `2 → 1`); moved `proc_sched_should_preempt_hint()` (remote `g_cpu_current_lock`) and `proc_sched_request_cpu()` (KVM VM-exit IPI) outside `park_lock`, `g_cpu_switch_out`, and `tasklist_lock` across `park.c`, `sched.c`, `current.c`, `exit.c`; moved `g_irq_return_preempt` and per-CPU `ctx_switches` (replacing global `lock xadd` on `g_perf_sw_context_switches`, summed via `proc_sched_total_context_switches()`) into 64B-aligned `sched_cpu[]`, plus 64B-aligned per-CPU `g_cpu_current_lock` in `current.c`; added lock-free acquire-load fast skips in `sched_reap_zombies()`, `proc_tg_group_dead_locked()`, `proc_wake_child_waiters_collect_locked()`, moved `proc_sched_note_zombie()` outside `tasklist_lock` in `exit_parent_bookkeeping()`, added `proc_destroy_detached_task()` skipping `tasklist_lock` for already-unlinked zombies, and dropped `tasklist_lock` around `park_lock`/timer/alarm/dl/runq cancel in `proc_destroy_task()`.
  2. **Top-8 global CC monolith decomposition** (`687e0ad5`): Decomposed `ipts-touchpad.c::touchpad_descriptor` (`CC=90`), `udp.c::udp_input` (`CC=89`, 278 SLOC), `leaf.c::leaf_on_call` (`CC=86`), `cluster_config.h::a20_cluster_config_parse` (`CC=86`), `sys_ptrace.c::ptrace_impl` (`CC=84`, -127 lines), `ext4.c::ext4_mount_flags` (`CC=82`), `btrfs_engine.rs::mount_devices_at` (`CC=82`), and `btrfs/tree_log.rs::replay` (`CC=80`) & `recover` (164 SLOC).
  3. **Top-3 residual CC decomposition, `MaybeUninit` UDP send & 4 `<1,000 SLOC` pulls** (`25d9675e`): Decomposed `trap.c::user_trap_handler` (`CC=78`, 214 SLOC, outlining cold fault dumps off the hot trap path), `armv7m/platform/program.c::load_image` (`CC=77`, 137 SLOC), and `i2c-hid.c::ihid_mt_selftest` (`CC=75`, 144 SLOC); replaced 2 KiB `WakeQ` and 256 B address stack zeroing in `socket_inet_send.rs` with `MaybeUninit`, unified UDP/raw stack send paths (`send_udp` `145 SLOC / CC=41 → 77 SLOC / CC=25`, `socket_inet_send.rs` `1,024 → 902 SLOC`), deduplicated wait/enqueue/lookup/unlink in `posix_mq.rs` (`1,042 → 974 SLOC`, `CC>25: 2 → 0`), decomposed `signal_queue_one` (`CC=42`) & `signal_queue_task` and deduplicated `signal_send_*` / delivery setup in `signal.c` (`1,056 → 985 SLOC`, `CC>25: 2 → 0`), and compacted `wait4_state.rs` test fixtures (`1,012 → 954 SLOC`).
- **Structural Gate (`gen-9` → `gen-10`, 0 regressions)**:
  - `kernel.sloc`: `449,357 → 449,068 (-289)`
  - `kernel.files_over_1000_sloc`: **`82 → 78 (-4)`** (first time in the 70s)
  - `kernel.files_over_2000_sloc`: `9 → 9` (SAME)
  - `kernel.fn_over_100_sloc`: **`208 → 196 (-12)`** (first time below 200)
  - `kernel.fn_cc_over_25`: **`462 → 456 (-6)`**
  - `kernel.max_fn_sloc`: `283 → 283` (SAME)
  - `kernel.max_fn_cc`: **`90 → 73 (-17, -18.9%)`**
  - `kernel.ffi_extern_c_fns`: `2,320 → 2,320` (SAME)
  - `build.impl_selector_count`: `45` (100% preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`, `NR_CPUS=4`): `8,621,144 → 8,624,584 B` (`.text`: `6,815,378 → 6,821,802 B`, `.data`: `141,160 B`, `.bss`: `13,707,112 B`).
- **Paired Interleaved KVM A/B Runtime (`gen-9` vs `gen-10`, `SMP=4`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-10-runtime-compare-x86_64.json`)**:
  - `mm_bench`: wall **1.50×** (`0.063s → 0.042s`), clock-invariant ticks **1.15×** (`615.8K → 537.5K`), `phase_a_ns` **1.17×** (`507.6 → 432.5 µs`).
  - `vfs_bench`: wall **1.28×** (`0.093s → 0.073s`), ticks **1.06×**, `vfs_read` **1.12×**, `vfs_create` **1.11×** (`p50` **1.13×**), `vfs_mixed` **1.10×** (`max` **99.0 → 23.1 µs, 4.28× lower tail**), `vfs_stat` **1.09×**, `vfs_rename_pair` **1.08×**; `runq` cont **225.5 → 76.0 (-66.3%)**, `runq` wait **317.5 → 15.5 (-95.1%)**, `tasklist` wait **500.0 → 46.5 (-90.7%)**.
  - `procfs_stress`: wall **1.12×** (`0.105s → 0.094s`), ticks **1.09×** (`93.8M → 86.3M`), `park_lock` wait **1,041.5 → 366.0 (-64.9%)**.
  - `exec_bench`: wall **1.04×** (`0.269s → 0.259s`), ticks **1.11×** (`275.9M → 247.7M`), `runq` wait **45.0 → 0.0**, `tasklist` wait **127.0 → 0.0**.
  - `net_stress`: ticks **1.05×** (`91.0M → 86.4M`), `runq` wait **520.5 → 72.0 (-86.2%)**, `park_lock` wait **148.0 → 45.0 (-69.6%)**.
  - `vfs_concurrency`: ticks **1.03×**, `park_lock` cont **-19.1%**, `runq` cont **-40.9%**, `runq` wait **-68.4%**.
  - `mm_stress`: `park_lock` cont **2,007.0 → 1,627.0 (-18.9%)**, wait **-19.4%**, `tasklist` wait **202.0 → 2.5 (-98.8%)**.
  - `futex_stress`: `tasklist` cont **58.5 → 37.0 (-36.8%)**, wait **22,026.5 → 5,634.5 (-74.4%)**, `park_lock` wait **280.0 → 43.0 (-84.6%)**, `slab_cache` wait **-62.4%**.
- **Gate Results**:
  - Gate 0 (Static + Checks + Unit Tests): `--gate-strict` vs `gen-9` AND cumulative `--gate-strict` vs `gen-0` (0 regressions on both), **88/88** Rust unit tests (`wait4_state`, `socket_inet_send`, `posix_mq`, `btrfs_engine`, `rt_sched`, `tasklist`, `task_exit`, `task_placement`, `eevdf_math`), `test_current_migration.py` & `test_current_fast_pointer.py` (2/2 PASS), **ZERO Rust kernel warnings**, `make check check-docs check-driver-dma-paths check-x86-drvmod-isa` — **ALL PASS**.
  - Gate 1 (Multi-Arch + Conditional + Dual C/Rust): `NET_STACK=native CLUSTER_SELFTEST=1` (`udp.c`, `socket_inet_send.rs`, `cluster_config.h`), `ARCH=aarch64 BOARD=surface-laptop-7` + `surface-i2c-hid.a20drv` (`i2c-hid.c`) + `surface-touchpad.a20drv` (`ipts-touchpad.c`), `ARCH=armv7m ABI=native PROFILE=mcu MCU_SHARED_KERNEL=1 NR_CPUS=2` (`program.c`, `leaf.c`), `x86_64` dual alternate (`PARK_WAIT_IMPL=c WAIT_QUEUE_IMPL=c TASK_PLACEMENT_IMPL=c RT_SCHED_IMPL=c EEVDF_MATH_IMPL=c WAIT4_IMPL=c VIRTIO_BLK_CORE_IMPL=c NET_SOCKET_QUEUE_IMPL=c`), `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, 5 cross-arch bringups (`aarch64`, `riscv64`, `arm32`, `riscv32`, `loongarch64`) — **ALL PASS**.
  - Gate 2 (Behavior Equivalence): `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM suite (8/8 PASS, 0 UBSAN/panic) — **ALL PASS**.
  - Gate 3 (Paired A/B Runtime): 8 workloads × 2 interleaved pairs vs `gen-9` (64/64 PASS) AND cumulative vs SMP-boot-fixed Gen-0 anchor `41edbed0` (64/64 PASS, `tools/evo/baselines/gen-10-vs-anchor-runtime-compare-x86_64.json`).

---

### Gen-11 (`gen-11`) — Batched MM (`mprotect`/`munmap`), Lock-Free Self-Usercopy, Non-`MAP_FIXED` TLB Skip, Optimistic Mutex Spin, and `tlb.c`/`sync.c`/`sys_native_internal.h` Cleanup
- **Commits**:
  1. **Leaf-table batched `mprotect`/`munmap`, non-`MAP_FIXED` TLB skip, fast TLB finish, batched `frame_put_many`, and lock-free empty AIO reap**: Lockless `a20_mprotect_frame_refs()` (`__ATOMIC_ACQUIRE`), fast `a20_mprotect_demote_range()`, 2 MiB leaf-table batched `a20_mprotect_leaf_run()` and `a20_munmap_retire_run()`, anon-run-first munmap with leaf-presence pre-check, `[u32; 64]` `frame_put_many()` batching in `a20_vma_free_run_release_rust()`, non-`MAP_FIXED` TLB lock bypass in `mm/mmap.c` and `proc_mmap`/`proc_mmap_vfile`, empty shootdown/hold fast exit in `mm_tlb_invalidate_finish()`, and atomic `g_aio_active_count` fast exit in `aio_context_reap_mm()`.
  2. **Lock-free self-`usercopy`, atomic u32 resident fast path, `usercopy_flags` VMA summary, and single-lock `proc_task_may_access()`**: Packed `uint8_t usercopy_flags` (`MM_UC_HAS_NONREAD_ACCESSIBLE | MM_UC_HAS_SHARED_FILE`) into `mm_struct_t::_pad_tlb` (zero struct growth); eliminated `t->park_lock` and VMA lookups on self-task resident `usercopy`, added resident fast path to `user_read_u32_atomic()` (eliminating `park_lock`, `mm_get`/`mm_destroy`, VMA lookup, and FFI on resident futex reads), guarded `*pte |= PTE_A|PTE_D` against redundant dirtying, bypassed `mm_mprotect` shared-file precheck when no shared file VMA exists, and single-locked `target->park_lock` in `proc_task_may_access()` when `caller == proc_current()`.
  3. **MM & Sync & Native ABI modularization + bounded optimistic mutex spin**: Split TLB shootdown/context subsystem out of `kernel/mm/vm.c` into `kernel/mm/tlb.c` (`vm.c`: `1,115 → 679 SLOC`), decomposed `sys_a20_vm_map` (`CC=67 → <=25`), `sys_a20_vm_remap` (`CC=28 → <=25`), and `a20_mprotect_leaf_run`; added owner-running bounded optimistic spinning (`proc_task_is_current_any_cpu`, zero UAF risk) and waiter-free wake skip to `mutex_lock`/`mutex_unlock`, deduplicated `kernel/core/sync.c` (`1,108 → 936 SLOC`), and consolidated duplicated native ABI externs into `kernel/abi/native/sys_native_internal.h`.
- **Static & Structural Deltas (`gen-10` → `gen-11`, `tools/evo/baselines/gen-11-static.json`, strict gate: 0 regressions)**:
  - `kernel.sloc`: **`449,068 → 448,971 (-97)`**
  - `kernel.files_over_1000_sloc`: **`78 → 76 (-2)`** (`vm.c` `1,115 → 679`, `sync.c` `1,108 → 936`)
  - `kernel.files_over_2000_sloc`: `9 → 9` (SAME)
  - `kernel.fn_over_100_sloc`: **`196 → 195 (-1)`**
  - `kernel.fn_cc_over_25`: **`456 → 454 (-2)`**
  - `kernel.max_fn_sloc`: `283 → 283` (SAME); `kernel.max_fn_cc`: `73 → 73` (SAME)
  - `kernel.ffi_extern_c_fns`: `2,320 → 2,320` (SAME); `build.impl_selector_count`: `45` (100% preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`, `NR_CPUS=4`): `8,624,584 → 8,628,952 B` (`.text`: `6,821,802 → 6,826,346 B`, `.data`: `141,160 B`, `.bss`: `13,707,112 B`).
- **Paired Interleaved KVM A/B Runtime (`gen-10` vs `gen-11`, `SMP=4`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-11-runtime-compare-x86_64.json`)**:
  - `mm_stress`: **`mmap` (`sys_222`, 4,258 calls) 6.65× faster** (`106.71M → 16.05M` ticks), `mm_tlb_transactions` **-32.2%** (`13,200 → 8,945`), `vma_lookups` **-39.9%**, `mm_destroy_ticks` **-22.1%**, `park_lock` cont **-52.5%** (`1,668 → 792`), `runq` cont **-44.0%** (`1,054 → 590`), `futex` **1.29×**, overall wall/ticks **1.02×**.
  - `vfs_concurrency`: `window_elapsed_ticks` **1.16× faster** (`26.04M → 22.43M`), `unlinkat` **1.37×**, `vma_lookups` **-96.1%** (`3,268 → 128`), `park_lock` cont **-72.3%** (`494 → 137`) / wait **-61.8%**.
  - `procfs_stress`: `window_elapsed_ticks` **1.05×**, **`park_lock` cont `158 → 0` (-100%)**, `mm_tlb_transactions` **-49.6%** (`1,654 → 834`), `vma_lookups` **-97.9%** (`22,527 → 478`), `openat` **1.16×**, `munmap` **1.18×**.
  - `exec_bench`: `window_elapsed_ticks` **1.04×** (`263.49M → 254.44M`), `mm_tlb_transactions` **-20.0%**, `vma_lookups` **-32.3%**, `execve` **1.05×**, `mmap` **1.12×**, `park_lock` wait **-86.2%**, `tasklist` wait **-54.4%**.
  - `vfs_bench`: `vma_lookups` **-99.8%** (`36,914 → 92`), `park_lock` cont **-89.6%** (`326 → 34`) / wait **-72.0%**, `runq` cont **-91.2%**, `vfs_unlink` **1.16×**, `vfs_mixed` **1.15×**, `newfstatat` **1.12×**, `renameat2` **1.10×**.
  - `futex_stress`: `vma_lookups` **-85.3%** (`10,911 → 1,599`), `tasklist` cont **-38.5%** / wait **-43.1%**, `runq` wait **-51.7%**.
  - `mm_bench`: `phase_a_lookups0` `1 → 0`, `phase_a_lookup_steps` **1.27×**, `phase_a_lookups` **1.15×**.
- **Gate Results**:
  - Gate 0: `--gate-strict` vs `gen-10` (0 regressions), 0 Rust kernel warnings, `make check check-docs check-driver-dma-paths check-x86-drvmod-isa` — **ALL PASS**.
  - Gate 1: Dual C/Rust alternate build (`MUTEX_STATE_IMPL=c WAIT_QUEUE_IMPL=c RW_MUTEX_IMPL=c COMPLETION_IMPL=c DENTRY_IMPL=c SLAB_IMPL=c PFA_IMPL=c NET_STACK=native SCHED_FAIR_IMPL=c`), `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, 5 cross-arch builds (`aarch64`, `riscv64`, `arm32`, `riscv32`, `loongarch64`) + `armv7m` MCU/NOMMU — **ALL PASS**.
  - Gate 2 & 3: `smoke-x86_64`, UBSAN SMP=4 KVM 8/8 PASS, paired interleaved KVM A/B 64/64 PASS — **ALL PASS**.

---

### Gen-12 (`gen-12`) — Per-CPU Sharded `vfile` Cache/Registry, Targeted Mount Dcache Invalidation, Seqlock `time_meta`, Fast Path-At/Rename/Close & VFS/FS Modularization
- **Commits**:
  1. **Per-CPU sharded `vfile` cache/registry, final-put unlink & fast local close** (`63d3381f`): Replaced global `g_vfile_cache` / `g_vfile_registry` / `g_vfile_registry_lock` in `kernel/fs/file.c` with 8 cacheline-aligned per-CPU `vfile_shard_t` shards (`VFILE_SHARD_CACHE_LIMIT=32`, 0 under `CONFIG_NATIVE_FLAT_FILES`), storing `shutdown_shard` in existing 1-byte pad in `vfile_t` (0 size growth); single-lock `vfile_alloc()` cache hit skipping 511 trailing bytes of `path[512]`, final-put unlink in `vfile_put_ref_only()` eliminating registry lock in `vfile_free()`, lock-free `vfile_finalize_done()`, single-instruction `fetch_add` in `vfile_allocate_identity()`, and fast local `vfile_backend_close()` bypassing mutex + Rust FFI when non-UXFS/non-deferred/non-shutdown.
  2. **Targeted per-mount dcache invalidation & seqlock `time_meta` reads** (`270f8dad`): Extended `a20_dcache_drop_chain()` (`dcache_state.rs`) with `target_mnt` filtering, added `vfs_dcache_invalidate_mount()` (O(1) lock-free exit when `mnt->dcache_entries == 0`) and single-lookup `vfs_dcache_set()` for `O_CREAT`, wired `vfs_umount_execute_ops::invalidate_dcache(mnt)` (`mount_state.rs`, `mount_ops.c`), and added `g_time_meta_seq` seqlock + bounded lock-free `vfs_time_meta_read_lockless()` in `stat_perm.c`.
  3. **Fast path-at/open/rename, fence-free fdtable notify & uninit Rust scratch** (`5fb5c084`): Added single-copy `syscall_user_path_at()` (`syscall_common.c`, wired across `sys_fs.c`/`sys_path.c`), eliminated `__ATOMIC_SEQ_CST` (`mfence`) on every `close()`/`dup2()` in `fdtable.c` by sampling `readiness_waiters` under `files->lock`, replaced `vfs_mount_vfile_get/put` CAS loops with single `fetch_add`/`fetch_sub`, replaced `[0u8; SCRATCH]` stack zeroing in `path_state.rs` & `mutate_state.rs` with `MaybeUninit` and skipped `join`/`normalize` FFI hops when already normalized, and added simple-abs open & same-dir non-sticky rename fast paths in `vfs.c`.
  4. **VFS/FS/ABI modularization & deduplication** (`940e62d3`): Extracted `kernel/fs/dual_abi_resource_test.c` (`dual_abi_wait_test.c` `<2,000 SLOC`), `kernel/fs/procfs/procfs_maps.c` (`procfs_render.c` `<1,000 SLOC`), and `kernel/abi/native/sys_native_uxfs.c` (`sys_native_fs.c` `<1,000 SLOC`); decomposed `vfs_open_impl`, `vfs_open_ref_core`, `vfs_readlinkat`, `vfs_sendfile`, `readiness_wait_files_once`, `sys_writev`, `a20_open_sideeffect_test_run`, and `a20_resource_accounting_test_run`; deduplicated `fdtable_close_on_exec`/`fdtable_close_all_fds`, `sys_pread64`/`sys_pwrite64`, `sys_readv`/`sys_writev`, `mount_ops.c` mount builders, `vfs_init()` boot mounts, and `syscall_impl.h`.
- **Static & Structural Deltas (`gen-11` → `gen-12`, `tools/evo/baselines/gen-12-static.json`, strict gate: 0 regressions)**:
  - `kernel.sloc`: **`448,971 → 448,968 (-3)`**
  - `kernel.files_over_1000_sloc`: **`76 → 74 (-2)`** (`procfs_render.c`, `sys_native_fs.c` `<1,000`)
  - `kernel.files_over_2000_sloc`: **`9 → 8 (-1)`** (`dual_abi_wait_test.c` `<2,000`)
  - `kernel.fn_over_100_sloc`: **`195 → 186 (-9)`**
  - `kernel.fn_cc_over_25`: **`454 → 449 (-5)`**
  - `kernel.max_fn_sloc`: `283 → 283` (SAME); `kernel.max_fn_cc`: `73 → 73` (SAME)
  - `kernel.ffi_extern_c_fns`: `2,320 → 2,320` (SAME); `build.impl_selector_count`: `45` (100% preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`, `NR_CPUS=4`): `.text`: `6,826,378 → 6,832,090 B`, `.data`: `141,160 → 140,968 B (-192 B)`, `.bss`: `13,707,112 → 13,707,112 B (+0 B)`.
- **Paired Interleaved KVM A/B Runtime (`gen-11` vs `gen-12`, `SMP=4`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-12-runtime-compare-x86_64.json`)**:
  - `vfs_bench`: wall **1.35× faster** (`0.084s → 0.062s`), `renameat2` (`sys_276`) **1.36×** (`11.52M → 8.50M` ticks, `vfs_rename_pair` **1.19×** `8.30 → 6.97 µs`), `vfs_mixed` **1.14×** (`3.44 → 3.02 µs`), `vfs_create` **1.09×** (`10.56 → 9.66 µs`), `close` (`sys_57`) **1.19×** (`720K → 603K` ticks, every cand run beat every base run), `fstatat` (`sys_79`) **1.05×** (`8.75M → 8.30M`), `mount_umount` **1.04×**, `proc_net_tcp` **1.04×**, `proc_maps` **1.03×**.
  - `procfs_stress`: wall **1.17× faster** (`0.073s → 0.062s`), `sys_1010` **1.37×** (`11.03M → 8.03M`), `close` (`sys_57`) **1.09×**.
  - `net_stress`: wall **2.23× faster** (`0.094s → 0.042s`), `window_elapsed_ticks` **1.45×** (`86.8M → 59.9M`), `read` (`sys_63`) **1.82×**, `write` (`sys_64`) **1.38×**.
  - `exec_bench`: wall **1.09× faster** (`0.248s → 0.227s`), `execve` (`sys_221`) **1.03×**, `openat` (`sys_56`) **1.06×**, `exec_best_median_ns` `514.2 → 507.3 µs`.
  - `mm_stress`: wall **1.02×**, `munmap` (`sys_215`) **1.12×**, `mmap` (`sys_222`) **1.08×**, lock wait **1.24× lower** (`16,691 → 13,452`).
  - `futex_stress`: `tasklist` lock wait **2.78× lower** (`10,009 → 3,606`).
- **Gate Results**:
  - Gate 0: `--gate-strict` vs `gen-11` (0 regressions), 0 Rust kernel warnings, 39/39 Rust unit tests (`dcache_state` 7/7, `mount_state` 20/20, `path_state` 7/7, `mutate_state` 5/5), `make check check-docs check-driver-dma-paths check-x86-drvmod-isa` — **ALL PASS**.
  - Gate 1: Dual C/Rust alternate build (`FDTABLE_STATE_IMPL=c MUTEX_STATE_IMPL=rust WAIT_QUEUE_IMPL=rust RW_MUTEX_IMPL=rust COMPLETION_IMPL=rust`), `CONFIG_DUAL_ABI_WAIT_TEST=1` build, `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, all 6 CI kernel arches (`x86_64`, `aarch64`, `riscv64`, `arm32`, `riscv32`, `loongarch64`) — **ALL PASS**.
  - Gate 2 & 3: `smoke-x86_64`, UBSAN SMP=4 KVM 8/8 PASS, paired interleaved KVM A/B 64/64 PASS — **ALL PASS**.

---

### Gen-13 (`gen-13`) — Absent-Range `tlb_lock` Bypass (`mprotect`/`munmap`/`brk`/`MAP_FIXED`), Fresh-MM TLB Flush Elimination, Batched Resident Fault-Around, Single-Lock Exit Parent Wake & `sched_ctl.c` Split
- **Commits**:
  1. **Absent-range `tlb_lock` bypass, per-`mm` huge check, fresh-`mm` TLB gen=0 & monotonic CAS** (`c268cc36`, refined in `f88bd522`): Added `tlb_inflight` and `mm->lock`-owned `tlb_bypass_*` fields to `mm_struct_t` (packing flags into existing 2-byte pad); bypassed `mm->tlb_lock` on absent `mm_mprotect()` (with race-safe `mm_tlb_invalidate_range()` fallback if `mm_fault_from_status()` installs a leaf concurrently), absent `mm_munmap()` / `proc_munmap()`, non-shrinking `mm_brk()`, and absent `MAP_FIXED` `proc_mmap()` (resolving file refs outside `mm->lock`); initialized fresh `mm->tlb_generation = 0` in `mm_arch_context_set()` (quarantined ASID/PCID + fresh `pgdir` eliminate redundant first-entry `INVPCID`/`CR3` flushes); switched `mm_tlb_publish_generation()` to monotonic CAS; switched `a20_mprotect_demote_range()` from global `mm_huge_install_count` to per-`mm` `had_huge_mapping` / `tlb_bypass_active`, hoisted `pt_meta_t` lookup in `a20_mprotect_leaf_run()` and `mm_munmap_retire_run()`, and replaced stack zeroing in `munmap_txn.rs` with `MaybeUninit`.
  2. **Unpublished ELF/destroy TLB bypass & batched resident file fault-around** (`72902ee7`): Skipped `mm_tlb_invalidate_begin/finish` in `elf.c::map_fd_segment_lazy()` for unpublished non-overlapping `mm` and in `vm.c::mm_destroy_impl()` when `refcount == 0 && active_cpus == 0 && pt_readers == 0` via shared `mm_tlb_drain_unpublished()`; added `page_cache_get_resident_run()` (single IRQ-save bracket + lock-free empty-bucket break) and capped `file_fault_around_pages()` at the first already-present PTE in the covering level-0 table.
  3. **Single-`tasklist_lock` parent wake on process exit** (`e152d212`): Exposed `fs_locks_has_active()` / `vfs_has_process_locks()` (including MCU stubs) and folded `exit_wake_parents_locked()` into the first `tasklist_lock` hold in `exit_parent_bookkeeping()` whenever no active POSIX file locks or hyp-bridge descriptors require unlocked release.
  4. **Scheduler & dual-ABI test modularization** (`9f2bdd78`): Extracted `kernel/proc/sched_ctl.c` (`sched.c`: `2,615 → 1,847 SLOC`, dropping `files_over_2000_sloc` `8 → 7`, wired into `components/trim.toml` + `components/trim.mk` with 0 makefile SLOC growth); extracted `kernel/fs/dual_abi_handoff_test.c` and deduplicated `kernel/fs/dual_abi_wait_test.c` (`<1,000 SLOC`, dropping `files_over_1000_sloc` `74 → 73`); decomposed `elf_map_fd_vma`, `exit_finish_group_cleanup`, and `mprotect_refresh_absent_meta`.
- **Static & Structural Deltas (`gen-12` → `gen-13`, `tools/evo/baselines/gen-13-static.json`, strict gate: 0 regressions)**:
  - `kernel.sloc`: **`448,968 → 448,935 (-33)`**
  - `kernel.files_over_1000_sloc`: **`74 → 73 (-1)`** (`dual_abi_wait_test.c` `<1,000`)
  - `kernel.files_over_2000_sloc`: **`8 → 7 (-1)`** (`sched.c` `2,615 → 1,847 SLOC`)
  - `kernel.fn_over_100_sloc`: **`186 → 181 (-5)`**
  - `kernel.fn_cc_over_25`: **`449 → 447 (-2)`**
  - `kernel.max_fn_sloc`: `283 → 283` (SAME); `kernel.max_fn_cc`: `73 → 73` (SAME)
  - `kernel.ffi_extern_c_fns`: `2,320 → 2,320` (SAME); `build.impl_selector_count`: `45` (100% preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`, `NR_CPUS=4`): `.text`: `6,832,026 → 6,838,322 B`, `.data`: `140,968 → 140,968 B (+0 B)`, `.bss`: `13,707,112 → 13,707,112 B (+0 B)`.
- **Paired Interleaved KVM A/B Runtime (`gen-12` vs `gen-13`, `SMP=4`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-13-runtime-compare-x86_64.json`)**:
  - `exec_bench`: **`mm_tlb_converge_flushes` `1,178 → 0` (eliminated)**, **`mm_tlb_transactions` 3.00× lower** (`4,713 → 1,572`), **`page_cache_scan_calls` 1.47× lower** (`169,006 → 115,287`), `exec_that_mean_ns` **1.17× faster** (`566.9 → 484.6 µs`), `exec_best_median_ns` **1.06×** (`506.3 → 477.0 µs`), `exec_that_min_ns` **1.07×** (`458.0 → 427.2 µs`), `munmap` (`sys_215`) **1.30×**.
  - `procfs_stress`: **`mm_tlb_transactions` 6.95× lower** (`834 → 120`), `mm_tlb_converge_flushes` **7.00× lower** (`7 → 1`), wall **1.24× faster** (`0.105s → 0.085s`), `munmap` (`sys_215`) **1.27×**, `mmap` (`sys_222`) **1.15×**.
  - `mm_stress`: **`mm_tlb_transactions` 1.40× lower** (`8,945 → 6,380`), `mm_tlb_converge_flushes` **`12 → 0`**, **`park_lock` wait 1.61× lower** (`7,590 → 4,704`, cont `801 → 598`), **`runq` wait 1.65× lower** (`7,717 → 4,676`, cont `570 → 478`).
  - `futex_stress`: **`tasklist` wait 1.88× lower** (`12,758 → 6,779`, cont `46 → 28`), `mm_tlb_transactions` **1.86× lower** (`197 → 106`), `mm_tlb_converge_flushes` **5.44× lower** (`117 → 22`), `mm_fork_ticks` **1.19× faster**.
  - `vfs_bench`: wall **1.32× faster** (`0.083s → 0.063s`), `vfs_mixed` **1.12×**, `vfs_create` **1.09×**, `mm_tlb_transactions` **2.67× lower** (`8 → 3`), `mm_tlb_converge_flushes` **`3 → 0`**.
  - `vfs_concurrency` / `net_stress`: `mm_tlb_transactions` **2.33×** (`14 → 6`) / **1.77×** (`46 → 26`) lower; `net_stress` `runq` wait **1.97× lower** (`315 → 160`).
- **Gate Results**:
  - Gate 0: `--gate-strict` vs `gen-12` (0 regressions), `test_eevdf_empty_queue` + `test_task_exit_host` (5/5) + `make check check-docs check-driver-dma-paths check-x86-drvmod-isa check-trim-registry` — **ALL PASS**.
  - Gate 1: Dual C/Rust alternate build (`FDTABLE_STATE_IMPL=c MUTEX_STATE_IMPL=rust WAIT_QUEUE_IMPL=rust RW_MUTEX_IMPL=rust COMPLETION_IMPL=rust`), `CONFIG_DUAL_ABI_WAIT_TEST=1` build, MCU `armv7m` (`PROFILE=mcu MCU_SHARED_KERNEL=1`), `CONFIG_UBSAN=0` & `CONFIG_UBSAN=1`, all 6 CI kernel arches (`riscv64`, `loongarch64`, `aarch64`, `x86_64`, `arm32`, `riscv32`) — **ALL PASS**.
  - Gate 2 & 3: `smoke-x86_64`, UBSAN SMP=4 KVM 8/8 PASS (+ refined 5/5 PASS), paired interleaved KVM A/B 64/64 PASS — **ALL PASS**.

---

### Gen-14 (`gen-14`) — Zero-Walk Absent `mprotect`/`munmap`, Fork Known-VMA & 8-Page Batched `copy_from_user`, Direct BSD TCP RX Prealloc, O(1) Errno Map, `socket_inet_send.c` Split & Global SLOC/CC Ceiling Drop
- **Commits**:
  1. **Zero-walk absent `mprotect`/`munmap`, fork `known_vma` batching, anon segtab skip & unified 8-page resident `usercopy`** (`deac17fd`): Skipped `mm_pt_unannotate_seg()` on `!seg_dispatchable(m)` anonymous VMAs in `mmap.c`; extended `mm_mprotect_range_absent_locked()` to return `2` when no present PTEs or non-`MM_ST_INVALID` status sidecars exist for O(1) short-circuit in `a20_mprotect_leaf_run()` plus merged coverage+policy VMA scan in `mprotect_txn.rs`; set `mm->tlb_bypass_active = 2` for O(1) short-circuit in `a20_munmap_{file,anon}_run()` and `a20_munmap_leaf_probe()`; threaded `known_vma` through fork COW cloning in `cow.c`/`cow_clone.rs` with batched `mm_tlb_note_change()`; unified `usercopy_rw_resident_locked()` + `usercopy_rw_buffer()` (`USERCOPY_RESIDENT_PAGES = 8`) for both `copy_to_user` and `copy_from_user`, deferring `mm_get`/`mm_destroy` to the fault slow path.
  2. **Direct BSD TCP RX prealloc, uninit `WakeQ`, and O(1) BSD errno table** (`6c6e4ed7`, tidied in `c9f5f589`): Added `net_msg_alloc_buf()` and `net_enqueue_msg_prealloc_locked_meta()` (`socket_queue.c`, `socket_internal.h`) with `BSD_RX_CHUNK=32768` and zero-memset `fill_recv_meta()` when `!pinfo.valid` in `kernel/net/backends/bsd/transport.c` (direct BSD TCP receive without `rx_stream` copy or IRQ-off `kmalloc` inside `s->lock`); replaced 2 KiB stack memset in `socket_recv.rs` with `WakeQ::uninit()` + split `recv_once` (`CC=73 → <=25`); replaced 70-case `bsd_errno_from_bsd()` switch in `protocol_socket.c` with an O(1) `bsd_to_linux[]` lookup table (`CC=71 → 6`, `-51` SLOC).
  3. **lwIP `socket_inet_send.c` extraction** (`c7e86049`, `5c7d8de3`): Extracted `kernel/net/backends/lwip/socket_inet_send.c` to bring `socket_inet.c` below 2,000 SLOC (`files_over_2000_sloc: 7 → 6`).
  4. **Global top-SLOC & top-CC decomposition** (`b278a8ed`): Decomposed 14 files (`uefi_memory.c`, `program.c`, `framebuffer.c`, `input_mux.c`, `rtw89_broker.c`, `wcn7850_qmi.c`, `surface_wcn_platform.c`, `driver_lifecycle_test.c`, `reflink.rs`, `btrfs_image.rs`, `main.c`, `mprotect.c`, `tcp_out.c` with `struct tcp_write_ctx`, `keyring.rs`), dropping global `max_fn_sloc: 283 → 212` and `max_fn_cc: 73 → 62`.
  5. **MCU `wait_timer` capacity restore, `BRINGUP` banner guard & MCU futex BSS trim** (`9725a731`): Restored `A20_WAIT_TIMER_STORAGE_CAPACITY=$(RUST_WAIT_TIMER_CAPACITY)` in `tools/mk/rust-kernel.mk` (+0 lines/SLOC; restored `qemu-riscv32-mcu` `wait_timer.o` BSS from 196 KiB to 800 B), guarded `kernel_print_welcome_banner()` for `BRINGUP`, and guarded 64-byte `futex_bucket_t` alignment with `#ifndef CONFIG_MCU`.
- **Static & Structural Deltas (`gen-13` → `gen-14`, `tools/evo/baselines/gen-14-static.json`, strict gate: 0 regressions)**:
  - `kernel.sloc`: **`448,935 → 448,909 (-26)`**
  - `kernel.files_over_1000_sloc`: `73 → 73` (SAME)
  - `kernel.files_over_2000_sloc`: **`7 → 6 (-1)`** (`socket_inet.c` `<2,000`)
  - `kernel.fn_over_100_sloc`: **`181 → 169 (-12)`**
  - `kernel.fn_cc_over_25`: **`447 → 444 (-3)`**
  - `kernel.max_fn_sloc`: **`283 → 212 (-71, -25.1%)`**
  - `kernel.max_fn_cc`: **`73 → 62 (-11, -15.1%)`**
  - `kernel.ffi_extern_c_fns`: `2,320 → 2,320` (SAME); `build.impl_selector_count`: `45` (100% preserved)
- **Paired Interleaved KVM A/B Runtime (`gen-13` vs `gen-14`, `SMP=4`, `pairs=2`, `CONFIG_UBSAN=0`, 64/64 PASS, `tools/evo/baselines/gen-14-runtime-compare-x86_64.json`)**:
  - `mm_stress`: **`mm_pt_lock_acquires` 4.12× lower** (`88,440 → 21,457`, -75.7%), **`mprotect` (`sys_226`) 3.18× faster** (`226.44M → 71.17M` ticks), **`munmap` (`sys_215`) 2.71× faster** (`96.15M → 35.48M`), **`mmap` (`sys_222`) 1.76× faster**, `mm_destroy_calls` **5.10× lower** (`418 → 82`), `mm_tlb_transactions` **1.18× lower** (`6,257 → 5,304`), wall **1.09×** (`0.509s → 0.467s`), `elapsed_ticks` **1.07×** (`503.29M → 470.23M`).
  - `exec_bench`: `mm_pt_lock_acquires` **1.12× lower** (`55,695 → 49,819`), `vma_lookups` **1.13× lower** (`37,214 → 32,888`), `mm_fork_batch_ticks` **1.69× faster** (`12.20M → 7.21M`), `mm_fork_ticks` **1.64× faster**, `mmap` (`sys_222`) **2.10× faster**, `exec_best_median_ns`: `472.5 µs` (`min`: `427.9 µs`).
  - `net_stress`: **`mm_destroy_calls` 39.11× lower** (`1,095 → 28`), `mm_destroy_ticks` **2.25× lower** (`775.2K → 344.5K`), **`mm_pfa_lock_acquires` 1.79× lower** (`1,222 → 684`), `write` (`sys_64`) **1.08× faster**, `vma_lookups` **1.39× lower** (`305 → 219`).
  - `procfs_stress`: `mm_pt_lock_acquires` **1.48× lower** (`2,744 → 1,852`), `mm_pfa_lock_acquires` **1.17× lower**, `elapsed_ticks` **1.13× faster** (`86.36M → 76.25M`), `openat` **1.11×**, `close` **1.26×**, `munmap` **1.28×**, `mmap` **1.20×**.
  - `vfs_bench`: `mm_destroy_calls` **2.47× lower** (`673 → 273`), `mm_destroy_ticks` **1.74× lower**, `vma_lookups` **1.35× lower**, `vfs_create` **1.26×** (`p99` **1.33×**), `vfs_read` **1.21×**, `vfs_stat` **1.08×**, wall **1.13×** (`0.094s → 0.083s`).
  - `mm_bench`: `elapsed_ticks` **1.38× faster** (`0.67M → 0.49M`), `phase_a_ns` **1.37×** (`558.5 → 407.1 µs`), `mm_destroy_calls` `3 → 1`.
  - `futex_stress` / `vfs_concurrency`: `vma_lookups` **2.24×** (`1,599 → 715`) / **1.64×** (`128 → 78`) lower; wall `1.00×` / `0.97×`.
- **Gate Results**:
  - Gate 0: `--gate-strict` vs `gen-13` (0 regressions), `make check check-docs check-driver-dma-paths check-x86-drvmod-isa check-trim-registry`, `test_eevdf_empty_queue` + `test_task_exit_host` (5/5) + `socket_recv` (14/14) + `btrfs_engine` `-D warnings` — **ALL PASS**.
  - Gate 1: C-alternates + `CONFIG_DRIVER_LIFECYCLE_TEST=y` (`NET_SOCKET_QUEUE_IMPL=c NET_SOCKET_RECV_IMPL=c MM_MPROTECT_TXN_IMPL=c MM_COW_CLONE_IMPL=c`), `NET_STACK=lwip` & `NET_STACK=native`, `surface-wcn7850.a20drv` (`aarch64-efi`), `armv7m` MCU (`PROFILE=mcu MCU_SHARED_KERNEL=1`), `qemu-riscv32-mcu`, all 6 CI kernel arches (`riscv64`, `loongarch64`, `aarch64`, `x86_64`, `arm32`, `riscv32`) — **ALL PASS**.
  - Gate 2 & 3: `smoke-x86_64`, UBSAN SMP=4 KVM 8/8 PASS + post-tidy UBSAN `net_stress` PASS, paired interleaved KVM A/B 64/64 PASS — **ALL PASS**.

---

### Gen-15 (`gen-15`) — Lock-Free Absent `mprotect`/`munmap`, Demand-Paged Initial Stack, Warm Single-Lock File Faults, Lock-Free Empty `xattr` & Global `<200 SLOC` / `<=57 CC` Ceiling
- **Commits**:
  1. **Lock-free absent `mprotect`/`munmap`, demand-paged initial stack, warm single-lock file faults & lock-free empty `xattr`** (`c0ff772f`): Added `has_anon_virt` flags in existing struct padding of `pt_meta_t` (`pt.h`) and `mm_struct_t` (`vm.h`, propagated through `elf.h`/`elf.c`/`exec.c`/`proc.c`) to skip `mm_fault_from_status()` PT walks/MCS locks on demand faults and scan leaf page tables lock-free under `mm->lock` in `mprotect.c` & `munmap.c` when `!meta->has_anon_virt` (and pre-scan present/swap slots before locking when `has_anon_virt == 1`); demand-paged the initial user stack in `elf.c::map_stack()` (eagerly mapping only the top 4 KiB page while keeping the full 32-page `VM_ANON | VM_STACK` VMA, guarding `demand_fault_stack()` with `&& !vma`); folded ELF header + phdr reads into one 1 KiB stack `vfs_pread` in `elf_rust_load_planned()`; pinned `vfile` once in `exec_open_and_check()` (`exec.c`); added atomic `g_xattr_count` lock-free empty fast path in `xattr.c`; added `page_cache_get_resident_window()` (aligned 16-page single-IRQ-bracket scan) and single-`mm->lock` `demand_fault_try_file_warm_locked()` in `fault.c` while guarding `present_fault_try_shared_write()` with `MM_UC_HAS_SHARED_FILE`.
  2. **Global top-SLOC (`<200`) & top-CC (`<=57`) decomposition + uninit `WakeQ`/`UnixView`** (`1afa86a8`): Decomposed top global SLOC/CC functions across 17 files (`dhcp.c`, `sys_policy.rs`, `ntsync.c`, `virtio_gpu.c`, `tcp.c`, `x86_64_loader.c`, `task.c`, `vmsvga.c`, `vfs/file.c`, `reliable.c`, `socket.c`, `btrfs/file.rs`, `socket_sendto.rs`, `netfilter_nat.rs`, `btrfs/chunk.rs`, `socket_unix.rs`), bringing global `max_fn_sloc` below 200 across all ~19,100 kernel functions (`212 → 186`) and `max_fn_cc` to `57` (`62 → 57`), and eliminated `WakeQ` (2 KiB) / `UnixView` / `sockaddr` stack zeroing via `MaybeUninit` in `socket_sendto.rs` and `socket_unix.rs`.
- **Static & Structural Deltas (`gen-14` → `gen-15`, `tools/evo/baselines/gen-15-static.json`, strict gate: 0 regressions)**:
  - `kernel.sloc`: **`448,909 → 448,866 (-43)`**
  - `kernel.files_over_1000_sloc`: `73 → 73` (SAME); `kernel.files_over_2000_sloc`: `6 → 6` (SAME)
  - `kernel.fn_over_100_sloc`: **`169 → 156 (-13)`**
  - `kernel.fn_cc_over_25`: **`444 → 441 (-3)`**
  - `kernel.max_fn_sloc`: **`212 → 186 (-26, first time < 200)`**
  - `kernel.max_fn_cc`: **`62 → 57 (-5)`**
  - `kernel.ffi_extern_c_fns`: `2,320 → 2,320` (SAME); `build.impl_selector_count`: `45` (100% preserved)
  - `x86_64` `kernel.elf` (`CONFIG_UBSAN=0`, `NR_CPUS=4`): `.text`: `6,611,882 → 6,613,586 B` (+1,704 B), `.data`: `140,968 B` (+0 B), `.bss`: `13,703,016 B` (+0 B).
- **Paired Interleaved KVM A/B Runtime (`gen-14` vs `gen-15`, `SMP=4`, `pairs=2`, `CONFIG_UBSAN=0`, 64/64 PASS, `tools/evo/baselines/gen-15-runtime-compare-x86_64.json`)**:
  - `exec_bench`: wall **1.18×** (`0.282s → 0.238s`), `window_elapsed_ticks` **1.16×** (`275.5M → 238.0M`), `exec_best_median_ns` **1.11×** (`473.0 → 424.7 µs`), `exec_that_mean_ns` **1.12×** (`479.4 → 429.8 µs`), `execve` (`sys_221`) **1.34×** (`79.31M → 59.03M`), `mm_pt_lock_acquires` **1.38× lower** (`49,821 → 36,088`), `mm_fork_batch_ticks` **1.16×**, `mm_destroy_ticks` **1.15×**.
  - `vfs_bench`: `vfs_stat` **1.33×** (`4.37 → 3.28 µs`, `p50` **1.56×** `3.60 → 2.31 µs`), `vfs_rename_pair` **1.31×** (`8.49 → 6.48 µs`, `p50` **1.43×**), `vfs_mount_umount` **1.14×** (`29.24 → 25.65 µs`), `vfs_unlink` **1.12×**, `vfs_proc_maps_p99` **2.64×** (`33.5 → 12.7 µs`), `mm_pt_lock_acquires` **1.32× lower**, `vma_lookups` **1.36× lower**.
  - `procfs_stress`: wall **1.70×** (`0.105s → 0.062s`), `window_elapsed_ticks` **1.69×** (`102.3M → 60.5M`), `openat` **1.75×**, `close` **1.77×**, `execve` **1.65×**, `mm_destroy_ticks` **1.38×**.
  - `net_stress`: wall **1.15×** (`0.086s → 0.075s`), `window_elapsed_ticks` **1.11×**, `mm_pt_lock_acquires` **1.23× lower**, `mm_destroy_ticks` **1.47×**, `vma_lookups` **1.24× lower**.
  - `mm_bench`: `phase_a_ns` (`madv_128M`) **1.08×** (`543.6 → 501.7 µs`), `phase_b_mean_ns` **1.08×** (`1.965 → 1.820 ms`), `window_elapsed_ticks` **1.08×**.
  - `mm_stress`: `mm_pt_lock_acquires` **1.43× lower** (`21,742 → 15,153`), `sched_yield` (`sys_124`) count **3.31× lower** (`4,832 → 1,460`).
  - `futex_stress`: `mm_fork_map_ticks` **1.72×**, `mm_fork_batch_ticks` **1.49×**, `vma_lookups` **1.66× lower**, `mm_pt_lock_acquires` **1.22× lower**.
- **Gate Results**:
  - Gate 0: `--gate-strict` vs `gen-14` (0 regressions), `make check check-docs check-driver-dma-paths check-x86-drvmod-isa check-trim-registry`, Rust host tests (`sys_policy.rs` 16/16, `socket_sendto.rs` 14/14, `socket_unix.rs` 21/21, `netfilter_nat.rs` 5/5) — **ALL PASS**.
  - Gate 1: Conditional builds (`NET_STACK=native`, `NET_STACK=lwip`, `NETFILTER_REWRITE_IMPL=c`, `x86_64-uefi-loader` `BOOTX64.EFI`), all 6 CI kernel arches (`riscv64`, `loongarch64`, `aarch64`, `x86_64`, `arm32`, `riscv32`) — **ALL PASS**.
  - Gate 2 & 3: `smoke-x86_64`, `CONFIG_UBSAN=1` SMP=4 KVM 8/8 PASS (0 UBSAN/panic), paired interleaved KVM A/B 64/64 PASS — **ALL PASS**.

---

## 3. Cumulative Evolution Summary (`Gen-0` → `Gen-15`)

### Structural & Build Metrics (`gen-0` `ebce583d` → `gen-15` `1afa86a8`, strict Pareto gate: 0 regressions)

| Category | Metric | `gen-0` (`ebce583d`) | `gen-15` (`1afa86a8`) | Delta / Speedup |
| :--- | :--- | ---: | ---: | ---: |
| **Build System** | `make -n ARCH=x86_64 kernel-only` (med of 3) | 4.815 s | **0.185 s** | **26.0× faster** |
| | `tools/mk/rust-kernel.mk` lines / SLOC / `rustc` refs | 4,734 / 4,136 / 185 | **354 / 281 / 14** | **-92.5% / -93.2% / -92.4%** |
| | `Makefile` lines / SLOC / `all_mk_sloc` | 4,031 / 3,151 / 10,731 | **3,517 / 2,746 / 6,487** | **-12.8% / -12.9% / -39.5%** |
| | `build.dup_top_assigns` / `impl_selector_count` | 2 / 45 | **0 / 45** | **-100% / 100% preserved** |
| **Kernel Code** | `kernel.sloc` | 450,272 | **448,866** | **-1,406** |
| | `kernel.files_over_1000_sloc` / `files_over_2000_sloc` | 90 / 13 | **73 / 6** | **-17 (-18.9%) / -7 (-53.8%)** |
| | `kernel.fn_over_100_sloc` / `fn_cc_over_25` | 272 / 542 | **156 / 441** | **-116 (-42.6%) / -101 (-18.6%)** |
| | `kernel.max_fn_sloc` | 586 | **186** | **-400 (-68.3%, <200)** |
| | `kernel.max_fn_cc` | 280 | **57** | **-223 (-79.6%)** |
| | `kernel.ffi_extern_c_fns` | 2,337 | **2,320** | **-17** |
| **Hygiene & Size** | `x86_64` kernel Rust compiler warnings | 19 | **0** | **-100% (ZERO warnings)** |
| | `x86_64` `kernel.elf` `.text` / `.data` (`CONFIG_UBSAN=0`, `NR_CPUS=4`) | 6,614,810 / 142,504 B | **6,613,586 / 140,968 B** | **-1,224 B / -1,536 B** |

### Cumulative Paired KVM A/B Runtime (`41edbed0` SMP-Boot-Fixed Gen-0 Anchor → `gen-15`, `SMP=4`, `CONFIG_UBSAN=0`, `pairs=2`, 64/64 PASS, `tools/evo/baselines/gen-0-vs-gen-15-runtime-compare-x86_64.json`)

| Workload | Metric | Anchor (`41edbed0`) | `gen-15` | Speedup / Reduction |
| :--- | :--- | ---: | ---: | ---: |
| **SMP Boot** | `gen-0` (`ebce583d`) → `41edbed0` → `gen-15` (32-boot med) | 62–152s+ (`gen-0`) / 3.045 s (`41edbed0`) | **3.029 s** | **>20× vs `gen-0`** / 1.01× vs `41edbed0` |
| **Block DMA** | `.a20drv` block bounce copies (`virtio_blk`, Gen-4 verified) | 19.3 MB | **0 B** | **-100% (zero bounce)** |
| **`mm_bench`** | `window_elapsed_ticks` / `phase_a_lookups0` / `phase_a_steps0` | 1,591,890 / 9 / 27 | **624,580 / 2 / 11** | **2.55× / 4.50× / 2.45×** |
| **`exec_bench`** | Wall / `elapsed_ticks` / `exec_best_median_ns` / `min_ns` | 0.279 s / 280.9M / 611.5 / 573.0 µs | **0.231 s / 227.7M / 435.2 / 380.4 µs** | **1.21× / 1.23× / 1.41× / 1.51×** |
| | `execve` / `mmap` / `mm_destroy_ticks` | 85.99M / 2.96M / 33.38M | **56.83M / 1.64M / 14.30M** | **1.51× / 1.81× / 2.33×** |
| | `mm_tlb_transactions` / `converge_flushes` / `fork_scalar` / `vma_lookups` / `pt_locks` | 5,890 / 1,178 / 3,534 / 87,119 / 58,047 | **1,572 / 0 / 0 / 32,902 / 36,088** | **3.75× / 0 / 0 / 2.65× / 1.61×** |
| **`vfs_bench`** | Wall / `elapsed_ticks` / `vma_lookups` | 0.125 s / 123.4M / 37,180 | **0.073 s / 70.5M / 50** | **1.72× / 1.75× / 743.6×** |
| | `vfs_rename_pair` avg / `p50` / `vfs_mixed` avg / `p99` | 25.03 / 23.42 / 9.02 / 36.82 µs | **6.97 / 6.60 / 2.82 / 3.92 µs** | **3.59× / 3.55× / 3.20× / 9.40×** |
| | `vfs_create` / `vfs_mount_umount` (`p50`) / `vfs_stat` (`p50`) / `vfs_unlink` / `vfs_read` | 20.8 / 48.8 (33.7) / 5.94 (5.01) / 5.54 / 13.67 µs | **10.7 / 25.0 (11.0) / 3.43 (2.47) / 3.45 / 9.59 µs** | **1.94× / 1.95× (3.06×) / 1.73× (2.03×) / 1.61× / 1.43×** |
| | `park_lock` wait / `runq` wait | 4,339 / 1,115 | **0 / 0** | **-100% / -100%** |
| **`mm_stress`** | Wall / `elapsed_ticks` / `mmap` (`sys_222`) / `mprotect` (`sys_226`) | 0.653 s / 654.3M / 212.5M / 191.5M | **0.520 s / 519.1M / 17.4M / 109.4M** | **1.26× / 1.26× / 12.24× / 1.75×** |
| | `mm_pt_lock_acquires` / `mm_tlb_transactions` / `mm_destroy_calls` / `mm_destroy_ticks` | 84,856 / 13,200 / 876 / 446.3K | **14,466 / 5,646 / 82 / 192.0K** | **5.87× / 2.34× / 10.68× / 2.32×** |
| **`net_stress`** | Wall / `elapsed_ticks` / `read` (`sys_63`) / `write` (`sys_64`) | 0.097 s / 94.8M / 305.5M / 73.5M | **0.075 s / 75.3M / 116.5M / 40.1M** | **1.29× / 1.26× / 2.62× / 1.83×** |
| | `mm_destroy_calls` / `mm_destroy_ticks` / `vma_lookups` / `tasklist` wait | 1,074 / 900.7K / 6,712 / 995 | **28 / 228.9K / 176 / 6** | **38.34× / 3.94× / 38.14× / -99.4%** |
| **`procfs_stress`** | Wall / `mm_tlb_transactions` / `vma_lookups` / `mm_destroy_ticks` / `execve` | 0.094 s / 1,654 / 22,624 / 224.8K / 2.00M | **0.084 s / 120 / 410 / 107.2K / 1.01M** | **1.12× / 13.78× / 55.18× / 2.10× / 1.98×** |
| **`vfs_concurrency`** | `dcache` wait / `runq` wait / `park_lock` wait / `vma_lookups` | 10,163 / 4,740 / 4,634 / 3,251 | **405 / 263 / 1,277 / 49** | **25.1× / 18.0× / 3.63× / 66.35×** |
| **`futex_stress`** | `tasklist` cont & wait / `park_lock` wait / `vma_lookups` / `mm_destroy_ticks` | 108 & 26,065 / 829 / 10,239 / 6.56M | **44 & 12,024 / 24 / 431 / 3.66M** | **2.45× & 2.17× / 34.5× / 23.76× / 1.79×** |

---

## 4. Known Pre-Existing Gen-0 Gaps & Isolated Gen-0 Bugfixes (Registry)

Per the behavior-invariance contract, pre-existing defects present on `gen-0` (`ebce583d`) are recorded here rather than silently bundled into unrelated refactor/perf commits:

### Open Gen-0 Gaps
1. **`make check-abi-boundary`**: Missing 4 PR #8 syscall annotations (`epoll_create`, `modify_ldt`, `ia32_set_thread_area`, `ia32_get_thread_area`).
2. **`make check-stm32f103` (`stm32f103-xuanwu`)**: `instances/stm32f103-xuanwu.toml` omits `ABI=native`, defaulting to `ABI=both` on MCU; `kernel/proc/exit.c:241` references `linux_pidfd_notify_exit` and `.bss` overflows 64 KiB SRAM (verified 0-byte Make-variable diff between `gen-0` and `gen-1`).
3. **`tools/mk/rust-user.mk:192`**: Passing `OPT=-O0` even to `make clean` trips `Rust user peer does not support USER_OPT='-O0'` (verified identical on `gen-0`).
4. **`tests` submodule skew**: `tests` is pinned at `main` while `gen-0` is PR #8 (`feat/desktop-wine`), causing ~15 unrelated host tests in full `check-a20-tests` to skew against PR #8 configs.
5. **`sched_stress` & `signal_bench` on `x86_64` `SMP=4`**: `sched_stress` fails `lock-split-diagnostics` (`errno=22`) and `signal_bench` exits `rc=163` during its `signalfd` phase (verified pre-existing on `gen-1`/`41edbed0`).

### Isolated Gen-0 Bugfixes Resolved During Evolution
1. **`8038bebf` (`virtio_blk.c:818`)**: Wrapped legacy `VIRTIO_MMIO_INTERRUPT_STATUS` gate inside `if (inst->vt.msix_vectors <= 0)` matching `virtio_net.c:1107` and VirtIO 1.1 §4.1.4.5 (fixed dropped MSI-X completions).
2. **`41edbed0` (`kernel/main.c:459-540`)**: Flushed `boot_advance(BOOT_PHASE_DEVICES, BOOT_PHASE_READY)` and `klog_disk_mark_ready()` before spawning SMP `init_kthread`, eliminating CPU-0 (`IF=0`) vs AP FAT32/MSI-X 30s×N boot deadlocks (SMP=4 KVM boot 62–152s+ → ~2.8s).
3. **`e7e893ce` (`kernel/fs/vfs/mount_ops.c:655`)**: Snapshotted `ns->mounts[]` and ran `a20_vfs_umount_plan()` atomically under a single `mntns_mount_table_lock()`, eliminating the O(N²) unlocked `vfs_mount_at(i)` mount-shift skip race (`-EINVAL` under concurrent `umount2`) and potential UAF window.
