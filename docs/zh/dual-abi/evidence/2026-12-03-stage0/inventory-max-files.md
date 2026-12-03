# 清单 3：按 MAX_FILES / 表容量遍历或分配空间的调用者

生成命令：

```bash
rg -n 'MAX_FILES|EPOLL_MAX_FDS|files->capacity' kernel/fs kernel/proc kernel/abi
```

原始输出：`raw-maxfiles.txt`（117 行，含测试与常量定义）。

| 类别 | 调用者/位置 | 遍历或分配方式 | 影响/当前结论 |
|---|---|---|---|
| 文件表核心 | `kernel/fs/fdtable.c:149-170` `fdtable_grow_locked` | 按 `capacity` 倍增，上限 `MAX_FILES`；搬移 fd/cloexec/mask | 扩容是单表锁事务；失败保留原表；容量不放到栈上 |
| 文件表核心 | `kernel/fs/fdtable.c:350-405` clone/validate/ordered detach | 按 `files->capacity` 或 Rust 状态枚举 | fork/exec/close 共用同一容量语义 |
| 文件表核心 | `kernel/fs/fdtable.c:420-512,826-906` close_on_exec/finalize 等 | 以 `files->capacity` 做临时 vfile 数组，锁外关闭 | `MAX_FILES` 不进入内核栈；批量关闭有界分配 |
| 编号分配/查找 | `kernel/fs/fdtable.c:993-1059` `fdtable_next_open`/pair lookup | 从 `start_fd` 到 `capacity` 顺序查 | procfs 和测试的按序枚举入口 |
| procfs | `kernel/fs/procfs/procfs.c:236-239` | 解析 `/proc/<pid>/fd/N` 的十进制编号，边界 `MAX_FILES` | 越界路径返回不存在，不扩散到表 |
| procfs 报告 | `kernel/fs/procfs/procfs_render.c:449` `gen_max_files` | 直接报告 `MAX_FILES` | `nr_open`/容量同源 |
| 检查点保存 | `kernel/proc/checkpoint.c:168` | 遍历 `files->capacity`，最多 `CKPT_MAX_FD=64` | 超限有界截断；未支持 fd 按 skip 策略记录 |
| 检查点恢复 | `kernel/proc/ckpt_restore.c:136,152` | 校验 fd `< MAX_FILES`；恢复时扫 `0..MAX_FILES-1` 关闭旧槽 | 恢复点是一次性 supervisor 路径；成功后调用者镜像替换 |
| fork | `kernel/fs/fdtable.c` `fdtable_copy_checked`（由 `proc_task_init_files` 调用） | 按源表容量克隆有效槽 | 目标表先构造后发布；失败保留目标原表 |
| CLONE_FILES | `kernel/fs/fdtable.c` `fdtable_share` | 共享 `files_struct`，增加 owner/表 ref | 不复制槽；exec/unshare 走同一所有权协议 |
| exec | `kernel/fs/fdtable.c` `fdtable_unshare`/`fdtable_close_on_exec` | unshare 克隆容量；cloexec 扫 capacity 批量摘除 | 失败保留共享表；成功只清理执行方私表 |
| exit | `kernel/fs/fdtable.c` `fdtable_close_all`/`release_files` | 全表释放与 owner/ref 结算 | 退出与 destroy 双路径幂等 |
| 诊断/预览 | `kernel/abi/linux/sys_advise_copy.c:238-239` | 把 fd 范围钳制到 `MAX_FILES-1` | 越界 fd 不参与复制预览 |
| rlimit 策略 | `kernel/abi/linux/rlimit_policy.rs:26,79,152` | 硬上限/初始值 `MAX_FILES` | 与 fd 表容量同一上限来源 |
| readiness 计数 | `kernel/fs/readiness.c:528` | interest 数量上限 `MAX_FILES*3` | 防止异常调用者构造无界数组 |
| Linux poll/select | `kernel/abi/linux/sys_fs.c:112,1082` | `nfds <= MAX_FILES` | 用户 fd_set 容量与内核表独立 |
| eventpoll 注册 | `kernel/fs/eventpoll.c` 多处；`eventpoll_state.rs:9` | 每实例 `EPOLL_MAX_FDS=1024` 的固定数组/位图 | 与 `MAX_FILES` 独立；超限 `ENOSPC` |
| Linux epoll 入口 | `kernel/abi/linux/sys_epoll.c:68` | `maxevents` 钳到 `EPOLL_MAX_FDS` | 用户事件数组按调用长度限制 |
| MCU 裁剪 | `kernel/include/core/consts.h:47-53` | `CONFIG_MCU` 时 `MAX_FILES=16` | Linux fd 表在 MCU Native-only 中基本裁剪；MCU 静态符号检查见第六节 |

## 审计结论

- 未发现把 `MAX_FILES` 大小数组放在内核栈上的生产路径；fdtable 明确使用堆临时数组或有界内嵌数组。
- `MAX_FILES`、`RLIMIT_NOFILE` 硬上限和 procfs `nr_open` 读取同一常量；eventpoll 有独立的 `EPOLL_MAX_FDS` 预算。
- fork、CLONE_FILES、exec、exit、procfs、checkpoint 都围绕同一 `files_struct`/`capacity` 语义；没有单独的逐号探测实现残留。
- 测试夹具 `kernel/fs/dual_abi_wait_test.c` 还使用 `MAX_FILES` 做最后合法编号、高位 dup 和 eventpoll 满额边界，见 `raw-maxfiles.txt`。
