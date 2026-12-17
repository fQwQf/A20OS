# 混合内核演进方向

本文档分析 A20OS 混合内核设计与主流架构的技术对齐。当前形态见 [00-design.md](00-design.md)，机制细节见 [01-mechanisms.md](01-mechanisms.md)。

## 目标能力

混合内核的完整形态由五个结构性能力定义（与代码规模无关）：

1. RPC 成本逼近 L4 量级（直接切换 + 时间片捐赠）；
2. 服务对普通进程可发现、可绑定、崩溃后可重绑；
3. 资源隔离是硬约束（配额 + 泄漏审计 + 崩溃压力测试）；
4. 至少一个真实吞吐设备的驱动在用户态运行且系统可恢复；
5. 双架构（riscv64 + loongarch64）运行时验证。

各个关键机制的工程实现与技术约束详见下述章节。

## 设计方向

### 1. IPC 直接切换与时间片捐赠

同步 RPC 的往返成本主要由两次上下文切换的 runqueue 排队构成；历史 TCG 样本约为 80µs 量级（未在最近核对时重测）。L4 的结论：同步 IPC 应把调用者的剩余时间片直接捐给被调者，跳过两次调度排队。

设计要点：

- `channel_call` 的 send 阶段：若对端有阻塞的 RECV 等待者且优先级不低于当前任务，直接切换（当前任务转入"已回复等待"，CPU 交给被调者，不经过 runqueue 插入/选取）；被调者回复时对称切回；
- 捐赠时间计入被调者（EEVDF 记账正确）；SMP 下仅同核捐赠，跨核退化为 priority-preempt；
- 防死锁/防优先级反转：捐赠链深度上限、链上节点不可再发起阻塞调用、高优先级抢占时整体让出。

出站半程直接切换与同核时间片捐赠已实现；SMP 下同核目标仍可直接切换，跨核退化为 priority-preempt。回半程直接切换与跨核直接捐赠是后续工作。

### 2. 服务发现与重绑定

服务端点通过 spawn 固定槽位传递只能服务"监管者自用"；普通进程访问服务需要系统级发现机制。

设计要点：

- 服务注册表：well-known 端点（`start_info.service_registry` 下发给每个 native 任务），服务启动时按名 claim 端点，客户端按名查询（端点经 channel 句柄传递，零拷贝授权）；
- 重绑定协议：客户端缓存端点，调用返回 `CANCELED` 时自动重新查询；
- 健康探针：注册表/监管者周期 ping，超时判定僵死 → 强杀 → 重启。

注册表（syscall `0x0A03`）与按名解析、崩溃重绑已实现。监管健康探测走独立的 ping 通道对（`A20_SVC_PING_SLOT`），svcmgr 不读取 client_ep，ping/pong 与客户端 RPC 回复不再共享队列。阻塞 `channel_call` 现已使用每调用私有回复路径：每次调用携带独立的回复端点和待回复绑定，服务在同一端点上的回复自动路由回对应调用者，因此多客户端并发 RPC 不再共享回复队列而错配；私有路径复用同核时间片捐赠，等待 reply endpoint 时仍可直接切换到原请求端点上的服务等待者。非阻塞/`A20_MSG_LEGACY_REPLY` 调用以及手写 `channel_send`/`channel_recv` 协议仍使用共享端点语义，需由协议自身分辨消息。

### 3. 资源硬隔离

服务崩溃不能带走资源、也不能耗尽资源。

设计要点：

- 每服务句柄数上限、VMO 物化页上限、CPU 带宽份额（接入 cgroup，spawn 时按清单设置）；
- 泄漏审计：全局对象计数（`/proc/a20/objects`），崩溃/重启循环前后计数差必须为 0；
- DMA 授权模型：用户驱动不允许提供任意物理地址，DMA 缓冲只能来自内核分配的 VMO（pin + 内核翻译 virtqueue 描述符物理地址）。

七项实时对象计数审计 + 句柄硬配额（4096）已实现；按服务分级的句柄配额已由清单 `max_handles` 与 `task_spawn` v8 的 `handle_quota` 在子进程 runnable 前原子应用，清单 `max_memory_mb` 复用 v4 `RLIMIT_AS` 基线限制 Native 服务地址空间，`max_nproc` 复用 v4 `RLIMIT_NPROC` 限制其 uid 下任务/线程数。

VMO 物化页独立配额与 CPU 带宽份额由 `task_spawn` v9 的独立服务资源组实现（`kernel/abi/native/sys_core.c:spawn_apply_resource_group` → `kernel/fs/cgroupfs.c:cg_group_create`）：清单可声明 `max_vmo_pages`（物化 VMO 物理页）、`cpu_quota_us`/`cpu_period_us`（微秒，默认周期 100ms），内核在子进程 runnable 前创建仅由该服务任务/线程及其 VMO 计费引用的 standalone cgroup 并挂接。VMO 物化统一走 `cg_mem_charge_shared_anon`/`cg_mem_uncharge_shared_anon`（`kernel/mm/cg_mem.c`），在原有 `rss`/`limit` 之外检查并累计 `vmo_limit`/`vmo_pages`，在 VMO 创建、resize 与最终释放路径成对回收；CPU 运行时间在 tick 与上下文切换两个点按纳秒计费（`kernel/proc/sched.c`、`kernel/proc/cg_cpu.c`），超限组在周期内被 throttle、周期边界由 `cg_cpu_tick` 解除并重新入队，组内线程通过 `cg_inherit_task` 继承配额。无引用且 standalone 的组由 tick 回收。清单默认值见 `user/rootfs_overlay/etc/a20/services.conf`。

核实记录（2026-12-17，最新一次定向运行）：QEMU aarch64（`kernel.elf`，单核 TCG）的 `native-handle` 集成用例（`native_resource_group_quotas`）在 `vmo_page_quota=2` 子进程中验证第三个 VMO 页故障阻断、在 `cpu_quota_us=10000/cpu_period_us=100000` 子进程中验证忙等计数低于无配额对照组的 1/3（`quotas ok`）；同一轮 QEMU 还通过 `revoke ok`/`limits ok`/`quota ok`，`native-ipc` 通过 `private-reply multiclient PASS`/`NATIVE_IPC: PASS`，并测得 32B 请求融合调用 `194612 ns/rt`，对比 send+recv 往返 `212365 ns/rt`（`x100_ratio=91`，约 8.4% 往返时间下降；该数据为本次 QEMU TCG 单核样本，不代表真机数值）。svcmgr 以新清单键拉起 4 个服务并完成 `NATIVE_REGISTRY: echod echo=PASS`（rtcd 的既有环境 claim/time 限制未变）。宿主门禁 `make check` 聚合通过（`check-manifests: PASS`、`unit: PASS`、`HONESTY_POLICY: PASS`、`SVCMGR_MANIFEST_HOST: PASS`、`SECURITY_HOST_TESTS: PASS`），pager VMO host 夹具 4/4 通过，VMO resident/contiguous host 夹具 19/19 通过，`git diff --check` 通过。

### 4. 真实吞吐设备外迁

virtio-blk 是"主流水平"的试金石：一个真实吞吐设备驱动运行在用户态，且系统可恢复。

设计要点（复用已有机制）：

- MMIO 白名单授权 + virtqueue 描述符放在内核分配的共享 VMO（DMA 契约）+ IRQ→EventQ；
- 内核块代理（性能关键决策）：devfs 与页缓存留在内核，块请求经共享环转发给用户驱动。页缓存命中时零 IPC，未命中才进驱动；这与 Fuchsia 块层等主流设计一致；
- 崩溃恢复：驱动死亡时内核代理把在飞请求标记失败并唤醒等待者，svcmgr 重启驱动后重挂载。

virtio-blk 用户态驱动（udisk）已实现：页缓存/文件系统留在内核，块请求经一页共享环转发，virtio DMA 直写内核页缓存物理地址（数据字节不穿过环或 channel）；驱动死亡 → 在飞请求 `-EIO` → 原地重挂载已实现。历史 TCG 样本中冷读约 1 MiB/s、热读为百 MiB/s 级；这些数字为历史样本，引用前需重测。**注意**：主存储 virtio-blk 数据面仍保留内核态（`kernel/drivers/block/virtio_blk.c`，polling 完成模型），udisk 面向 scratch 盘，两者并存；详见“已做出的设计决策”。

### 5. 双架构与真实测量

loongarch64 仍需要 vDSO 移植（`rdtime.d`/stable counter）和 Native/hybrid smoke 的系统化运行矩阵；性能结论应来自明确标注提交和环境的有效样本。

RISC-V64/LoongArch64 整体发布流程曾完成（历史记录），但不覆盖所有 Native/hybrid smoke，也不外推为当前结果。当前多个 Native、mlibc、dual-placement smoke 仍硬编码 RISC-V64；loongarch64 vDSO 仍未实现。性能数据全部来自 QEMU TCG。

## 已做出的设计决策

- **主存储数据面不外迁，scratch 设备外迁**：TCG 数据显示块/网驱动的 I/O 路径是多次上下文切换 + 数据拷贝的长链路，在现有调度成本下外迁必然劣化。因此主存储 virtio-blk 数据面保持内核态（`kernel/drivers/block/virtio_blk.c`，polling 完成模型），仅 scratch 盘走用户态 udisk（`user/svc/ubd.c`），两者并存。该决策应在使用优先级捐赠/直接切换降低切换成本后重估。
- **页缓存留内核；文件系统实现双态放置**：udisk 形态是"页缓存留内核 + 块请求进用户驱动"，与主流存储栈一致。文件系统实现具备用户态放置（uxfs 代理 + ufsd 宿主，fat/ext4 读写、iso9660/ntfs 只读，见 [06-user-fs.md](06-user-fs.md)）；内核副本因引导期 `/bin` 挂载和 EXTERNAL_ROOT 发行版根依赖而保留并存。
- **同核捐赠（含 SMP）**：捐赠只在目标已完全 PARKED 且位于当前 CPU 时触发；跨 CPU 或未停驻时回退普通 park/wake 与 priority-preempt。跨核直接捐赠仍不在范围。
- **通用内核→用户 upcall 注册框架不纳入当前 Native ABI**：HMK 的 `RegisterLsyscallServer` 类机制服务于把 Linux syscall 路由到用户态 LibLinux/兼容服务；A20OS 的 Linux ABI 已由内核 `kernel/abi/linux/` 实现并直接复用内核 MM/VFS/网络能力，Native ABI 的跨进程协作则统一使用 Channel RPC（`kernel/ipc/a20_channel.c`，含 `channel_call` 私有回复路径）与 EventQ 通知。内核需要用户态按需协作的场景已有**专用类型化协议**而不是通用 upcall 注册表：分页 VMO 的缺页请求/供页经 `kernel/ipc/a20_pager.c` 与 `pager_supply.rs` 的 pager 通道完成（`A20_SYS_pager_create/vmo_attach/supply_pages`），用户态文件系统和驱动通过 Channel/event/FS 协议服务内核代理。再加一层通用 upcall 注册表会增加无消费者的 ABI、任务退出/崩溃时的回调生命周期与失败语义，并引入额外特权/攻击面；只有未来引入用户态 Linux 人格服务或可插拔内核扩展服务器时才重新评估。KEP（`kernel/ext/kep.c`、`ext_prog_*`）继续承担内核内可编程策略扩展点，不冒充用户态 upcall。核实：全仓检索 `RegisterLsyscallServer`/`lsyscall_server`/`upcall_register`/`sys_upcall` 无实现与调用点；内核→用户按需路径实际为 `kernel/ipc/a20_pager.c` + `pager_supply.rs`（`A20_SYS_pager_create/vmo_attach/supply_pages`），其回归由既有 pager 测试与 `native-ipc` QEMU 通过覆盖。
- **外来架构二进制走 execve 就地 re-exec，不走人格服务**：`execve` 的语义要求调用者变成目标进程，转发给常驻服务就必须写一层 syscall 代理人格（starnix 式，量级完全不同），且请求响应要穿过 `kernel/ipc/channel_fd.c:68-72` 丢弃消息携带句柄的缺口。改为在 `exec.c` 的 `ENOEXEC` 回退循环里把 `bprm` 改写成宿主 qemu-user 并重来，guest 对内核完全是一个原生进程。W^X 只对被内核标记的那一个 task 放行，不动全局策略。可翻译的架构集合由 `kernel/proc/xlator_guests.def` 一处注册、由 `check-xlator-guests` 门禁保证与交叉编译器表一致，而不是编译期写死的白名单——加一个外来架构要改两行、不改内核逻辑。控制面分三层且互不依赖：编译期 `CONFIG_XLATOR`（可整块裁掉，`CONFIG_XLATOR=0` 时该文件不参与构建、符号表里搜不到 `xlator_*`）、启动时 `a20.xlator=*`、运行期 `/proc/a20/xlator`。分界与代价见 [../kernel/exec-xlator/03-internals.md](../kernel/exec-xlator/03-internals.md)。

## 能力边界与不承诺项

- 网络协议栈保持内核态（lwIP，源码 `kernel/external/lwip`）；用户态 netd 外迁尝试已放弃（recv 数据面未通且进程未被拉起），TCP/IP 按主流设计留在内核；
- loongarch64：有整体平台运行的历史证据，但 Native/hybrid 专项运行覆盖明显少于 RISC-V64，当前结论需逐项复验；
- 性能数据全部来自 QEMU TCG 模拟器，真实硬件基准待测；
- IOMMU/DMA 安全：RISC-V 侧在 QEMU `riscv-iommu-pci` 上完成动态 per-device domain（claim/map/unmap/release）+ fault queue 消费（fail-closed 阻断 + `/proc/a20/iommu` 计数器）+ `drv_dma` 接线，edu/uedud 样板端到端验证授权内 DMA 成功、窗口外 fault 被硬件拒绝并消费（`smoke-iommu-udriver-isolation` 验证通过）。边界：fault 拉取式消费、单 domain 实例、virtio-mmio 设备未接入；其他架构仍依赖“内核分配 + pin + 物理地址上报”的信任模型。
