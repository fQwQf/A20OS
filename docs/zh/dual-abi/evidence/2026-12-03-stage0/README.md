# Stage 0 baseline evidence (2026-12-03)

- `environment.txt`: commit, dirty-worktree count, test submodule, toolchain,
  QEMU, host CPU, chosen MCU/desktop/server build parameters.
- `inventory-native-open.md`: Native file/directory/network entry FD usage,
  including the remaining explicit loader/checkpoint/startup FD bridges.
- `inventory-objects.md`: fdtable, Native handle table, eventpoll and Native
  eventq owners, keys, refs, budgets, errors and lock order.
- `inventory-max-files.md`: callers that traverse or allocate by
  `MAX_FILES`/`files->capacity`, including procfs, checkpoint, fork, exec,
  exit and diagnostics.
- `raw-native-fd.txt`, `raw-limits.txt`, `raw-maxfiles.txt`: raw `rg` output
  used to build the three inventories.
- `linux-host-probe.txt`: host Linux open/dup/poll/epoll reference results.
- `diff-record.txt`: normalized host-vs-A20OS diff output.
- `diff-record.md`: pairing, observed differences, decisions and replay
  commands.

The A20OS observations are read from existing smoke logs:

```bash
python3 tests/tools/smoke.py smoke-native-ipc
python3 tests/tools/smoke.py smoke-poll-edge
python3 tests/tools/smoke.py smoke-native-handle
python3 tests/tools/smoke.py smoke-native-futex
python3 -I tests/tools/host-tests/stage0_diff.py
```

The physical Surface/embedded desktop was not available in this environment;
`qemu-riscv64` is the desktop shell proxy, the server build is the QEMU
2-vCPU configuration, and `qemu-riscv32-mcu` is the actual Native-only MCU
instance.  Absolute cross-instance timings are therefore not compared here.

`smoke-native-futex` originally reached `NATIVE_FILES: PASS` (the file contract
used by this record) and then stopped in its spawn contract with
`NATIVE_SPAWN_ERROR: 02`.  That probe hard-coded version 3 as "unknown", but
the kernel admits v1-v7, so version 3 spawned a child; probing version 8 fixes
the fixture.  The current boot prints `NATIVE_FILES`, `NATIVE_ATOMIC32` and
`NATIVE_FUTEX: PASS` in `../2026-12-03-stage6/native-futex-smoke.log`.
