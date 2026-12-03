# 清单 2：文件表、能力表、eventpoll 与 Native eventq 的对象账本

生成输入：

```bash
rg -n 'max_handles|limits\.nofile|RLIMIT_NOFILE' kernel/abi kernel/proc
rg -n 'MAX_FILES|EPOLL_MAX_FDS|files->capacity' kernel/fs kernel/proc kernel/abi
```

原始输出：`raw-limits.txt`、`raw-maxfiles.txt`。

| 子系统 | 所有者/生命周期 | 外部键 | 订阅/取消键 | 引用类型 | 预算 | 主要错误 | 锁/摘除顺序 |
|---|---|---|---|---|---|---|---|
| Linux FD 表 | `task_t::files` → `files_struct`；`refcount` + `owners` | `int fd`；槽内 `vfile *` | eventpoll 登记键 `(fd, vfile->identity)`；`EPOLL_CTL_DEL` 用 fd+身份 | 每个槽一个 vfile ref；查询临时 ref；epoll target ref | `limits.nofile`/`nofile_max`，表容量 `MAX_FILES`（默认 4096，MCU 16），内嵌 64 槽 | `EMFILE`（编号/表满）、`EBADF` | `files->lock`；关闭/exec 摘槽后锁外 finalize |
| Native 能力表 | `task_t::a20_ht` → `a20_ht_internal`；表 `refcount` | `a20_handle_t` 槽号（`A20_HANDLE_NULL` 非槽） | watch 取消键 `target_handle`；普通 watch 以目标对象/类型更新 | 槽拥有对象 ref；lookup 临时 ref；message/in-flight ref | `max_handles` 默认 4096+64；初始 chunk 256（RV32 MCU 32）；逻辑上限 2<<20，条目按 chunk 惰性分配 | `BAD_HANDLE`、`NO_SPACE`、`ACCESS`、`EXPIRED`、`TYPE_MISMATCH` | 表锁；reserve→commit/abort；对象释放锁外 |
| Linux eventpoll | `vfile`（epoll fd）→ `epoll_t`；epoll 槽拥有 target ref | `epoll_item` 下标；登记 fd+identity | `EPOLL_CTL_DEL`/`MOD` 按 fd 查 `epoll_find`；就绪位掩码按 item | 每个 target vfile ref；watch 队列链接；等待快照 ref | 每实例 `EPOLL_MAX_FDS=1024`；全局 `g_epoll_watch_count` 观测 | `ENOENT`、`EEXIST`、`ENOSPC`、`ELOOP`、`EINVAL`、`EPERM` | `ep->lock` 管槽；watch 队列 detach；registry graph lock 防嵌套环 |
| Native eventq | `a20_eventq_t` refcount；watch entry 弱持有目标 | `a20_pending_event_t` 环；`source` handle | 普通 watch 以 `(target_object,target_type)` 更新；cancel 用 `target_handle` | watch 弱引用；等待时 `vfs_try_get_file_ref` 快照；环记录持 source handle 值而非对象 ref | 环默认 `A20_EVQ_DEFAULT_CAP=256`；任务/事件配额另计 | `NO_SPACE`（环满保留旧记录）、`NO_MEMORY`、`BAD_HANDLE`、`CANCELED`、`TIMED_OUT`、`WOULD_BLOCK` | 反向桶锁 → 队列锁；cancel/销毁唯一摘链者；释放锁外 |
| readiness 公共层 | 调用者持有的 vfile + wait queue token | 本地 fd 或 global vfile 指针 | source `(queue,key,deadline)`；状态 generation | 等待快照 ref；park token | 文件 source 上限 4；interest 数受 `MAX_FILES*3` 约束 | `RETRY`、`EINTR`、`EAGAIN`、`ENOMEM` | 采样→挂接→复查→park commit；unlink 后 park finish |

## 关键事实

- `max_handles` 与 `limits.nofile` 已分离：`sys_phase2.c` 的 `task_set_limits` 只设置能力表配额；Linux `nofile` 只由 rlimit/spawn 路径更新。
- `fdtable` 的 `next_fd` 是搜索提示而非唯一来源；`fdtable_next_open` 以槽位顺序枚举，procfs 不再逐号探测整个 `MAX_FILES`。
- eventpoll 登记以 `(fd, open-instance identity)` 区分 dup 别名；fd 数字复用不会冒充旧登记。
- eventq 的普通 watch 更新会替换同一 `(object,type)` 的旧 entry 并刷新 `target_handle`；cancel 以最后登记的 handle 查找。
- eventq 环满时保留已入环记录、唤醒等待者、新记录不入环；这与 eventpoll 的 ready 队列语义不同，测试已分别固定。
- eventpoll 嵌套通过 `epoll_check_cycle` 检测；Native eventq 的目标销毁通过弱登记摘除。
