# Linux Syscall Coverage

This file tracks the intended compatibility level of the Linux syscall subset. It is deliberately conservative: a syscall should not be marked `full` merely because it has an entry in `syscall_table.def`.

## Application contracts and evidence

The [application contract register](../../../docs/zh/kernel/linux-abi/application-contracts.md)
links the existing shell/service, Python/Node, desktop/browser, JVM and network-tool
workloads to their required calls, error boundaries and checks. It distinguishes
current direct host checks from historical application runs and missing original
reports. N08 is closed by the registered current application runs plus the
critical boundary evidence linked below; this does not certify the final platform
candidate. The earlier RV64 SMP2
pynode application run exposed a pip-cleanup EIO, a Node child SIGSEGV and a refused
filesystem shutdown. Fork-advice range/wipe regressions now pass a direct RV64 SMP2
check. Unix unnamed-address and offline Node/npm child/timer/I/O checks now pass,
and the Python build/install/import/cleanup workload now shuts down cleanly after
fixing directory rename parent metadata. Ordered file-data initialization also fixes
the npm workload writeback refusal; both application workloads now have bounded
RV64 SMP2 clean-shutdown and filesystem-check evidence. Final supported-platform
and release-candidate validation remains N18/N20.

The x86_64 SMP4 OpenJDK and Minecraft application paths now have direct execution,
interaction, normal exit and saved-world cold-reload evidence. Firefox native
Wayland HTTP/TLS, tabs/refresh, real Latin and Rime Chinese keyboard input, normal
browser exit and desktop shutdown pass in `desktop-current/firefox-focus-verified`.
Its prior input crash was triggered by Marionette's synthetic focus test mode;
the disposable test profile now retains normal native focus. Production input
modules and sandbox policy are unchanged. These bounded application results do
not certify every possible Linux error/permission boundary or the final platform candidate.

The [N08 closeout](../../../docs/zh/kernel/linux-abi/application-contracts.md#应用关键边界收口2026-11-17)
adds direct sandbox/procfs access, SCM_RIGHTS, poll/timer, interface-buffer,
TTY/FIFO, child-reap, futex, pipe and actual exec CLOEXEC evidence. Chrooted
`/proc/self/exe` following now agrees with readlink; numeric exe/cwd shortcuts
check access and return ENOENT for absent tasks. Existing partial rows retain
unsupported Linux edge semantics; bounded target-application acceptance does not
upgrade them to full.

## Coverage Legend

- `full`: intended complete behavior for supported objects and flags.
- `partial`: useful implementation with known semantic gaps.
- `missing`: entry is absent or important operations return `-ENOSYS`.

Every registered entry is implemented; no syscall is a fixed `-ENOSYS` placeholder. `missing` no longer applies to any entry in the table.

## Current Summary

`syscall_table.def` currently registers 386 dispatch entries, including eleven production A20OS extensions (`a20_task_checkpoint`/`a20_task_restore`/`a20_audit_read`/`a20_channel_pair`/`a20_registry_client`/`a20_driver_activate`/`a20_envelope_create`/`a20_envelope_enter`/`a20_envelope_revoke`/`a20_envelope_stats`/`a20_envelope_audit`), one test-only envelope race hook compiled only under `CONFIG_ENVELOPE_ACQUIRE_RACE_TEST`, fifteen `hyp_*` hypervisor bridge entries, and five x86_64-only legacy entries on spare slots (`time`/`pause`/`utime`/`utimes`/`get_thread_area`). Registration is dispatch coverage, not a claim of semantic Linux completeness. Every registered entry has a real handler, and no entry is a fixed `-ENOSYS` placeholder. `-ENOSYS` is returned in two kinds of situation: the arch/version-correct Linux semantics for removed or architecture-specific syscalls (`nfsservctl` removed in Linux 4.19, `map_shadow_stack` is x86 CET, RISC-V-only syscalls on other arches, `arch_prctl` on non-x86), and a small number of entries whose capability A20OS genuinely lacks and therefore refuses to fake — `process_mrelease` (a pidfd holds no task reference, so there is no detached mm to release). Each of the latter says so in its own row; they are honest refusals, not dispatch gaps. Registered non-placeholder calls may still support only a subset of Linux commands, flags, object types, or concurrency semantics.

| Area | Level | Smoke gates (last known status) | Notes |
| --- | --- | --- | --- |
| basic fd I/O | partial | smoke-vfs-edge (PASS 2026-08-26), smoke-vfs-stress (PASS 2026-08-26) | read/write/pread/pwrite/iovec paths exist; concurrent close/lifetime rules need tightening. |
| path and metadata | partial | smoke-vfs-edge (PASS 2026-08-26), smoke-vfs-stress (PASS 2026-08-26) | openat/stat/chmod/chown/link/symlink/xattr coverage exists; path resolution and permissions need cleanup. |
| process lifecycle | partial | smoke-proc-stress (PASS 2026-08-26) | fork/clone/exec/wait/exit work for current userland; SMP/thread edge semantics remain limited. |
| signals | partial | smoke-signalfd-stress, smoke-proc-stress (PASS 2026-08-26) | common delivery paths exist; Linux edge behavior is not complete. |
| memory management | partial | smoke-mm-stress (PASS 2026-08-26), smoke-oom-stress (PASS 2026-08-26) | brk/mmap/munmap/mprotect/mremap and COW exist; mseal enforces VM_SEALED against layout/protection changes; userfaultfd MISSING mode parks faults on registered ranges; file mmap/page cache semantics need work. |
| scheduler | partial | smoke-sched-stress (PASS 2026-08-26), smoke-proc-stress (PASS 2026-08-26) | APIs map onto the per-CPU EEVDF/SMP scheduler; SCHED_OTHER/BATCH/IDLE have distinct EEVDF weights; RT priority, deadline scheduling, cgroup, and topology semantics remain bounded. |
| futex | full | smoke-futex-stress (PASS 2026-08-26), smoke-futex-stress-aarch64 (PASS 2026-08-26) | all standard commands implemented (WAIT/WAKE/WAIT_BITSET/WAKE_BITSET/CMP_REQUEUE/LOCK_PI/UNLOCK_PI), including bounded PI variants with EEVDF weight-donation priority boost and OWNER_DIED handling; chained per-futex pi_state walk is out of scope. |
| poll/epoll/select | full | smoke-poll-edge (PASS 2026-09-26), smoke-io-event, smoke-abi-linux (PASS 2026-08-26，历史记录需复验) | fd readiness sits on formal wait queues (kernel/fs/readiness.c); timeout boundaries (0/-1/short), POLLNVAL/POLLHUP/ERR reporting rules, negative-time EINVAL, ppoll/pselect6 sigsetsize validation, epoll LT/ET/EPOLLONESHOT, dup-shared instances and nested epoll with ELOOP cycle refusal are covered by poll_edge. Fork-shared epoll interest lists stay per-process (fd-number keyed), a documented gap. |
| eventfd/timerfd | full | smoke-poll-edge (PASS 2026-09-26), smoke-timer-edge (PASS 2026-09-26), smoke-proc-stress (PASS 2026-08-26，历史记录需复验) | eventfd counter/semaphore/overflow edges in poll_edge; timerfd relative and TFD_TIMER_ABSTIME arming, periodic expiration counting, disarm-on-zero and TFD_TIMER_CANCEL_ON_SET (ECANCELED after a realtime clock set) in timer_edge. CLOCK_*_ALARM clockids are refused (EINVAL), no wake-from-suspend source exists. |
| fd I/O and splice | partial | smoke-syscall-ext | read/write/ioctl core plus real splice/tee/vmsplice (kernel/fs/splice.c) with SPLICE_F_* validation; remaining Linux edge semantics are documented per syscall. |
| sockets | partial | smoke-network-suite (PASS 2026-08-26), smoke-network-suite-aarch64 (PASS 2026-08-26), smoke-socket-stress, smoke-netctl (PASS 2026-09-28) | AF_INET/AF_UNIX/AF_ALG subset exists via lwIP/socket layer; many protocol details are simplified. AF_NETLINK carries SOCK_DIAG, KOBJECT_UEVENT and ROUTE: RTM_GETLINK/GETADDR/GETROUTE dump real netif state, which is what `ip link`/`ip addr` need. In a non-initial netns, RTM_NEWLINK creates `dummy`/`veth` interfaces, RTM_SETLINK moves a veth/dummy endpoint with IFLA_NET_NS_FD/PID, RTM_DELLINK removes it, and IPv4 address/MTU/flags/route changes are scoped to that namespace's own interface and FIB tables. The initial namespace keeps the backend RIB and the existing global policy FIB; the per-namespace tables are used only for non-initial namespaces. |
| bpf | partial | smoke-abi-linux (PASS 2026-08-26) | KEP-backed program load/attach/detach only; no BPF maps, and attach targets are A20OS extension-point ids rather than Linux attach objects. |
| namespaces | partial | smoke-mntns (PASS 2026-10-03), smoke-pidns (PASS 2026-10-03), smoke-userns (PASS 2026-10-03), native-nsproxy-rv (PASS 2026-11-30), netns-route-rv (PASS 2026-11-30), smoke-abi-linux (PASS 2026-08-26，历史记录需复验) | mount namespaces are a real object model: per-task `mnt_ns` (kernel/fs/vfs/mntns.c), CLONE_NEWNS/unshare deep copy, clone/clone3 create it, /proc/<pid>/ns/mnt carries a real ino and pins the target so setns survives its exit. PID namespaces are a second real object model (kernel/proc/pidns.c): ids are two-dimensional, `task_t::ns_pid[]` holds one id per level so a task is addressable from its own namespace AND every ancestor, `unshare(CLONE_NEWPID)` parks a namespace for children without moving the caller, `clone(CLONE_NEWPID)` makes the child pid 1, threads stay in their leader's namespace, and `setns` through `/proc/<pid>/ns/pid` and `pid_for_children` re-points where children join. getpid/gettid/getppid and /proc both render namespace-local ids, and every user-supplied pid in kill/wait/pidfd/ptrace/process_vm/cgroupfs/procfs resolves through `proc_find_get_user()` so a container cannot address host processes by guessing ids. User namespaces are a third real object model (kernel/security/userns.c): `task_t::cred` stores GLOBAL ids and translation happens at the syscall and procfs boundary, exactly as Linux's kuid_t/kgid_t do; `/proc/<pid>/{uid,gid}_map` and `setgroups` are written by the parent namespace with Linux's permission rules (CAP_SETUID/CAP_SETGID in the parent, or the single-extent-of-length-one mapping the writer's own id for an unprivileged creator), `setgroups` is the one-way deny switch, an unmapped global id presents as 65534, and every namespace-scoped permission check funnels through `userns_capable()`, which grants only when walking up from the target namespace lands exactly on the caller's own. CLONE_NEWUTS/NEWIPC/NEWNET/NEWCGROUP are real resource namespaces; CLONE_NEWTIME is not implemented and refuses with -EINVAL rather than being faked. CLONE_NEWNET now carries its own software interface table (lo/dummy/veth) and IPv4 FIB for non-initial namespaces (`kernel/net/core/netns.c`), with veth endpoints movable between namespaces. That network skeleton is control-plane only: it has no per-namespace lwIP/BSD protocol instance yet, so non-initial sockets remain loopback-only and veth does not forward frames. A task-private refcounted nsproxy (kernel/proc/nsproxy.c) now owns `mnt_ns`, `pid_ns_for_children` and `user_ns`; Linux `setns` still accepts one fd per call, but each join updates only its proxy member, while Native `A20_NS_PROXY` + `ns_apply` pins every source/member reference and then installs all three atomically. `listns` reports real ids. A mount inherited across unshare is reference-counted (`mount_t.ns_users`): umount in one namespace only detaches its own table entry, and the filesystem teardown runs when the last holder drops it. Mount propagation is still absent, and the mount permission model is CAP_SYS_ADMIN or same-uid. |
| capabilities | partial | smoke-userns (PASS 2026-10-03), smoke-abi-linux (PASS 2026-08-26) | capget/capset map to A20 task credentials with Linux capability-set rules, and capids are now reported relative to the caller's user namespace. The defined set is still 15 capabilities (no CAP_NET_ADMIN/CAP_BPF/CAP_SYSLOG), and the per-namespace capability sets Linux keeps per cred are collapsed into one effective bitmask -- `userns_capable()` enforces the scoping rule rather than the storage. |
| file advice/copy helpers | partial | smoke-vfs-stress (PASS 2026-08-26) | implemented for common paths, many flags are approximations. |
| SysV/POSIX shm and memfd | partial | smoke-abi-linux (PASS 2026-08-26) | useful shared-memory objects exist; full Linux accounting/security is incomplete. |
| keyring | partial | `smoke-keyring-rust`, `smoke-keyring-c`; `docs/zh/kernel/linux-abi/keyring.md` | Rust-owned core and C reference provide add/request/keyctl with session/user rings, payload read/write/describe, CLEAR/INVALIDATE, and tested lifetime behavior. Stored permission masks gate read/search/link/describe and ring write; the remaining unsupported commands are an explicit `-EOPNOTSUPP` contract, request callout data is ignored, and no key-type instantiators or keyring namespaces are provided. |
| fanotify | partial | smoke-syscall-ext | FAN_CLASS_NOTIF + FID on the shared notify backend; content/pre-content classes not supported. |
| process accounting | full | smoke-syscall-ext | Linux v3 acct records written on process exit; acct Enable/disable via acct(2). |
| Linux AIO | partial | smoke-syscall-ext | aio contexts with synchronous VFS execution of pread/pwrite/fsync/fdatasync. |
 | pidfd | full | smoke-syscall-ext | pidfd_open/pidfd_getfd/pidfd_send_signal with capability checks; poll-ready on process exit. |
| driver modules | partial | smoke-syscall-ext, smoke-drvmod | init/finit/delete_module drive the A20OS drvmod ET_REL loader (privileged). |
| cross-process memory | partial | smoke-syscall-ext, smoke-ptrace (PASS 2026-08-26) | process_vm_readv/writev, process_madvise, process_mrelease over the target page table. |
| mempolicy/NUMA | partial | smoke-mm-stress (PASS 2026-08-26) | single-node policy validation/storage; no physical NUMA migration. |
 | file handles | full | smoke-vfs-stress (PASS 2026-08-26) | name_to_handle_at/open_by_handle_at over a kernel-side handle registry with opaque handle minting. |
| new mount API | partial | smoke-vfs-edge (libmount sequence), smoke-vfs-stress | `fsopen` -> `fsconfig` -> `fsmount` returns a **detached** mount fd, and `move_mount(mfd, "", AT_FDCWD, dir, MOVE_MOUNT_F_EMPTY_PATH)` attaches it; `fsconfig` follows Linux's command numbering; util-linux `mount`/`umount` work in a world guest. `fspick`/`open_tree`/`mount_setattr` stay on the existing table. |
| io_uring | partial | smoke-syscall-ext | kernel-memory SQ/CQ rings with synchronous NOP/READ/WRITE/FSYNC/CLOSE execution and eventfd completion notification. |
 | landlock | partial | smoke-security-release | fd-backed READ_FILE/WRITE_FILE subset; unsupported handled bits fail closed. No ABI version advertised; resolved-target checks and fork/exec inheritance (see docs/zh/security/release-acceptance.md). |
 | rseq | full | smoke-proc-stress (PASS 2026-08-26) | per-thread rseq registration/unregistration with signature validation; CPU migration abort is out of scope (registration-only). |
| membarrier | full | smoke-syscall-ext | full command set (QUERY/GLOBAL/GLOBAL_EXPEDITED/REGISTER_*/PRIVATE_EXPEDITED/SYNC_CORE/RSEQ) with per-mm registration and a real cross-CPU barrier via the reschedule IPI; RSEQ registration is a no-op (migration abort not yet implemented). |
 | SysV/POSIX message queues | full | smoke-syscall-ext | msgget/msgsnd/msgrcv/msgctl (kernel/ipc/sysv_msg.c) and mq_open/unlink/timedsend/timedreceive/notify/getsetattr (kernel/ipc/posix_mq.c); full lifecycle with priority ordering and timed operations. |
 | ioprio / pkeys | full | smoke-syscall-ext, smoke-mm-stress (PASS 2026-08-26) | per-task I/O priority storage with class/level validation and permission checks; 16-slot protection-key bitmap with alloc/free/mprotect. |
 | LSM introspection | full | smoke-syscall-ext | lsm_get_self_attr/list_modules report Landlock + capability; set_self_attr via landlock_restrict_self. |
| statmount/listmount | partial | smoke-vfs-stress (PASS 2026-08-26) | mount table introspection over the existing mount registry. |
| RISC-V arch | partial | smoke-abi-linux (PASS 2026-08-26) | riscv_hwprobe reports IMA; riscv_flush_icache flushes the range. |
| userfaultfd | partial | smoke-syscall-ext | MISSING-mode anonymous ranges with COPY/ZEROPAGE resolution; no UFFD_FEATURE_EVENT_FORK / shmem / WP modes. |
| perf | partial | PERF_TYPE_SOFTWARE events with read(2) and ENABLE/DISABLE/RESET/PERIOD/ID ioctls; no PMU/hardware events and no mmap ring. |

## Next Steps

1. The table is generated from `syscall_table.def`; every entry has a real handler and a smoke gate.
2. Deliberate fixed-success behavior (e.g. deprecated operations accepted as no-ops) is documented per syscall in the table notes.
3. Add a smoke test for each syscall group before upgrading its level.

## Generated Syscall Table

The table below is regenerated by `tools/gen_linux_syscall_coverage.py` from
`syscall_table.def`. The generator only reorders rows and fails when the two
disagree; the Notes column is hand-written and lives only here.

**Reading the Notes column.** The notes are not per-syscall claims of
completeness. Where a row repeats the same sentence across many syscalls, that
sentence means *"the entry is registered and dispatched, and its
compatibility level is the one in the Level column; the Linux edge semantics
have not been individually written up."* It is an explicit statement that the
row has **not** been individually reviewed — not evidence that the syscall was
examined and found adequate. A row carrying a specific note (a byte offset, a
man-page reference, a named gap, a smoke gate with a date) has been reviewed.

`Level` is the load-bearing column, and it is deliberately conservative: see
[Coverage Legend](#coverage-legend). Do not promote a row to `full` on the
strength of a boilerplate note.

<!-- LINUX_SYSCALL_COVERAGE_BEGIN -->
| Syscall | Area | Level | Smoke Gate | Notes |
| --- | --- | --- | --- | --- |
| `read` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `write` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `writev` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `readv` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `preadv` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pwritev` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `preadv2` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pwritev2` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `openat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `close` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `lseek` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `dup` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `dup2` | fd I/O | `partial` | `smoke-abi-linux` | Linux dup2(2) semantics (`oldfd == newfd` checks open fd; high-FD returns `newfd`) |
| `dup3` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fcntl` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `flock` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pipe2` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `ioctl` | fd I/O | `partial` | `smoke-vfs-stress`, `smoke-netctl` (PASS 2026-09-28) | implemented subset; socket interface ioctls cover SIOCGIFCONF enumeration plus the per-interface SIOCGIFADDR/NETMASK/HWADDR/FLAGS/INDEX/MTU and the SIOCSIF* setters. SIOCSIFMTU/SIOCSIFDSTADDR/SIOCSIFBRDADDR stay -ENOTTY rather than faking success. |
| `pread64` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pwrite64` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sync` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fsync` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fdatasync` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `ftruncate` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `truncate` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fallocate` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fadvise64` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `copy_file_range` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `splice` | fd I/O | `partial` | `smoke-syscall-ext`, `smoke-syscall-ext-smp2` | real pipe/file engine (kernel/fs/splice.c): file-to-pipe, pipe-to-file, pipe-to-pipe, zero-length returns 0 before descriptor/flag validation, SPLICE_F_MOVE/NONBLOCK/MORE validated, -ESPIPE on pipe offsets, -EINVAL without a pipe endpoint, -EFAULT on bad offset pointers, -EAGAIN on an empty nonblocking pipe; copy-based like Linux non-page-aligned paths |
| `vmsplice` | fd I/O | `partial` | `smoke-syscall-ext`, `smoke-syscall-ext-smp2` | requires a pipe (else -EINVAL); copies user iov into the pipe, SPLICE_F_GIFT/NONBLOCK validated, nr_segs > 1024 (including 2^32+1) rejected without int truncation, zero segments are a no-op, bad iov/base pointers give -EFAULT |
| `tee` | fd I/O | `partial` | `smoke-syscall-ext`, `smoke-syscall-ext-smp2` | pipe-to-pipe duplicate without consuming the source; zero length returns 0, SPLICE_F_NONBLOCK/MORE validated (GIFT rejected), non-pipe endpoint -EINVAL, empty nonblocking source -EAGAIN |
| `close_range` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sendfile` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pselect6` | poll | `full` | `smoke-poll-edge` | wait-queue readiness engine; result-set pruning and negative-time EINVAL covered by smoke-poll-edge (PASS 2026-09-26) |
| `select` | poll | `full` | `smoke-poll-edge` | Linux select(2) with struct timeval timeout; wait-queue readiness engine |
| `pselect6_time64` | poll | `full` | `smoke-poll-edge` | 32-bit time64 alias of pselect6; sigsetsize and negative-time EINVAL validated by smoke-poll-edge (PASS 2026-09-26) |
| `poll` | poll | `full` | `smoke-poll-edge` | timeout boundaries (0/-1/short), POLLNVAL on closed fds, fd<0 entries ignored, HUP/ERR reported regardless of requested events; smoke-poll-edge (PASS 2026-09-26) |
| `ppoll` | poll | `full` | `smoke-poll-edge` | timespec timeout boundaries, nfds==0 sleep form, sigsetsize and negative-time EINVAL; smoke-poll-edge (PASS 2026-09-26) |
| `ppoll_time64` | poll | `full` | `smoke-poll-edge` | 32-bit time64 alias of ppoll; smoke-poll-edge (PASS 2026-09-26) |
| `epoll_create1` | poll | `full` | `smoke-poll-edge` | flag/size validation; smoke-poll-edge (PASS 2026-09-26) |
| `epoll_ctl` | poll | `full` | `smoke-poll-edge` | EEXIST/ENOENT/EPERM/EBADF/self-EINVAL validation, nested epoll with ELOOP cycle refusal; smoke-poll-edge (PASS 2026-09-26) |
| `epoll_pwait` | poll | `full` | `smoke-poll-edge` | LT/ET/EPOLLONESHOT state machine, dup-shared instances, unrequested EPOLLHUP delivery, data roundtrip; fork-shared interest lists stay per-process (documented); smoke-poll-edge (PASS 2026-09-26) |
| `epoll_pwait2` | poll | `full` | `smoke-poll-edge` | epoll_pwait with a timespec64 timeout (sub-ms values round up, zero is poll-only); smoke-poll-edge (PASS 2026-09-26) |
| `eventfd2` | poll | `full` | `smoke-poll-edge` | counter read/write, EFD_SEMAPHORE decrement, overflow/empty EAGAIN; O_NONBLOCK honored live via fcntl(F_SETFL) like pipes; smoke-poll-edge (PASS 2026-09-26) |
| `timerfd_create` | time | `full` | `smoke-timer-edge` | CLOCK_REALTIME/MONOTONIC/BOOTTIME with clockid+flag validation; *_ALARM clockids refused EINVAL (no wake-from-suspend source); smoke-timer-edge (PASS 2026-09-26) |
| `timerfd_settime` | time | `full` | `smoke-timer-edge` | relative and TFD_TIMER_ABSTIME arming against the fd clock, disarm-on-zero, old_value remaining time, flag validation; TFD_TIMER_CANCEL_ON_SET reads back -ECANCELED after a realtime clock set; smoke-timer-edge (PASS 2026-09-26) |
| `timerfd_settime64` | time | `full` | `smoke-timer-edge` | 32-bit time64 alias of timerfd_settime |
| `timerfd_gettime` | time | `full` | `smoke-timer-edge` | reports remaining time until expiry; smoke-timer-edge (PASS 2026-09-26) |
| `timerfd_gettime64` | time | `full` | `smoke-timer-edge` | 32-bit time64 alias of timerfd_gettime |
| `inotify_init1` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `socket` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `socketpair` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `bind` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `listen` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `accept` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `accept4` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `connect` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getsockname` | sockets | `partial` | `smoke-abi-linux`; `application_runtime_guest.py --check unix-names` (RV64 SMP2 / Linux reference) | unnamed Unix addresses include AF_UNIX; truncated buffers receive only their prefix while the returned length is complete. Other protocol edge semantics remain gaps. |
| `getpeername` | sockets | `partial` | `smoke-abi-linux`; `application_runtime_guest.py --check unix-names` (RV64 SMP2 / Linux reference) | unnamed Unix addresses include AF_UNIX; truncated buffers receive only their prefix while the returned length is complete. Other protocol edge semantics remain gaps. |
| `sendto` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `recvfrom` | sockets | `partial` | `smoke-abi-linux` | UDP MSG_ERRQUEUE consumes the separate error queue; name copy respects input capacity while reporting the address length. Other Linux edge semantics remain partial. |
| `setsockopt` | sockets | `partial` | `smoke-abi-linux` | implemented subset; AF_NETLINK buffers use bounded native limits; BSD initial-namespace UDP supports IP_RECVERR/IPV6_RECVERR for ICMP errors; unsupported backends/namespaces return an error |
| `getsockopt` | sockets | `partial` | `smoke-abi-linux` | implemented subset; reports effective native buffer limits, without Linux skb accounting/doubling semantics |
| `shutdown` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `sendmsg` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `recvmsg` | sockets | `partial` | `smoke-abi-linux`; `python3 -m unittest tools.tests.test_udp_error_queue` | bounded UDP MSG_ERRQUEUE, extended-error/offender cmsg, truncation and empty-queue EAGAIN; RV64 CLI IPv4/IPv6 ICMP and DNS checks passed. BSD initial network namespace only; local synchronous-error and mapped-IPv4 coverage remain partial. |
| `sendmmsg` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `recvmmsg` | sockets | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `recvmmsg_time64` | sockets | `partial` | `smoke-abi-linux` | 32-bit time64 alias of recvmmsg |
| `mkdirat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `unlinkat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `renameat2` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `renameat` | path/fs | `partial` | `smoke-vfs-stress` | renameat(2) is renameat2(2) with flags=0; complete entry for glibc, which calls it directly |
| `chdir` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fchdir` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `getcwd` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fstat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fstatat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `readlinkat` | path/fs | `partial` | `smoke-vfs-stress`, `sandbox_test` | proc executable links honor reader chroot; numeric exe/cwd check access and missing tasks; remaining Linux magic-link/path semantics are partial |
| `faccessat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `faccessat2` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fchmod` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fchmodat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fchmodat2` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fchown` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fchownat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `setxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `lsetxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fsetxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `getxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `lgetxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fgetxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `listxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `llistxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `flistxattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `removexattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `lremovexattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fremovexattr` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `getdents64` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `linkat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `symlinkat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `statx` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `statfs` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fstatfs` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `mount` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `umount2` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `swapon` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `swapoff` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `mkswap` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `utimensat` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `utimensat_time64` | path/fs | `partial` | `smoke-abi-linux` | 32-bit time64 alias of utimensat |
| `time` | time | `partial` | `smoke-proc-stress` | x86_64-only legacy entry (spare slot 1003); sys_time reads the realtime clock into a time_t |
| `pause` | signals | `partial` | `smoke-proc-stress` | x86_64-only legacy entry (spare slot 1004); parks the task until a signal arrives, returning -EINTR |
| `utime` | path/fs | `partial` | `smoke-vfs-stress` | x86_64-only legacy entry (spare slot 1005); struct utimbuf wrapper over vfs_utimensat |
| `utimes` | path/fs | `partial` | `smoke-vfs-stress` | x86_64-only legacy entry (spare slot 1006); struct timeval[2] wrapper over vfs_utimensat |
| `get_thread_area` | arch | `partial` | `smoke-abi-linux` | x86_64-only legacy entry (spare slot 1007); reports the FS-base TLS pointer from the trap frame |
| `chroot` | path/fs | `full` | `smoke-vfs-edge`, `smoke-pivot-root` | root taken as a (mount, vnode) pair; `..` escape refused |
| `mknodat` | path/fs | `partial` | `smoke-vfs-stress`, `btrfs_stream_test.py` | Btrfs persists regular files, FIFOs, sockets and character/block devices. Other backends vary by inode type. |
| `set_thread_area` | arch | `partial` | `smoke-abi-linux` | implemented subset; architecture-specific semantics remain bounded |
| `exit` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `exit_group` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `waitid` | process | `partial` | `smoke-proc-stress`, `cpu-accounting-test` | Optional raw syscall rusage output supports WNOWAIT observation before collection. |
| `getpid` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `getppid` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `gettid` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `set_tid_address` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `set_robust_list` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `get_robust_list` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `capget` | capabilities | `partial` | `smoke-abi-linux` | small kernel capability model, not full Linux security semantics |
| `capset` | capabilities | `partial` | `smoke-abi-linux` | small kernel capability model, not full Linux security semantics |
| `getuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `geteuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getegid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setreuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setregid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setresuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getresuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setresgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getresgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setfsuid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setfsgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getpgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setpgid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setsid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `clone` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `execve` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `execveat` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `wait4` | process | `partial` | `smoke-proc-stress`, `cpu-accounting-test` | Reports child group usage on a wait event. WNOHANG without an event leaves the output untouched. |
| `ptrace` | process/debug | `partial` | `smoke-ptrace` | kernel-internal debug interface (proc_debug_*); TRACEME/ATTACH/SEIZE/INTERRUPT/DETACH/CONT/SYSCALL/SINGLESTEP(x86_64), GETREGS/SETREGS, PEEK/POKE, GETSIGINFO, SETOPTIONS, GETREGSET; TRACEFORK/CLONE events and riscv64 single-step not implemented |
| `sched_yield` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_get_priority_max` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_get_priority_min` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_getaffinity` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_setaffinity` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_getparam` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_setparam` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_getscheduler` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_setscheduler` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_rr_get_interval` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `sched_rr_get_interval_time64` | scheduler | `partial` | `smoke-abi-linux` | 32-bit time64 alias of sched_rr_get_interval |
| `getpriority` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `setpriority` | scheduler | `partial` | `smoke-proc-stress` | policy/priority/affinity compatibility is bounded by current scheduler state |
| `reboot` | system | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `prctl` | system | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `prlimit64` | system | `partial` | `smoke-abi-linux`; `python3 -m unittest tools.tests.test_prlimit_abi` | shell/prlimit consumers: input/output pairs may alias; input is captured before output; inverted pairs return EINVAL without changing limits or output; explicit self-pid references are released; read and write of another task use the existing uid/CAP_SYS_RESOURCE policy; a nonexistent pid returns ESRCH even with both pointers NULL. Targeted production C/Rust host check with modeled lookup/usercopy; full Linux credential matching and concurrent pair atomicity are not established. |
| `getrlimit` | system | `partial` | `smoke-abi-linux`; `python3 tests/tools/tests/test_rlimit_policy_host.py` | RLIMIT_NPROC and RLIMIT_AS report UINT64_MAX by default and preserve an explicit zero. Fork enforces zero RLIMIT_NPROC for unprivileged callers. mmap, mremap and brk enforce RLIMIT_AS on address-space growth. Independent soft/hard pairs remain a gap. |
| `setrlimit` | system | `partial` | `smoke-abi-linux`; `python3 tests/tools/tests/test_rlimit_policy_host.py` | Supported resources reject soft > hard with EINVAL. RLIMIT_FSIZE stores separate soft/hard limits for the thread group and enforces the soft limit on regular-file writes and growth. Attempts to start a write at or beyond the limit send SIGXFSZ and return EFBIG. Stack and nofile retain their existing ceilings. |
| `getrusage` | system | `partial` | `smoke-abi-linux`, `cpu-accounting-test` | Thread, process and waited-child CPU samples, peak RSS in KiB, faults, 512-byte block counts and context switches. |
| `kill` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `tkill` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `tgkill` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sigaction` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sigprocmask` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sigtimedwait` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `rt_sigtimedwait_time64` | signals | `partial` | `smoke-abi-linux` | 32-bit time64 alias of rt_sigtimedwait |
| `rt_sigqueueinfo` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pidfd_send_signal` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `pidfd_open` | process | `full` | `smoke-syscall-ext` | creates a pidfd for a live pid; requires CAP_SYS_PTRACE or same-user |
| `pidfd_getfd` | process | `full` | `smoke-syscall-ext` | duplicates a target pidfd's fd into the caller; requires CAP_SYS_PTRACE or same-user |
| `sigreturn` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sigsuspend` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sigaltstack` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `brk` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `mmap` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `munmap` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `mprotect` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `msync` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `madvise` | memory | `partial` | `smoke-mm-stress`; `application_runtime_guest.py --check madvise-fork-range` (RV64 SMP2 / Linux reference) | fork advice changes only the requested pages; WIPEONFORK retains a zero-filled child mapping, KEEPONFORK restores inheritance. Other Linux edge semantics remain gaps. |
| `mremap` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `shm_open` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `memfd_create` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `shmget` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `shmat` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `shmdt` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `shmctl` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `semget` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `semctl` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `semtimedop` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `semtimedop_time64` | ipc | `partial` | `smoke-abi-linux` | 32-bit time64 alias of semtimedop |
| `semop` | ipc | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `msgget` | ipc | `full` | `smoke-syscall-ext` | SysV message queue create/open (kernel/ipc/sysv_msg.c) |
| `msgsnd` | ipc | `full` | `smoke-syscall-ext` | SysV message send with blocking and IPC_NOWAIT |
| `msgrcv` | ipc | `full` | `smoke-syscall-ext` | SysV message receive with type selection and MSG_NOERROR |
| `msgctl` | ipc | `full` | `smoke-syscall-ext` | SysV msg IPC_RMID/STAT/SET with 64-bit ds layout |
| `mq_open` | ipc | `full` | `smoke-syscall-ext` | POSIX mq open/create returning an fd (kernel/ipc/posix_mq.c) |
| `mq_unlink` | ipc | `full` | `smoke-syscall-ext` | POSIX mq unlink |
| `mq_timedsend` | ipc | `full` | `smoke-syscall-ext` | POSIX mq priority send with absolute timeout |
| `mq_timedsend_time64` | ipc | `full` | `smoke-syscall-ext` | 32-bit time64 alias of mq_timedsend |
| `mq_timedreceive` | ipc | `full` | `smoke-syscall-ext` | POSIX mq priority receive with absolute timeout |
| `mq_timedreceive_time64` | ipc | `full` | `smoke-syscall-ext` | 32-bit time64 alias of mq_timedreceive |
| `mq_notify` | ipc | `full` | `smoke-syscall-ext` | POSIX mq signal notification registration |
| `mq_getsetattr` | ipc | `full` | `smoke-syscall-ext` | POSIX mq attribute get/set (flags only) |
| `bpf` | bpf | `partial` | `smoke-abi-linux` | KEP-backed BPF_PROG_LOAD/ATTACH/DETACH only; no BPF maps; target_fd is an A20OS extension-point id |
| `clock_settime` | time | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `clock_settime64` | time | `partial` | `smoke-abi-linux` | 32-bit time64 alias of clock_settime |
| `clock_gettime` | time | `partial` | `smoke-proc-stress`, `cpu-accounting-test` | Process and thread CPU clocks measure scheduled runtime, including exited group members. Encoded PROF/VIRT clocks use scheduler samples. |
| `clock_gettime64` | time | `partial` | `smoke-abi-linux` | 32-bit time64 alias of clock_gettime |
| `clock_gettime32` | time | `partial` | `smoke-proc-stress`, `cpu-accounting-test` | Legacy ARM timespec output with signed seconds and CPU clock support. |
| `clock_getres` | time | `partial` | `smoke-proc-stress`, `cpu-accounting-test` | CPU clocks report hardware counter or scheduler sample resolution according to the clock kind. |
| `clock_getres_time64` | time | `partial` | `smoke-abi-linux` | 32-bit time64 alias of clock_getres |
| `nanosleep` | time | `full` | `smoke-proc-stress`, `test_sleep_abi` | explicit legacy time32/time64 wire layouts; interrupted relative sleeps return EINTR with remaining time in the matching layout; negative/range checks, usercopy faults and deadline overflow covered by production host tests |
| `clock_nanosleep` | time | `full` | `smoke-timer-edge`, `test_sleep_abi` | explicit legacy time32/time64 wire layouts; relative and TIMER_ABSTIME sleeps, past-abstime immediate return, relative EINTR remainder in matching layout, absolute remainder untouched, usercopy/range checks and overflow-safe deadline |
| `clock_nanosleep_time64` | time | `full` | `smoke-timer-edge` | time64 entry always decodes two signed 64-bit fields, independently of legacy ARM time32 dispatch |
| `getitimer` | time | `full` | `smoke-timer-edge`, `cpu-accounting-test` | ITIMER_REAL remaining from the alarm heap; ITIMER_VIRTUAL/PROF remaining in scheduler accounting ticks; smoke-timer-edge (PASS 2026-09-26) |
| `setitimer` | time | `full` | `smoke-timer-edge`, `cpu-accounting-test` | ITIMER_REAL delivers SIGALRM off the wall-clock alarm heap; ITIMER_VIRTUAL/PROF deliver SIGVTALRM/SIGPROF on thread-group CPU samples (user / user + system) with interval reload and disarm-on-zero; EINVAL validation; smoke-timer-edge (PASS 2026-09-26) |
| `timer_create` | time | `full` | `smoke-timer-edge` | SIGEV_SIGNAL/NONE/THREAD_ID with signo/tid validation; SIGEV_THREAD and unknown notify values refused EINVAL; clockids REALTIME/MONOTONIC/BOOTTIME plus RAW/COARSE/TAI aliases; CLOCK_PROCESS/THREAD_CPUTIME_ID refused EOPNOTSUPP (out of scope); smoke-timer-edge (PASS 2026-09-26) |
| `timer_delete` | time | `full` | `smoke-timer-edge` | deleted timers never deliver again; smoke-timer-edge (PASS 2026-09-26) |
| `timer_gettime` | time | `full` | `smoke-timer-edge` | reports the remaining time until expiry (zero when disarmed) plus the interval; smoke-timer-edge (PASS 2026-09-26) |
| `timer_gettime64` | time | `full` | `smoke-timer-edge` | 32-bit time64 alias of timer_gettime |
| `timer_getoverrun` | time | `full` | `smoke-timer-edge` | real overrun counting: expirations coalescing against a still-pending notification are counted and reported after delivery; smoke-timer-edge (PASS 2026-09-26) |
| `timer_settime` | time | `full` | `smoke-timer-edge` | TIMER_ABSTIME against the timer's clock, disarm-on-zero, drift-free periodic rearm, old_value remaining time, EINVAL validation; smoke-timer-edge (PASS 2026-09-26) |
| `timer_settime64` | time | `full` | `smoke-timer-edge` | 32-bit time64 alias of timer_settime |
| `adjtimex` | time | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `clock_adjtime` | time | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `gettimeofday` | time | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `settimeofday` | time | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `times` | time | `partial` | `smoke-proc-stress`, `cpu-accounting-test` | Process and waited-child user/system CPU samples in USER_HZ, including reaped threads and descendants. |
| `alarm` | time | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `uname` | system | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `sysinfo` | system | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `getgroups` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `setgroups` | credentials | `partial` | `smoke-userns` (PASS 2026-10-03) | supplementary-group list set is a subset; ids are translated through the caller's user namespace, and once `/proc/<pid>/setgroups` has been set to "deny" the call is refused with EPERM, which is the gate that makes the unprivileged gid_map path reachable at all |
| `umask` | system | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `syslog` | system | `partial` | `smoke-abi-linux` | real klog-ring backing: READ_ALL/READ_CLEAR/CLEAR/SIZE_BUFFER/CONSOLE_LEVEL/CONSOLE_OFF honoured; CLEAR_BOOT reports -EOPNOTSUPP (the ring keeps no boot boundary), OPEN/CLOSE and SIZE_UNCLEARED report -EINVAL; no per-uid ring ownership, so Linux's -EPERM for a non-owner read does not exist |
| `getrandom` | system | `partial` | `smoke-abi-linux`; `python3 -m unittest tools.tests.test_getrandom_abi` | musl getentropy/getrandom consumers: valid zero-length requests (including NULL) return 0 after flag validation; an initial usercopy failure returns EFAULT, a later failed chunk returns the completed prefix. Targeted host check compares Linux zero-length/invalid-flag/protected-page returns and executes the production adapter with modeled RNG/usercopy. This does not establish full RNG readiness or within-chunk partial-copy semantics. |
| `futex` | futex | `full` | `smoke-proc-stress`, `smoke-futex-stress` | WAIT/WAKE/BITSET/REQUEUE/CMP_REQUEUE/WAKE_OP plus bounded LOCK_PI/UNLOCK_PI/TRYLOCK_PI/WAIT_REQUEUE_PI/CMP_REQUEUE_PI; PI waiters donate EEVDF weight to the owner (single-level; chained pi_state walk out of scope); OWNER_DIED reacquire preserves the flag per Linux |
| `futex_time64` | futex | `full` | `smoke-abi-linux` | 32-bit time64 alias of futex |
| `membarrier` | system | `full` | `smoke-syscall-ext` | full command set (QUERY/GLOBAL/GLOBAL_EXPEDITED/REGISTER_*/PRIVATE_EXPEDITED/SYNC_CORE/RSEQ) with per-mm registration and a real cross-CPU barrier via reschedule IPI |
| `getcpu` | scheduler | `partial` | `smoke-proc-stress` | reports the current logical CPU and a single NUMA node; cache argument is ignored |
| `sync_file_range` | fd I/O | `partial` | `smoke-vfs-stress` | offset/nbytes range-checked against the inode size and unknown flag bits rejected with -EINVAL; WAIT_BEFORE alone reports -EOPNOTSUPP; the flush is whole-file because the VFS exposes no range-scoped writeback, which is a stronger guarantee than requested rather than a narrower one |
| `getsid` | credentials | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `rt_sigpending` | signals | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sethostname` | namespaces | `partial` | `smoke-abi-linux` | compatibility paths only; no full namespace model |
| `setdomainname` | namespaces | `partial` | `smoke-abi-linux` | compatibility paths only; no full namespace model |
| `mlock` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `munlock` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `mlockall` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `munlockall` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `mincore` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `personality` | system | `partial` | `smoke-abi-linux` | implemented subset; Linux edge semantics remain documented gaps |
| `vhangup` | system | `full` | `tools/probes/tty_jobcontrol_probe.py` (RV64 SMP2 / AArch64 SMP4, PASS 2026-11-16) | requires CAP_SYS_TTY_CONFIG in the initial user namespace; revokes old controlling-terminal descriptors, wakes blocked reads and signals the session leader. See [controlling terminals](../../../docs/zh/kernel/linux-abi/tty-jobcontrol.md) |
| `unshare` | namespaces | `partial` | `smoke-mntns`, `smoke-pidns` | CLONE_NEWNS creates a real mount namespace and CLONE_NEWPID a real pid namespace (effective for children; the caller's own ids do not move). CLONE_THREAD\|CLONE_NEWPID is EINVAL; the other CLONE_NEW* and the non-namespace unshare flags refuse with -EINVAL |
| `setns` | namespaces | `partial` | `smoke-mntns`, `smoke-pidns`, `smoke-userns`, `native-nsproxy-rv` | joins mount, user and pid namespace members via /proc/<pid>/ns/{mnt,user,pid,pid_for_children} fds (CAP_SYS_ADMIN/root/same-uid). Each call still receives one fd, but all three live in a task-private refcounted nsproxy; Native `A20_NS_PROXY` + `ns_apply` is the atomic multi-member form. Other ns targets refuse with -EINVAL |
| `pivot_root` | namespaces | `full` | `smoke-pivot-root` | real pivot over the mount tree; no shared-subtree propagation (no MS_SHARED mounts) |
| `get_mempolicy` | memory | `partial` | `smoke-mm-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `sched_setattr` | scheduler | `partial` | `sched_stress`, AArch64 SMP2 | full struct sched_attr wire layout; supports SCHED_DEADLINE runtime/deadline/period with per-CPU 95% admission and tick-based EDF/throttle; deadline misses set SCHED_FLAG_DL_OVERRUN in sched_getattr; util-clamp and reclaim remain unsupported |
| `sched_getattr` | scheduler | `partial` | `smoke-proc-stress` | full struct sched_attr wire layout; reports policy/flags/nice/priority; no util-clamp or deadline fields |
| `clone3` | process | `partial` | `smoke-proc-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `openat2` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `inotify_add_watch` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `inotify_rm_watch` | path/fs | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `syncfs` | fd I/O | `partial` | `smoke-vfs-stress` | implemented subset; Linux edge semantics remain documented gaps |
| `fanotify_init` | path/fs | `partial` | `smoke-syscall-ext` | FAN_CLASS_NOTIF + FID reporting on the shared notify backend; content/pre-content classes (-EINVAL) and unknown flag bits (-EINVAL) refused; per-event fds not supported |
| `fanotify_mark` | path/fs | `partial` | `smoke-syscall-ext` | ADD/REMOVE/DONT_FOLLOW/ONLYDIR marks on the shared notify backend; validated: bad fd -EBADF, NULL path -EFAULT, ADD+REMOVE/none/unknown flags/zero or unknown mask -EINVAL, missing path -ENOENT, ONLYDIR on a regular file -ENOTDIR, remove-unmarked -ENOENT; full Linux mark flags not supported |
| `signalfd4` | signals | `partial` | `smoke-signalfd-stress` | implemented subset; create/mask-update/read/poll/epoll; Linux edge semantics remain documented gaps |
| `acct` | system | `full` | `smoke-syscall-ext` | writes Linux v3 acct records on process exit; disabled by acct(NULL) |
| `add_key` | keyring | `partial` | `smoke-keyring-rust`, `smoke-keyring-c`; `docs/zh/kernel/linux-abi/keyring.md` | add/update/link/search/read; owner, group and other permission classes gate the operation; no key type instantiators |
| `request_key` | keyring | `partial` | `smoke-keyring-rust`, `smoke-keyring-c`; `docs/zh/kernel/linux-abi/keyring.md` | searches session then user keyrings under SEARCH permission; callout_info ignored |
| `keyctl` | keyring | `partial` | `smoke-keyring-rust`, `smoke-keyring-c`; `docs/zh/kernel/linux-abi/keyring.md` | GET_KEYRING_ID/JOIN/CHOWN/SETPERM/SET_TIMEOUT/LINK/UNLINK/SEARCH/DESCRIBE/READ/CLEAR/INVALIDATE; permission masks gate read/search/link/describe and ring write; describe length query retains a compatibility quirk; remaining commands return -EOPNOTSUPP |
| `io_setup` | aio | `partial` | `smoke-syscall-ext` | kernel AIO contexts (kernel/fs/aio.c); synchronous pread/pwrite/fsync/fdatasync execution with completion queue |
| `io_destroy` | aio | `partial` | `smoke-syscall-ext` | context teardown; reaped automatically on mm destroy |
| `io_submit` | aio | `partial` | `smoke-syscall-ext` | PREAD/PWRITE/FSYNC/FDSYNC executed synchronously through VFS; POLL/NOOP and other opcodes -EINVAL |
| `io_getevents` | aio | `partial` | `smoke-syscall-ext` | waits for min_nr completions with timeout; copies io_event records |
| `io_pgetevents` | aio | `partial` | `smoke-syscall-ext` | io_getevents with sigarg accepted; temporary signal-mask semantics are not yet applied |
| `io_pgetevents_time64` | aio | `partial` | `smoke-syscall-ext` | RISC-V32 time64 alias; shares io_pgetevents signal-mask limitation |
| `io_cancel` | aio | `partial` | `smoke-syscall-ext` | reports in-flight iocb results; synchronous execution cannot abort a running op |
| `init_module` | modules | `partial` | `smoke-syscall-ext` | stages a module image and loads it through the A20OS drvmod ET_REL loader; requires CAP_SYS_MODULE |
| `delete_module` | modules | `partial` | `smoke-syscall-ext` | unloads a drvmod module by name; pinned (driver-registered) modules return -EBUSY |
| `finit_module` | modules | `partial` | `smoke-syscall-ext` | loads a drvmod module from an already-open fd; requires CAP_SYS_MODULE |
| `userfaultfd` | memory | `partial` | `smoke-syscall-ext` | MISSING-mode anonymous ranges; UFFDIO_API/REGISTER/UNREGISTER/COPY/ZEROPAGE/WAKE; no fork/shmem/WP modes |
| `perf_event_open` | perf | `partial` | `smoke-syscall-ext`, `cpu-accounting-test` | PERF_TYPE_SOFTWARE events (per-task clocks in nanoseconds, page faults, context switches); read(2)+ENABLE/DISABLE/RESET/PERIOD/ID; no PMU or hardware events, no mmap ring; PERF_FLAG_FD_OUTPUT and the SET_OUTPUT ioctl report -EOPNOTSUPP rather than accepting an output fd and discarding it |
| `arch_prctl` | arch | `partial` | `smoke-proc-stress` | x86_64 ARCH_SET/GET_FS/GS and GET_CPUID; non-x86 fallback -EOPNOTSUPP (arch-correct) |
| `restart_syscall` | system | `partial` | `smoke-syscall-ext` | replays the dispatcher-saved interrupted syscall (nr+args restart block); -ENOSYS with nothing pending; nanosleep-style argument rewriting not modeled |
| `kcmp` | process | `partial` | `smoke-syscall-ext` | Linux-exact type enum incl. KCMP_EPOLL_TFD over open-file identity; both targets gated by CAP_SYS_PTRACE or ptrace access |
| `readahead` | fd I/O | `partial` | `smoke-vfs-stress` | prefetches pages through the page cache (kernel/fs/page_cache.c) |
| `cachestat` | fd I/O | `partial` | `smoke-vfs-stress` | honors struct cachestat_range byte window via page_cache_file_range_stats; writeback/evicted counters are zero by design |
| `lookup_dcookie` | system | `partial` | `smoke-abi-linux` | resolves cookies from the kernel dcookie registry (kernel/fs/dcookie.c); producers register (vnode,path) pairs |
| `quotactl` | system | `partial` | `smoke-abi-linux` | quota core (kernel/fs/quota.c): Q_QUOTAON/OFF, GETFMT, GETINFO/SETINFO, GETQUOTA/SETQUOTA (CAP_SYS_ADMIN), GETNEXTQUOTA, Q_SYNC |
| `quotactl_fd` | system | `partial` | `smoke-abi-linux` | same command set addressed through the fd's own mount |
| `remap_file_pages` | memory | `partial` | `smoke-mm-stress` | rebinds a shared file-mapping window to pgoff via munmap+MAP_FIXED re-entry under seal checks; restores original contents on remap failure |
| `memfd_secret` | ipc | `partial` | `smoke-abi-linux` | secret memfd: mmap and pidfd_getfd restricted to the creator euid (-EACCES otherwise) |
| `rseq` | process | `full` | `smoke-syscall-ext`, `smoke-syscall-ext-smp2` | publishes cpu_id/cpu_id_start/node_id/mm_cid into the registered area at registration and every dispatch; flags outside 1/2/4, rseq_len < 32 and a NULL area are rejected without publishing; preemption sequence-abort delivery is out of scope |
| `process_vm_readv` | process | `partial` | `smoke-syscall-ext` | cross-process copy via kernel/mm/process_vm.c with capability checks |
| `process_vm_writev` | process | `partial` | `smoke-syscall-ext` | cross-process copy via kernel/mm/process_vm.c with capability checks |
| `process_madvise` | process | `partial` | `smoke-syscall-ext` | applies madvise hints to a target process's ranges |
| `process_mrelease` | process | `partial` | `smoke-syscall-ext` | reports -ENOSYS: NOT implemented. A pidfd here stores a bare pid and holds no task reference, so there is no detached mm to release — the mm is already reaped at exit. A wrong descriptor is still diagnosed (-EBADF) before the -ENOSYS |
| `futex_waitv` | futex | `partial` | `smoke-futex-stress` | waits on an array of futexes with per-entry bitset flags; entry implemented and shares the futex core, but the array/bitset boundary cases have no dedicated guest test yet |
| `futex_requeue` | futex | `partial` | `smoke-futex-stress` | standalone FUTEX_REQUEUE-equivalent syscall over the shared futex core; no dedicated guest test yet |
| `set_mempolicy` | memory | `partial` | `smoke-mm-stress` | single-NUMA-node policy storage; no physical NUMA migration |
| `mbind` | memory | `partial` | `smoke-mm-stress` | validates and stores policy for a range; single-node no-op |
| `migrate_pages` | memory | `partial` | `smoke-mm-stress` | single-node no-op |
| `move_pages` | memory | `partial` | `smoke-mm-stress` | reports all pages on node 0 |
| `set_mempolicy_home_node` | memory | `partial` | `smoke-mm-stress` | single-node no-op |
| `name_to_handle_at` | path/fs | `full` | `smoke-vfs-stress` | kernel-side opaque handle registry (kernel/fs/file_handle.c) |
| `open_by_handle_at` | path/fs | `full` | `smoke-vfs-stress` | reopens a handle's vnode through the registry |
| `fsopen` | path/fs | `partial` | `smoke-vfs-edge` | creates a filesystem context fd; accepts `FSOPEN_CLOEXEC` and, like Linux, is not readable (`read(2)` returns `EINVAL`) |
| `fsconfig` | path/fs | `partial` | `smoke-vfs-edge` | Linux command numbering: 0 flag, 1 string, 3 path, 6 create; 2/5 return `EOPNOTSUPP` |
| `fsmount` | path/fs | `partial` | `smoke-vfs-edge` | returns a detached mount fd (`vfs_mount_detached`); closing it before attach destroys the mount |
| `fspick` | path/fs | `partial` | `smoke-vfs-stress` | returns a context fd bound to an existing mount |
| `open_tree` | path/fs | `partial` | `smoke-vfs-stress` | returns an O_PATH-style fd for a vnode tree |
| `move_mount` | path/fs | `partial` | `smoke-vfs-edge` | `MOVE_MOUNT_F_EMPTY_PATH` attaches a detached mount fd at the target; the path form repoints a table entry |
| `mount_setattr` | path/fs | `partial` | `smoke-vfs-stress` | validates the path; per-mount attribute changes not supported |
| `io_uring_setup` | aio | `partial` | `smoke-syscall-ext` | kernel-memory SQ/CQ rings mapped into the caller (kernel/fs/io_uring.c) |
| `io_uring_enter` | aio | `partial` | `smoke-syscall-ext` | executes SQEs synchronously through the VFS (NOP/READ/WRITE/FSYNC/CLOSE) |
| `io_uring_register` | aio | `partial` | `smoke-syscall-ext` | accepts file and eventfd registration |
| `landlock_create_ruleset` | security | `partial` | `smoke-security-release` | validates size/flags/zero extensions; only READ_FILE/WRITE_FILE accepted; unsupported restrictions fail closed |
| `landlock_add_rule` | security | `partial` | `smoke-security-release` | adds bounded canonical path prefixes; frozen on installation; grants union at component boundaries |
| `landlock_restrict_self` | security | `partial` | `smoke-security-release` | no-cap/no-new-privs permission gate; pins frozen policy across fork/exec and fd close |
| `ioprio_set` | scheduler | `full` | `smoke-syscall-ext` | validates and stores I/O priority per task with class/level validation and permission checks |
| `ioprio_get` | scheduler | `full` | `smoke-syscall-ext` | returns the task I/O priority |
| `pkey_alloc` | memory | `full` | `smoke-mm-stress` | allocates a protection key slot per task |
| `pkey_free` | memory | `full` | `smoke-mm-stress` | frees a protection key slot |
| `pkey_mprotect` | memory | `full` | `smoke-syscall-ext`, `smoke-syscall-ext-smp2` | mprotect with an allocated pkey; pkey == -1 is the documented mprotect fallback; an unallocated non-negative key is -EINVAL |
| `mlock2` | memory | `partial` | `smoke-mm-stress` | mlock with flags (only 0 supported) |
| `mseal` | memory | `partial` | `smoke-mm-stress` | real VMA seal semantics: core MM enforces VM_SEALED against mmap-FIXED overwrite, mprotect, munmap, mremap, brk shrink and madvise DONTNEED/FREE/REMOVE with -EPERM; inherited by fork; no /proc/smaps Sealed reporting or userfaultfd interplay |
| `seccomp` | system | `partial` | `smoke-abi-linux` | classic-BPF engine (verifier+interpreter), STRICT whitelist, filter chains inherited at fork, KILL/TRAP(SIGSYS)/ERRNO/LOG at dispatch; TSYNC/LOG flags and USER_NOTIF refused at install |
| `kexec_load` | system | `partial` | `smoke-elf-kexec-rust`, `smoke-kexec-handoff` | validates and stages physical segments transactionally; RV64 QEMU virt executes through machine_kexec, other platforms remain unsupported |
| `kexec_file_load` | system | `partial` | `smoke-elf-kexec-rust`, `smoke-kexec-handoff` | expands PT_LOAD segments, zero-fills BSS tails and translates the entry; supports unload, rejects initrd/cmdline replacement and unsupported flags |
| `nfsservctl` | system | `full` | `smoke-abi-linux` | removed in Linux 4.19; -ENOSYS is the correct Linux 4.19+ behavior |
| `map_shadow_stack` | arch | `full` | `smoke-abi-linux` | x86_64 builds allocate a guard-page-backed CET stack and honor SHADOW_STACK_SET_TOKEN; other architectures keep arch-correct -ENOSYS |
| `futex_wait` | futex | `full` | `smoke-proc-stress` | split-out futex_wait with timespec timeout |
| `futex_wake` | futex | `full` | `smoke-proc-stress` | split-out futex_wake |
| `rt_tgsigqueueinfo` | signals | `partial` | `smoke-proc-stress` | queue a signal to a specific thread of a tgid |
| `riscv_hwprobe` | arch | `partial` | `smoke-abi-linux` | RISC-V hardware probing; reports IMA base behaviour |
| `riscv_flush_icache` | arch | `partial` | `smoke-abi-linux` | RISC-V icache flush over a range |
| `setxattrat` | path/fs | `partial` | `smoke-vfs-stress` | setxattr relative to a dirfd (Linux 6.x) |
| `getxattrat` | path/fs | `partial` | `smoke-vfs-stress` | getxattr relative to a dirfd (Linux 6.x) |
| `listxattrat` | path/fs | `partial` | `smoke-vfs-stress` | listxattr relative to a dirfd (Linux 6.x) |
| `removexattrat` | path/fs | `partial` | `smoke-vfs-stress` | removexattr relative to a dirfd (Linux 6.x) |
| `statmount` | path/fs | `partial` | `smoke-vfs-stress` | reports mount attributes into a statmnt buffer |
| `listmount` | path/fs | `partial` | `smoke-vfs-stress` | lists mount ids in the mount table |
| `listns` | namespaces | `full` | `smoke-mntns` | reports the caller's real mount-namespace id for CLONE_NEWNS (or nstype 0), the Linux init-namespace ino for pid/uts/user/ipc/net/cgroup, and -EINVAL for any nstype with no namespace object — never a fabricated id |
| `open_tree_attr` | path/fs | `partial` | `smoke-vfs-stress` | open_tree with attribute query |
| `file_getattr` | path/fs | `partial` | `smoke-syscall-ext` | LoongArch-only fileattr syscall (468); VFS core reports an empty attribute set (flags=0, masks=0) |
| `file_setattr` | path/fs | `partial` | `smoke-syscall-ext` | LoongArch-only fileattr syscall (469); refuses non-empty flag requests with -EOPNOTSUPP |
| `lsm_get_self_attr` | security | `full` | `smoke-syscall-ext` | reports Landlock restriction state |
| `lsm_set_self_attr` | security | `full` | `smoke-syscall-ext` | returns -EOPNOTSUPP (restrict via landlock_restrict_self) |
| `lsm_list_modules` | security | `full` | `smoke-syscall-ext` | lists capability + landlock modules |
| `a20_channel_pair` | a20-ipc | `full` | `smoke-a20-channel` | A20OS extension: create a channel pair as fds (read/write per message); Linux ABI bridge to the unified channel IPC |
| `a20_task_checkpoint` | a20-ckpt | `full` | `smoke-kexec-svc-checkpoint` | A20OS extension (923): freeze a single-threaded task and serialize registers/address space/fd table to an A20CKPT1 image |
| `a20_task_restore` | a20-ckpt | `full` | `smoke-kexec-svc-checkpoint` | A20OS extension (924): replace the caller with the checkpointed image (restore-as-exec); never returns on success |
| `a20_audit_read` | a20-audit | `partial` | `audit_read_test` | Privileged nonblocking read of bounded security audit records. |
| `a20_registry_client` | a20-ipc | `full` | `smoke-a20-channel` | A20OS extension: open the well-known service-registry client endpoint as an fd |
| `a20_driver_activate` | a20-drv | `full` | `smoke-drvmod-riscv64` + `drvctl install`/`activate` | A20OS extension (925): activate an installed `.a20drv` package by name through `driver_manager`, including user-service spawn and StartInfo capability injection |
| `a20_envelope_create` | a20-envelope | `full` | `smoke-envelope` | A20OS extension: create a capability envelope from a policy struct (docs/zh/research/05) |
| `a20_envelope_enter` | a20-envelope | `full` | `smoke-envelope` | A20OS extension: attach the calling process to an envelope; monotone, a second enter fails |
| `a20_envelope_revoke` | a20-envelope | `full` | `smoke-envelope` | A20OS extension: revoke an envelope, with optional KILL_ON_EXPIRE of the hosted process |
| `a20_envelope_stats` | a20-envelope | `full` | `smoke-envelope` | A20OS extension: query envelope budget and usage counters |
| `a20_envelope_audit` | a20-envelope | `full` | `smoke-envelope` | A20OS extension: run the runtime invariant audit over envelope state (E8) |
| `a20_envelope_acquire_race_test` | a20-envelope | `full` | `envelope_smoke` built with `ENVELOPE_ACQUIRE_RACE_TEST=1` | Test-only build variant (`CONFIG_ENVELOPE_ACQUIRE_RACE_TEST`): arm/cancel/result injection at the descriptor-install mediation boundary; no production dispatch entry |
| `hyp_vm_create` | hypervisor | `full` | `smoke-hyp-selftest` | A20OS extension: create a stage-2 address space; -EOPNOTSUPP when the CPU has no H extension |
| `hyp_vm_load` | hypervisor | `full` | `smoke-hyp-vcpu` | A20OS extension: copy bytes into guest RAM, one host page per stage-2 mapping |
| `hyp_vcpu_create` | hypervisor | `full` | `smoke-hyp-vcpu` | A20OS extension: create a vcpu pinned to an entry GPA |
| `hyp_vcpu_run` | hypervisor | `full` | `smoke-hyp-vcpu` | A20OS extension: run the guest to a terminal exit and return the reason |
| `hyp_vm_destroy` | hypervisor | `full` | `smoke-hyp-vcpu` | A20OS extension: drop the caller's own VM reference |
| `hyp_vcpu_destroy` | hypervisor | `partial` | `-` | A20OS extension: Drop the caller-owned vCPU reference; envelope callers denied; hardware-dependent |
| `hyp_console` | hypervisor | `partial` | `-` | A20OS extension: Configure guest console or transfer at most 256 bytes per call; envelope callers denied; hardware-dependent |
| `hyp_vm_set_ram` | hypervisor | `partial` | `-` | A20OS extension: Configure guest RAM mapping before execution; envelope callers denied; hardware-dependent |
| `hyp_vcpu_control` | hypervisor | `partial` | `-` | A20OS extension: Control vCPU lifecycle with a validated operation; envelope callers denied; hardware-dependent |
| `hyp_vcpu_irq` | hypervisor | `partial` | `-` | A20OS extension: Set or clear a validated virtual interrupt; envelope callers denied; hardware-dependent |
| `hyp_stats` | hypervisor | `partial` | `-` | A20OS extension: Copy a hypervisor statistics snapshot to the caller; envelope callers denied; hardware-dependent |
| `hyp_vm_smp` | hypervisor | `partial` | `-` | A20OS extension: Configure the bounded guest vCPU count; envelope callers denied; hardware-dependent |
| `hyp_vcpu_set_boot` | hypervisor | `full` | `smoke-hyp-a20os` | A20OS extension: set the guest entry registers a0=hartid, a1=DTB GPA |
| `hyp_vm_set_marker` | hypervisor | `full` | `smoke-hyp-a20os` | A20OS extension: name the guest console substring (max 32 bytes) that proves the guest reached its own banner |
| `hyp_vm_status` | hypervisor | `full` | `smoke-hyp-a20os` | A20OS extension: post-run exit reason and fault detail, marker_seen, guest console byte count |
<!-- LINUX_SYSCALL_COVERAGE_END -->

## Placeholder Resolution Record

Every former explicit `-ENOSYS` placeholder in `syscall_table.def` is now implemented; the table no longer contains fixed `-ENOSYS` placeholders. This record documents how each former placeholder was resolved.

| Syscall | Decision | Rationale | In Scope |
| --- | --- | --- | --- |
| `fanotify_init` | **implemented** | Now wired to the shared notify backend with FAN_CLASS_NOTIF + FID reporting. | Yes |
| `fanotify_mark` | **implemented** | ADD/REMOVE/DONT_FOLLOW/ONLYDIR marks on the shared notify backend. | Yes |
| `acct` | **implemented** | Writes Linux v3 accounting records on process exit. | Yes |
| `add_key` | **implemented** | Kernel keyring subsystem in `kernel/ipc/keyring.c`. | Yes |
| `request_key` | **implemented** | Session/user keyring search. | Yes |
| `keyctl` | **implemented** | Core keyctl commands; remaining cmds `-EOPNOTSUPP`. | Yes |
| `io_setup` | **implemented** | Kernel AIO contexts in `kernel/fs/aio.c`. | Yes |
| `io_destroy` | **implemented** | Context teardown. | Yes |
| `io_submit` | **implemented** | PREAD/PWRITE/FSYNC/FDSYNC through the VFS. | Yes |
| `io_getevents` | **implemented** | Completion wait/copy. | Yes |
| `io_cancel` | **implemented** | In-flight iocb result reporting. | Yes |
| `init_module` | **implemented** | Maps to the A20OS drvmod loader (privileged). | Yes |
| `delete_module` | **implemented** | drvmod unload by name (privileged). | Yes |
| `finit_module` | **implemented** | drvmod load from an fd (privileged). | Yes |
| `userfaultfd` | **implemented** | MISSING-mode anonymous ranges with PAGEFAULT events and COPY/ZEROPAGE resolution (`kernel/ipc/userfaultfd.c`); no fork/shmem/WP modes. | Yes |
| `perf_event_open` | **implemented** | PERF_TYPE_SOFTWARE events with read(2) and the core ioctls (`kernel/abi/linux/sys_perf.c`); no PMU/hardware events or mmap ring. | Yes |

`arch_prctl` is not one of these 16 direct placeholders. The x86_64 implementation supports `ARCH_SET_FS`/`ARCH_GET_FS` and `ARCH_SET_GS`/`ARCH_GET_GS` plus `ARCH_GET_CPUID`; unsupported operations return `-EINVAL`, and the generic non-x86_64 fallback returns `-EOPNOTSUPP` (the arch-correct answer on platforms without x86 segment registers). The generated table classifies it `partial` for the x86_64 surface with the arch fallback documented.

**Scope Note:** The remaining `-ENOSYS` returns in the ABI are the arch/version-correct Linux semantics, not placeholders: `nfsservctl` was removed in Linux 4.19 and `map_shadow_stack` is an x86 CET syscall, so `-ENOSYS` on RISC-V matches Linux. The syscalls above are `partial`: they cover the common ABI surface with documented gaps in Linux edge semantics.

本轮新增 hypervisor 扩展（仅静态检查，运行门禁待授权）：

| syscall | 编号 | 状态 | 说明 |
|---|---:|---|---|
| `hyp_vcpu_destroy` | 915 | implemented, unverified | 显式归还 vCPU slot 引用 |
| `hyp_console` | 916 | implemented, unverified | 每 VM 控制台配置/写入/读取，单次至多 256 字节 |
| `hyp_vm_set_ram` | 917 | implemented, unverified | 在首次分配前设置 RAM 窗口 |

后续共享核心接口（仅静态检查，未运行）：

| syscall | 编号 | 状态 | 说明 |
|---|---:|---|---|
| `hyp_vcpu_control` | 918 | implemented, unverified | kick/pause/resume/stop，所属 CPU 处理 |
| `hyp_vcpu_irq` | 919 | implemented, unverified | software/timer/external pending IRQ 队列 |
| `hyp_stats` | 920 | implemented, unverified | VM/vCPU/mapping/table 计数与空闲页 |
