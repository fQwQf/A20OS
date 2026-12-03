# 阶段 0 可重放差分记录（2026-12-03）

## 重放方式

Linux 参考侧：

```bash
python3 -I tests/tools/host-tests/stage0_linux_probe.py
```

A20OS 客体侧（分别产生/复用 smoke 日志）：

```bash
python3 tests/tools/smoke.py smoke-native-ipc
python3 tests/tools/smoke.py smoke-poll-edge
python3 tests/tools/smoke.py smoke-native-handle
python3 tests/tools/smoke.py smoke-native-futex
```

汇总对照：

```bash
python3 -I tests/tools/host-tests/stage0_diff.py
```

主机原始输出：`linux-host-probe.txt`；客体/主机汇总：`diff-record.txt`。运行汇总脚本要求上述 smoke 日志存在；脚本不自行启动 QEMU，以免把构建/启动时间混入差分判断。

## 主机 Linux 参考结果

| case | Linux 结果 |
|---|---|
| open_excl_existing | `EEXIST` |
| open_trunc | `size=0` |
| open_relative_dir | `success` |
| open_path | `fstat=ok;read=EBADF` |
| dup_shared_offset | `offset=3` |
| poll_timeout_zero | `empty=0;ready=1` |
| epoll_lt | `first=1;second=1` |
| epoll_et | `first=1;drained=0;second=1` |
| epoll_oneshot | `first=1;second=0;rearmed=1` |
| epoll_dup_alias | `events=2` |
| emfile_no_create | `open=EMFILE;exists=0` |

全部 11 个主机 case 的结果与脚本内期望一致，`stage0_linux_probe.py` 退出码为 0。

## A20OS 当前构建观测

| case | 客体日志/标记 | 结果 |
|---|---|---|
| open_excl_existing | `native-ipc-riscv64.log: [OPEN-EXCL] PASS` | PASS |
| open_trunc | `[OPEN-TRUNC] PASS` | PASS |
| open_relative_dir | `[OPEN-RELDIR] PASS` | PASS |
| open_path | `[OPEN-PATH] PASS` | PASS |
| emfile_no_create | `[EMFILE-SIDEEFFECT] PASS` | PASS |
| dup_shared_offset | `[SHARE-FORK] PASS`（共享打开实例偏移） | PASS |
| poll_timeout_zero | `POLL_EDGE: poll_timeouts ok` | PASS |
| epoll_lt / epoll_et | `POLL_EDGE: epoll_et_lt ok` | PASS |
| epoll_oneshot | `POLL_EDGE: epoll_oneshot ok` | PASS |
| epoll_dup_alias | `POLL_EDGE: epoll_dup ok` | PASS |
| native_bad_handle_after_close | `NATIVE_FILES: PASS bytes=2048 fnv=60f4edc5` | PASS |
| native_stat_only_read | 同上 fixture 内 `ACCESS` 断言 | PASS |
| native_missing_path | 同上 fixture 内 `NOT_FOUND` 断言 | PASS |
| native_queue_full | `[RES-QUEUE] PASS delivered=2 dropped=1` | PASS |
| native_user_copy_fault | `NATIVE_IPC: recv-txn partial-copy PASS` | PASS |
| native_cancel_destroy | `[WAIT-DESTROY] PASS` | PASS |
| native_watch_update_alias | `[DUAL-ABI-WAIT] PASS` | PASS |
| native_cancel | `[WAIT-CANCEL-RACE] PASS` | PASS |
| native_queued_events | `[RES-QUEUE] PASS delivered=2 dropped=1` | PASS |

`stage0_diff.py` 对这 20 项全部输出 PASS。

## 已记录的差异与采用决定

| 接口 | Linux 参考 | A20OS 当前 | 决定 |
|---|---|---|---|
| 缺失路径 errno | `ENOENT`（`open`） | Native `path_open` 对 `vfs_open_ref` 失败统一映射 `A20_ERR_NOT_FOUND`（`kernel/abi/native/sys_file.c:153`） | 保留 Native 现有粗粒度映射；阶段 0 只记录，不在本阶段精化 |
| 无效名称 | `EBADF` | Native 目录 handle 查找失败返回 `A20_ERR_BAD_HANDLE` | 两个 ABI 各自的名称空间错误，保留 |
| 只读权限 | `EBADF`/`EACCES` | Native `STAT`-only handle 读取返回 `A20_ERR_ACCESS` | 保留 Native rights 模型 |
| 队列满 | Linux 登记不因用户事件环容量丢登记 | Native eventq 环满保留旧记录、新记录不入环但唤醒 | 保留 Native 既有 push 语义；资源测试记录 `delivered=2 dropped=1` |
| 交付后用户拷贝失败 | Linux 按各调用返回 EFAULT，部分调用可能已消费数据 | Native recv 事务先 dequeue，再 rollback handle/指针，消息按现有契约消费 | 记录 `partial-copy PASS`；不把该差异当作通用回滚承诺 |
| 目标销毁/取消 | epoll 最后有效打开实例关闭时自动移除，DEL 已移除返回 ENOENT | Native 弱登记由销毁钩子摘除，cancel 返回 `NOT_FOUND` | 保留各自 ABI 语义；`WAIT-DESTROY` 固定 Native 结果 |

## 固定夹具与限制

- Native 文件错误/句柄/偏移/权限 fixture 位于 `user/tests/native-file-contract.h`，由 `user/tests/test_native_futex.c` 调用；本次日志中的 `NATIVE_FILES: PASS` 是 fixture 成功标记。该 smoke 最初随后在 `native_spawn_contract()` 的版本校验上以 `NATIVE_SPAWN_ERROR: 02` 停止，这不在本清单的文件/等待差分范围内。后续定位为夹具把 version 3 当作未知版本，而内核已接受 v1–v7；探针改为 version 8 后 `smoke-native-futex` 输出 `NATIVE_FILES`/`NATIVE_ATOMIC32`/`NATIVE_FUTEX: PASS`，原始日志见 `../2026-12-03-stage6/native-futex-smoke.log`。
- Linux 侧探针只使用宿主内核，不启动 QEMU；A20OS 侧日志来自 QEMU TCG 客体。两侧不是同一硬件/时钟，差分只比较归一化结果，不比较绝对时间。
- 本次 A20OS 客体日志来自既有 smoke 构建；测试子模块版本、实例参数和完整环境见 `../environment.txt` 与第六节。
