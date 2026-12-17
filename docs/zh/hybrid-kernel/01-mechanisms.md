# 混合内核核心机制参考

本文档规范 A20OS 混合内核的核心通信、共享内存与服务监管机制。架构总览参见 [00-design.md](00-design.md)。

## IPC：`channel_call` 融合 RPC

`channel_call`（syscall `0x0508`，`kernel/abi/native/sys_native_ipc.c`）在一次陷入内完成"发送请求 + 等待回复"：

- 单次句柄查找（READ|WRITE）与单次参数校验；
- 请求入队后若对端存在阻塞的 RECV 等待者，走 priority-preempt 唤醒（两个 ABI 共享）；
- SDK 封装为 `a20_channel_call[_flags]`（`user/liba20rt/a20_channel.h`）。

契约：

- **每调用私有回复（阻塞默认路径）**：每次阻塞 `channel_call` 创建一对私有回复 channel，请求消息绑定服务侧回复端点；服务在来源端点上的下一次 `channel_send` 自动路由到该私有端点，因此多个客户端并发调用同一服务端点不会互相拿到对方的回复。原子丢弃/关闭消息时释放私有端点，等待方收到 `CANCELED`；调用被信号打断时私有端点进入任务孤链接管列表，避免服务端回复时看到突然关闭的对端。远端集群代理端点（`A20_CHAN_TYPE_REMOTE`）不启用该路径；
- 回复阶段复用 `recv_begin_donate` 的同核时间片捐赠；私有回复路径等待自己的 reply endpoint 时，通过 `reply_donate_from` 指向原请求端点，仍可把 CPU 直接交给停在原服务端点上的接收者（SMP 同 CPU 同样生效），回退时唤醒的也是原服务端点；
- `A20_MSG_LEGACY_REPLY` 显式选择旧的共享端点回复路径；`A20_MSG_NONBLOCK` 语义与普通 send/recv 一致且保持共享端点语义；
- 句柄随请求/回复传递，接收权限按 `ρ_recv = ρ_send ∩ ρ_transfer` 收敛；
- 小消息（≤ `A20_CH_INLINE_DATA_BYTES`，hosted 256 B / MCU 64 B）在 `channel_send`/`channel_call` 的栈上内联缓冲中拷贝，避免每条消息一次 `kmalloc`/`kfree`；更大负载仍走堆缓冲；
- 对端关闭返回 `CANCELED`；
- 发送方必须用 NULL 句柄数组表示"无句柄"（空数组被视为非法参数）。

## 时间片捐赠（同步 IPC 快路径）

`proc_park_commit_donate`（`kernel/proc/park.c`）在调用者因等待回复而阻塞时，若目标任务已完全 PARKED 且位于同一 CPU，则以 dispatch 引用直接 `context_switch`，绕过 runqueue 插入与选取，把剩余时间片交给被调者。

语义与限制：

- 捐赠深度恒为 1（捐赠者已 BLOCKED，不可再运行）；
- 跨 CPU、目标未停驻等不满足条件时回退普通调度路径，行为与常规 park/wake 完全一致；
- **同核捐赠（含 SMP）**：仅当目标任务已完全 PARKED、BLOCKED 且位于当前 CPU 时直接切换；跨 CPU、目标处于 PREPARING 或其他不满足条件的情况回退普通 park/wake 与 priority-preempt 路径；
- send 阶段的唤醒必须延迟（`a20_channel_send_dwc` 的 `defer_wake`），捐赠不可行时由 `recv_begin_donate` 补发延迟唤醒。

## 服务监管协议（svcmgr）

`user/svc/svcmgr.rs` 是系统监管者（`svcman.c` 是最小自愈演示，见 [00-design.md](00-design.md) 的命名说明）：

- 清单与依赖：`/etc/a20/services.conf` 是受保护的服务清单（root:root、组/其他不可写），`[service NAME]` 段按文件顺序拉起；每段声明 `path`、`endpoint_slot`、`ping`、`uid`/`gid`/`caps` 与 `allow_uid`/`allow_gid`/`allow_caps`，可选的 `max_handles` 给该 Native 服务设置独立的能力表硬配额（通过 `task_spawn` v8 在子进程 runnable 前应用），可选的 `max_memory_mb` 通过 v4 `RLIMIT_AS` 基线限制其 Native 地址空间/映射增长，可选的 `max_nproc` 通过 v4 `RLIMIT_NPROC` 限制其 uid 下的任务/线程数量（适合独立 uid 服务），可选的 `max_vmo_pages` 与 `cpu_quota_us`/`cpu_period_us` 通过 `task_spawn` v9 的独立服务 cgroup 资源组限制物化 VMO 物理页与 CPU 带宽。组名在加载期从 `/etc/group` 的第三字段解析，`%ARCH%` 与 `%A20_UFSD_BLK%` 在加载期展开；未知键、未知组、重复项与越界 capability 使 supervisor 启动失败，不存在编译期回退表。`args` 按空格切分为 argv（`argv[0]`=程序名，向量以空指针结尾）传给 `task_spawn`；
- Linux-ABI 服务：`linux_abi = 1` 的服务通过 `task_clone` + `execve` 启动，继承 supervisor 的 root 凭证，由 EXITED 事件监督并用同一 flap 预算重启（authd 走此类）；Native 服务则用带 uid/gid/caps 的 `task_spawn`；
- 端点传递：`task_spawn` v2 的 `target_slot` 把服务端点安装到子进程固定槽位（服务以编译期常量命名自己的端点），无需全局注册表；
- 崩溃检测：EventQ watch 服务 TASK handle 的 `A20_EVENT_EXITED`，`ev.data0` 即退出码；
- 健康探针：周期性 ping（默认 2s 周期、1.5s 超时），超时强杀；ping/pong 走独立于客户端点的专用通道（spawn 时安装于 `A20_SVC_PING_SLOT`），监管流量与客户端 RPC 回复队列隔离，通道随服务重启重新注册；
- 退出语义：`exit_code != 0` 视为崩溃进入重启策略；`exit_code == 0` 视为按需服务的正常完成（如目标设备不存在的 ufsd），不计入重启预算；
- 重启策略：指数退避重启，flap 预算（5 次/30s）防止崩溃风暴；重启 = 新建 channel 对 + 重新 spawn + 重新 watch，旧端点随对端关闭退役；
- 重绑：注册表按名解析返回当前端点；服务死亡后查找返回 `NOT_FOUND`，重启后客户端自动重绑。

## 服务注册表

`registry_claim`（syscall `0x0A03`，`kernel/abi/native/registry.c`）提供按名注册与解析：

- 引导期创建一对 well-known channel：服务端由 svcmgr 经 `sys_a20_registry_claim` claim，客户端端点安装进每个 native 任务的 `start_info.service_registry`（同样可由 Linux 程序经 `SYS_a20_registry_client` 取得为 fd）；
- 客户端按名解析得到服务端点；服务崩溃后注册条目失效，重启后重新 claim，客户端下次解析即重绑；
- claim 采用 CAS（`g_registry_owner_pid`），主人存活时返回 `ACCESS`；任务退出路径 `a20_registry_task_exit` 释放 claim 以便后继接管；
- 解析失败返回 `NOT_FOUND`（区别于"存在但忙"）。

## 共享内存 SPSC 环协议

`user/liba20rt/a20_shmring.h` 定义跨进程数据面协议：

- 全相对偏移布局（跨进程不同虚拟地址可用）；
- acquire/release 游标（单调递增，差值为可用/已用字节）；
- Dekker 门铃：`c_sleep`/`p_sleep` futex 字，以物理页为 key（`pt_translate`），跨进程有效；
- 非满非空路径零 syscall；字宽拷贝用于避免 freestanding 字节循环，后者在历史模拟器样本中明显更慢；本次未重新量化差值；
- 容量为 2 的幂，数据区紧随 64 字节头部。

## 用户态驱动契约

用户态驱动文件统一命名为 `*.a20drv`（与内核模块同一制品格式），但仍是普通可执行 ELF，而不是内核模块。每个文件必须定义 `.a20drv` 描述段，声明 `placement=user-service`、设备类型、稳定驱动名和可拥有的设备身份；执行加载器会校验该段。`rtcd-<arch>.a20drv`、`ubd-<arch>.a20drv` 与 `uinputd-<arch>.a20drv` 是当前用户态驱动。

统一驱动管理器（`kernel/drivers/core/driver_manager.c`）从 DriverStore `/bin/lib/drivers` 读取用户服务包的描述符，并在其设备真实存在时直接生成该用户进程（`driver_manager_spawn_user`）；描述符声明 `SUPERVISED` 的包（如 rtcd）生命周期归服务监督者 svcmgr，管理器只记录。每个设备只有一个 owner：用户拥有的窗口（`udriver_mmio_user_owned`）只允许内核 read-only 探针绑定。完整的跨权限域 `.a20drv` 格式见 [`kernel-modules.md`](../drivers/guide/kernel-modules.md)。

`kernel/drivers/udriver/udriver.c` + syscall `0x0C00–0x0C09`（处理在 `kernel/abi/native/sys_native_device.c`）：

- MMIO 授权：`device_map_mmio` 只允许映射白名单内的设备物理窗口（窗口表按板静态注册），任务无法映射任意内存或其他设备；`user_owned` 窗口在映射前强制当前任务先 `device_claim`；
- 所有权仲裁：`device_claim/release`（`0x0C07/0x0C08`）按窗口记录 owner pid，同一设备只有一个用户 owner；`udriver_task_cleanup` 在任务退出时自动释放 claim 与 IRQ 绑定，监管者重启的新驱动不会撞上旧注册；
- IRQ 交付：`device_irq_listen` 把物理 IRQ 绑定到 EventQ：内核先屏蔽该线（电平中断防风暴），再投递 `A20_EVENT_SIGNALED`；驱动处理完调用 `device_irq_ack` 重新武装（VFIO/UIO 电平协议）；
- 生命周期：`device_irq_unlisten` 与任务退出清理（`udriver_task_cleanup`）在 EXITED 事件发出之前释放 IRQ 注册，保证监管者重启的新驱动不会撞上旧注册；
- DMA 模型：用户驱动不允许提供任意物理地址；DMA 缓冲只能来自内核分配的 VMO（`vm_create_object` + pin），物理连续性由内核作为契约保证，virtqueue 描述符物理地址由内核翻译后交给驱动。`device_vmo_phys`（`0x0C04`）只对已物化页返回物理地址（peek 语义，未触页报 pa=0），驱动必须先物化再翻译；`device_alloc_dma`（`0x0C09`）提供预物化的连续 DMA heap（上限 64 页，帧清零）；
- 块设备代理（udisk）：内核块代理 + 16 槽共享环 + 门铃通道（`device_block_attach/complete`，`0x0C05/0x0C06`），零拷贝数据（`data_pa` 直写页缓存）；驱动死亡时在飞请求以 `-EIO` 失败并唤醒等待者，实例存活，重挂载恢复。

## 统一驱动框架与 drvmod

- DriverStore：`/boot/drivers`（early，不含用户服务）与 `/bin/lib/drivers`（runtime，含用户服务包）两个普通目录，由 `kernel/drivers/core/driver_manager.c` 扫描 `.a20drv` 描述段；
- 描述段：`.a20drv` 段（`A20_DRIVER_DESCRIPTOR_MAGIC "A20D"`，版本 2）声明 `placement`（内核模块 / 用户服务）、设备类型、稳定驱动名、匹配表与标志；`SUPERVISED` 标志的用户包生命周期归 svcmgr，管理器只记录；
- 统一 `driver_t`：`driver_core.c` 的模块模型：`match/probe/remove` + class 设备发布；`read_only_probe` 允许内核探针绑定 user-owned 设备（一个设备只有一个 owner，破坏性初始化归用户壳）；
- class 设备：char/block/net/input/display/audio/rtc 统一注册（major 240/8/0/13/29/116/254），命名 `char0`/`disk0`/`event0`/`rtc0` 等；`input_mux.c` 提供传输无关的 `/dev/event0` evdev 服务，RTC class 提供 `/dev/rtcN`，`/dev/rtc` 保留为聚合兼容节点；
- drvmod 装载：`kernel/drvmod/loader.c` 把内核态驱动模块（ET_REL）装入内核直接映射，解析重定位、生成 aarch64/riscv64 veneer 与 loongarch64 GOT，`DriverEntry()` 返回 0 后模块保持装载；声明 `A20_DRIVER_FLAG_UNLOADABLE` 的 SDK 模块可在 `driver_unregister`/设备解绑与页回收后卸载。导出表（MMIO/IRQ/DMA/park/wake/PCI/lwIP 桥及稳定 SDK v2）是模块唯一 API 面。

## vDSO

`kernel/vdso/riscv64/vdso.S` 提供 `__vdso_clock_gettime`/`__vdso_gettimeofday`/`__vdso_getcpu`（不支持时回退 `ecall`）：

- exec 时映射到固定 VA（代码 RX `0x3FFC0000`，数据 RO `0x3FFC2000`）+ auxv `AT_SYSINFO_EHDR`；VMA 为 `VM_PFNMAP|VM_DONTFORK`，fork 时经 `vdso_fork_map` 显式重映射；
- vvar 数据页与内核 timekeeping 读同一个 time CSR，realtime 锚点与 syscall 路径共用同一个 tick（位级一致），seqlock 保护；
- `scounteren.TM` 在每核 `timer_init` 打开；
- 内核嵌入 `.elf` 文件本身（`objcopy -O binary` 会剥掉 ELF 头导致 musl 解析器失效）；
- 目前仅 riscv64 有 vDSO；loongarch64 的 vDSO 移植（`rdtime.d` stable counter）为后续工作。

## IOMMU 硬件 DMA 隔离

`kernel/drivers/iommu/riscv_iommu.c` 实现 RISC-V IOMMU（QEMU `riscv-iommu-pci`）的 bring-up 与静态翻译探测：

- BAR/capability 解析（version 16，spec 1.0），分配 DDT(1LVL)/CQ/FQ 并编程使能（CQON/FQON/DDTP 完成）；
- devid 1（IOMMU 自身）保持 passthrough DC；devid 0 配置 SV39 翻译域（3 级页表），经 TR_REQ 验证已映射 IOVA 精确翻译、未映射 IOVA 被硬件拒绝（fault=1, cause=13）；
- fault 队列消费与 per-device 页表动态映射为后续工作；因此当前不是端到端用户驱动 DMA 隔离框架。`smoke-iommu-discovery` 断言初始化和 TR_REQ 探测状态。

## 对象统计与配额

- 计数器（`kernel/include/ipc/objstats.h`）：全局原子计数 `handles / channel_eps / eventqs / vmos / vmo_pages / irq_bindings / vfiles`（七项实时对象计数），覆盖安装/移除/销毁全部路径，只读暴露在 `/proc/a20/objects`；另有累计计数 `vmo_dirty_frames`（buddy 复用未清零帧的合法信号，永不下降，不属于泄漏基线）；
- 句柄配额：每任务 native 句柄硬上限 4096（`A20_HT_DEFAULT_QUOTA`），三个安装入口统一以 `NO_SPACE` 拒绝超额；服务清单的 `max_handles` 经 spawn v8 在子进程 runnable 前原子设置该配额；
- 聚合限制：`task_get_limits`/`task_set_limits` 读取并设置句柄配额、Native 地址空间/VMO 预算（`max_memory_bytes`）与每进程线程上限（`max_threads`，独立于 uid 级 `RLIMIT_NPROC`）；线程上限在线程组链接点检查，超额返回 `NO_SPACE`；
- 服务资源组：`task_spawn` v9 的 `vmo_page_quota`/`cpu_quota_us`/`cpu_period_us` 在子进程 runnable 前建立 standalone cgroup；VMO 物化页在 `cg_mem_charge_shared_anon` 中同时受 `rss`/`limit` 与 `vmo_pages`/`vmo_limit` 约束，CPU 运行时间在 tick 与上下文切换按纳秒计费，超限组在周期内 throttle、周期边界由 `cg_cpu_tick` 解除并重新入队；
- 崩溃/重启循环后七项实时计数器必须回归基线（泄漏审计）。

## 用户态文件系统协议（uxfs ↔ ufsd）

内核 `kernel/fs/uxfs/` 把挂载类型 `"uxfs"` 的 vnode/vfile 操作翻译为线协议消息，经 Channel 往返于用户态宿主 `user/svc/ufsd.c`（协议帧格式见 `kernel/include/fs/ufs_proto.h`）：

- 帧：请求头（magic/version/opcode/req_id/ino/arg0/arg1/name_len/payload_len）+ name + payload 连续布局；应答头带 status 与 out0..out2。线上 name/payload 不含 NUL，接收侧按长度终止化。
- 匹配：服务以 `req_id` 回显应答，陈旧/乱序帧丢弃；单挂载同一时刻只有一个在飞请求（代理侧互斥）。
- ino 语义由后端自持：fat 用 ino↔path 表，vnode 型后端（ext4/iso9660/ntfs）维护 ino→vnode* 映射；服务重启即映射清空，恢复契约要求重新挂载。
- 生命周期：注册（`fs_serve`）是异步完成的，调用方就是服务自身，同步握手会自我死锁；umount 经 `a20_channel_ep_peer_shutdown` 单向置对端 peer_closed 并唤醒，服务 recv 出错退出，不留僵尸。
- 监管集成：ufsd 在固定槽位端点上按 magic 解复用应答 `SVCMGR_REQ_ECHO` 探针；目标块设备缺失时卸载并以 exit 0 干净退出。

## Linux ABI 共享的机制

- 唤醒快路径：pipe/AF_UNIX/futex/channel 的 wake 统一汇入 `wait_queue_wake_*` → `proc_wake_q_flush` → `proc_try_wake_locked_common`，priority-preempt 分支对两个 ABI 自动生效；
- AF_UNIX 桥接：socketpair/connect/accept 数据面建立在内部 channel 上（SCM_RIGHTS 走 stream 合并且回退句柄传递）；
- channel fd 表面：`kernel/ipc/channel_fd.c` 把 `a20_channel_ep_t` 包装为 vfile，`read()/write()` 各自映射一条 channel 消息（SOCK_SEQPACKET 语义），对端关闭 `read()` 返回 0（EOF）；`sys_a20_channel_pair`（Linux nr 900）与 `sys_a20_registry_client`（nr 901）让 Linux 程序直接使用 Native 的 channel/注册表机制（`smoke-a20-channel`）；
- fd 化等待对象：`eventfd`/`signalfd`/`timerfd`（`kernel/ipc/`）与 SysV `semget/semctl/semtimedop/semop`、`shmget/shmctl/shmat/shmdt` 都是 ABI 无关的 vfile/对象后端，Linux syscall 只是其上的薄翻译（见 `kernel/abi/linux/sys_eventfd_timerfd.c` 等）；
- vfile 对象审计：fdtable 与 fd-backed handle 共享同一 `vfiles` 计数（`a20_eventq_on_vfile_destroy` 在 fd 拆除时清理以 fd 为 key 的 watch）。
