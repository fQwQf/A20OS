# Stage 6 VFS/eventpoll benchmark evidence (2026-12-03)

This directory contains the raw benchmark lines collected for the stage 6
minimum delivery.  It is intentionally a small, reproducible sample, not a
full performance campaign.

## Environment

- historical baseline worktree: `e825b32d985c55e72dfc18d10ac7c4318084550a` (`main`, dirty during collection)
- verified commit: `47829559872acf12a44e76ed8d8ad391819a97e6`, tag `dual-abi-verified-20261203`
- tests submodule: `047d44cf33599654afe25e12790103a10ed5db13`
- build time: 2026-12-03 (UTC timestamps: initial collection 2026-12-02T18:40:54Z;
  final flat-build reruns 2026-12-02T20:20Z–20:25Z; 100k capacity runs
  2026-12-02T22:39Z–23:00Z; desktop 3000-file runs
  2026-12-02T23:35Z–23:53Z; server-table runs
  2026-12-03T00:10Z–00:24Z; MCU high-water runs
  2026-12-03T00:35Z–00:42Z; desktop table/lock runs
  2026-12-03T01:05Z–01:20Z; single-EventQ/handle-table and one-ABI
  reruns 2026-12-03T13:11Z–13:33Z)
- host: AMD Ryzen 7 7840H, 16 logical CPUs, Linux 6.12.117
- C toolchain: `riscv64-unknown-elf-gcc` 14.2.0
- Rust: `rustc` 1.96.0
- QEMU: 10.0.13
- allocator: kernel slab allocator; userspace test binaries are static
- optimizations: default `OPT=-O3`; no debug/ASan settings
- guest driver set: virtio-mmio block, virtio-net, default console

## Recoverable version

The validated tree is commit
`47829559872acf12a44e76ed8d8ad391819a97e6` on branch
`wip/dual-abi-verified-20261203`, tagged `dual-abi-verified-20261203`, with
the `tests` submodule at `047d44cf33599654afe25e12790103a10ed5db13`.
The commit includes the 43 raw `*.log` evidence files via `git add -f`;
untracked `.log` corpora are not relied upon for recovery.  After creating
that commit, `smoke-native-ipc`, `smoke-native-ipc-chunked`,
`smoke-poll-edge`, `smoke-desktop-3000-bench`, `smoke-server-table-bench`,
`smoke-native-handle`, `smoke-native-futex` and
`smoke-dual-abi-bench-100k` were rerun from the same commit and all passed.
`post-commit-gates-4782955.txt` records the commit, submodule, marker lines
and SHA256 of the eight post-commit logs (`post-commit-4782955-*.log`).  The
earlier `0c5dfab` and `661861e` sets are retained as previous recoverable
versions.

## Current-tree gate reruns

`native-futex-smoke.log` is the `smoke-native-futex` boot after the spawn
contract fixture was corrected.  The fixture had hard-coded argument version 3
as "unknown", but the kernel admits v1-v7, so version 3 actually spawned a
child and the probe reported `NATIVE_SPAWN_ERROR: 02`; probing version 8 now
returns `INVALID_ARGUMENT` as intended.  The log contains `NATIVE_FILES:
PASS`, `NATIVE_ATOMIC32: PASS` and `NATIVE_FUTEX: PASS`.

`dual-abi-bench-100k-smoke.log` is the pre-commit `smoke-dual-abi-bench-100k`
gate boot with the three `[A100K-NATIVE-SINGLEQ-*]` and four
`[A100K-NATIVE-HANDLE-*]` markers added to the required set; it ends with
`[A100K-BENCH] PASS`.  It is a gate run, not one of
the three median samples in `server-100k-linux-native-dual-run*.log`.  The
post-commit rebinding of all eight gates is in
`post-commit-4782955-dual-abi-bench-100k.log` and its sibling logs, summarized
by `post-commit-gates-4782955.txt`.

## Configurations

| group | kernel build | guest |
|---|---|---|
| desktop baseline | `ARCH=riscv64 ABI=linux BRINGUP=0` | QEMU virt, 1 vCPU, 1 GiB |
| server comparison | `ARCH=riscv64 ABI=linux BRINGUP=0 NR_CPUS=2` | QEMU virt, 2 vCPU, 1 GiB |
| desktop capacity | `ARCH=riscv64 ABI=linux BRINGUP=0 NR_CPUS=1 DESKTOP_TABLE_BENCH=1` | QEMU virt, 1 vCPU, 1 GiB |
| server table | `ARCH=riscv64 ABI=linux BRINGUP=0 NR_CPUS=2 FDTABLE_CHUNKED=1` | QEMU virt, 2 vCPU, 1 GiB |
| 100k capacity | `ARCH=riscv64 ABI=both BRINGUP=0 NR_CPUS=2 ALLOW_UNVERIFIED_SMP=1 CONFIG_DUAL_ABI_WAIT_TEST=y FDTABLE_CHUNKED=1 DUAL_ABI_BENCH_100K=1` | QEMU virt, 2 vCPU, 1 GiB |
| MCU | `ARCH=riscv32 BOARD=qemu-virt-riscv32-mcu ABI=native PROFILE=mcu BRINGUP=1 NOMMU=1 NR_CPUS=1 QEMU_MEMORY=4M NET_STACK=none` | QEMU virt RV32, 1 vCPU, 4 MiB |

The desktop build directory was
`.kernel-build/riscv64-qemu-virt-riscv64-linux-9845068145586594`; the server
build directory was `.kernel-build/riscv64-qemu-virt-riscv64-linux-03dc3842fba337a7`.
The chunk server benchmark used
`.kernel-build/riscv64-qemu-virt-riscv64-linux-0f9330ac56923ca6` with the same
Linux-only/2-vCPU/UBSAN flags plus `CONFIG_FDTABLE_CHUNKED`.  The 100k
capacity benchmark used
`.kernel-build/riscv64-qemu-virt-riscv64-both-033ede827159e806`; its build
adds the dual-ABI wait fixture, chunked fd table and
`CONFIG_DUAL_ABI_BENCH_100K`.  The MCU artifact was
`.kernel-build/riscv32-qemu-virt-riscv32-mcu-native-ee9d9472108c941e`.

The server comparison uses the desktop 1-vCPU run as its baseline.  A
pre-change version baseline could not be built because the design's cited
baseline commit `5317c5a6` is not present in this checkout.  The MCU build has
no Linux fdtable/eventpoll runtime by trim; its row reports static footprint
and boot/runtime markers that the trimmed firmware actually provides.  The
desktop table benchmark build is
`.kernel-build/riscv64-qemu-virt-riscv64-linux-fa9b7e72809a2ed0`.

## Workloads and sampling

`vfs_bench` ran three times in each Linux guest.  Each run prints one
`VFS_BENCH: phase=...` line per phase.  The `ns_per_op` and `p99` values in
the guide are medians of the three runs; the final flat-build raw per-run
lines are in `desktop-vfs-bench-final.log` and `server-vfs-bench-final.log`
(the earlier pre-dynamic logs remain as `desktop-vfs-bench.log` and
`server-vfs-bench.log`).  `create` and `read` use 200 files of 4 KiB, `stat`
uses 4000 rounds, `rename_pair` uses 1000 pairs, `mixed` uses a concurrent
renamer plus 2000 stats, and the procfs phases use 128 full reads each.

`poll_edge --bench-close` ran three times in each Linux guest.  Each run
performs five samples of 256 final `close()` calls for watch counts 0, 1, 64
and 256; the reported value is the median of the three run means.  The final
flat-build raw lines, including all per-sample nanosecond arrays, are in
`desktop-eventpoll-close-final.log` and `server-eventpoll-close-final.log`;
the earlier fixed-array logs remain under their original names.

A third server run enabled `FDTABLE_CHUNKED=1` in the same 2 vCPU/1 GiB
configuration (the `server-riscv64` manifest now derives that flag from
`[kernel] fdtable_chunked = true`).  Its raw `vfs_bench` and eventpoll-close
lines are in `server-chunk-vfs-bench.log` and
`server-chunk-eventpoll-close.log`; the chunk high/dense/allocation-failure
boot markers are in `chunk-server-boot-tests.log`.  The chunk server run is a
separate boot, so its differences from the flat server are descriptive, not
causal.

`smoke-dual-abi-bench-100k` ran three times on the same 2 vCPU/1 GiB build.
Each boot creates 1000 real pipes.  Linux publishes 100 fd aliases per pipe
(100k `(fd, identity)` registrations); Native creates 100 event queues each
watching all 1000 pipes (100k watches).  Writing 10 pipes makes 1000
registrations ready on each side (1%).  The benchmark calls the kernel
eventpoll/eventq interfaces directly, bypassing syscall and Native
handle-table decoding; fd publication still uses the real chunked fd table.
The same benchmark also creates one EventQ with 100000 distinct push-only
synthetic objects, notifies 1000 of them and drains the ring once; this
isolates the single-queue watch registry from the handle-table cap (the
synthetic keys are never dereferenced).  A fourth phase creates a private
Native handle table with quota 100001, installs 100000 TASK handles, verifies
a sparse slot 999999, and drains all of them; this is the only phase that
exercises the chunked handle table at scale.  Raw logs are
`server-100k-linux-native-dual-run1.log` through `run3.log`; the
`[A100K-NATIVE-SINGLEQ-*]` and `[A100K-NATIVE-HANDLE-*]` lines are in those
same logs.  The handle phase runs at runtime quota 100001; the build default
remains 4096+64, and the server instance raises it with
`native_handle_quota = 1048640`.
P50/P99 values are upper bounds from a 64-bucket log2 histogram (individual
samples are not retained); min/mean/max and the aggregate of the 4096 sampled
registration costs are printed in each log.  `server-100k-summary.txt`
contains the per-metric three-run medians and raw values.

The desktop table-byte/lock benchmark uses `DESKTOP_TABLE_BENCH=1` and the
same `vfs_bench --desktop` workload.  A private task installs 3000 aliases of
one vfile; `fdtable_bench_memory_bytes()` reports `sizeof(files_struct_t)` plus
the exact dynamic slot/cloexec/mask allocation, so the number excludes FAT
directories and inodes.  Install and lookup lock wait/hold times come from
timer samples around the fdtable lock.  The user phase
`desktop_cross_open` forks 100 children, fills fd 3..63, and times the real
open that grows the table at fd 64.  Raw logs are `desktop-table-run1.log`
through `run3.log` (also containing `[DESKTOP-TABLE]` lines), medians are in
`desktop-table-summary.txt`, and the gate boot is
`desktop-table-smoke.log`.

`vfs_bench --desktop` ran three times on the 1-vCPU desktop image.  Each run
creates 3000 regular files on the FAT32 `/bin` mount (the root ramfs has a
256-entry directory ceiling), performs three full open/close cycles while
keeping 3000 descriptors open at the peak, runs 6000 fstat lookups, repeats
open/close with sparse and all-CLOEXEC mixes, does 30 fork+exec cycles, and
times the real fd-64 capacity-crossing open in 100 child processes.  The
current instrumented logs are `desktop-table-run1.log` through `run3.log`;
the earlier uninstrumented `desktop-3000-fork64-*` logs are retained for
comparison.  The FAT32 image reports a `/bin` sync failure during poweroff
after every benchmark assertion has passed.

`vfs_bench --server` ran three times on the 2-vCPU chunked Linux server image.
Each run does 20000 single-thread open/close operations, then 4 pthreads
sharing the same fd table (5000 each), `dup2`/`F_DUPFD` to fds 100000, 500000
and 999999, 256 loopback TCP connect/accept pairs, and one epoll with 512
timerfds plus 512 pipes.  Timerfds use the readiness fallback path; pipes use
push notifications.  The mixed set is registered alternately and drained 64
events at a time to measure fallback wait ratio, per-registration round
spread and class run length.  Raw logs are `server-table-run1.log` through
`run3.log`; medians are in `server-table-summary.txt`, and the gate boot is
`server-table-smoke.log`.

The first chunk boot, retained as
`chunk-server-boot-tests-before-timeout-fix.log`, passed every chunk and
eventpoll marker but reported two worker-rendezvous timeouts
(`WAIT-CANCEL-RACE destroy-worker progress=33`, `WAIT-MULTI done done=0`).
The test-side cause was that those waits counted raw timer ticks as if they
were milliseconds; QEMU virt's counter runs at 10 MHz, so `+5000` was 0.5 ms.
The waits now use `MS_TO_TICKS()`, and `smoke-native-ipc-chunked` requires the
wait markers as well.  The final log in `chunk-server-boot-tests.log` passes
all of them with the chunk markers.  That boot still reports a `/bin`
filesystem sync failure (`result=-5`) during poweroff after every assertion;
this is recorded as a shutdown-path issue, not part of the dual-ABI result.

The MCU row is from the existing Native-only MCU build and boot.  The `[MCU
TEST]` line passes; the known pre-existing `[DEMO] experiments 4.1-4.9: FAIL
(checks=61, heap-free=3920)` is retained rather than hidden.  Time to
`A20OS MCU READY` and to the demo result was measured by timestamping QEMU
serial lines (0.897 s and 1.382 s respectively in this run).

The MCU high-water benchmark uses the same RV32IMC board with `MCU_BENCH=1`
(build directory
`.kernel-build/riscv32-qemu-virt-riscv32-mcu-native-a60df9a519ea6302`).
It paints every 3072-byte kernel stack with `0xA5`, scans the untouched tail
after boot, records fixed-heap current/peak/largest-free and allocator
counters, runs a task that sleeps 100 times to measure wake overshoot, and
exercises the only handle pool this trimmed build exposes: quota 16 filled to
`NO_SPACE`, drained, and recreated over three cycles.  The MCU profile has no
`FILE`, `CHANNEL_ENDPOINT` or `EVENT_QUEUE` object type (rights are 0 in the
raw log), so file/channel/subscription-pool workloads are explicitly absent,
not silently skipped.  The shared chunked slot arena used by the handle table
is part of the trimmed source set; it raised the benchmark image text to
155352 B and moved the fixed heap arena to 129792 B.  The measured peak SRAM
is 326864 B of the 327680 B budget (816 B headroom).  Three boots are in
`mcu-highwater-run1.log` through `run3.log`; medians and the pool counters are
in `mcu-highwater-summary.txt` and the benchmark ELF size in
`mcu-highwater-footprint.txt`.  The `MCU_BENCH=1` demo still fails its
pre-existing 54 checks; the production build fails the same 61 checks as
before.

## Reproduction commands

The exact QEMU invocations used the same drive/device layout as the existing
VFS smoke cases.  Representative commands:

```bash
# 100k Linux/Native/dual capacity benchmark (repeat three times for medians)
python3 tests/tools/smoke.py smoke-dual-abi-bench-100k

# desktop 3000-file reload / fork+exec / 64-slot / table-byte benchmark
# (repeat three times; DESKTOP_TABLE_BENCH=1)
python3 tests/tools/smoke.py smoke-desktop-3000-bench

# server same-table / sparse-dup / burst / fallback benchmark (repeat three times)
python3 tests/tools/smoke.py smoke-server-table-bench

# MCU high-water benchmark
make -j16 ARCH=riscv32 BOARD=qemu-virt-riscv32-mcu ABI=native PROFILE=mcu \
  BRINGUP=1 NOMMU=1 NR_CPUS=1 QEMU_MEMORY=4M NET_STACK=none \
  SMOKE_TIMEOUT=15s MCU_BENCH=1 kernel-only
timeout 12 qemu-system-riscv32 -machine virt -bios none -cpu lowrisc-ibex \
  -m 4M -nographic -smp 1 -kernel $MCU_BENCH_BUILD/kernel.elf

# desktop (vfs_bench three times, then poll_edge --bench-close three times)
{ sleep 8; echo vfs_bench; sleep 6; echo vfs_bench; sleep 6; echo vfs_bench; sleep 6;
  echo 'poll_edge --bench-close'; sleep 2; echo 'poll_edge --bench-close'; sleep 2;
  echo 'poll_edge --bench-close'; sleep 2; echo poweroff; } |
timeout 120 qemu-system-riscv64 -machine virt -m 1G -nographic -smp 1 \
  -bios default -global virtio-mmio.force-legacy=false \
  -drive file=$DESKTOP_BUILD/fat32.img,if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 \
  -netdev user,id=net \
  -device virtio-net-device,netdev=net,bus=virtio-mmio-bus.4 \
  -kernel $DESKTOP_BUILD/kernel.elf

# server: same command with NR_CPUS=2 build, -smp 2
# MCU: make ... _run_impl, with the QEMU memory/board values above
```

No timing run used KVM; all numbers are QEMU TCG guest measurements on the
host above.  They are not hardware-cycle measurements and must not be compared
with KVM/host numbers without the same TCG setup.
