# A20OS 混合内核：设计参考

本文档概述 A20OS 混合内核架构设计。核心机制见 [01-mechanisms.md](01-mechanisms.md)，演进方向见 [02-mainstream-plan.md](02-mainstream-plan.md)。

## 设计定位

A20OS 同时提供两套用户接口：`abi/linux`（`kernel/abi/linux/syscall_table.def` 登记 384 个 syscall，运行 musl 程序，是当前主用户态运行时）与 `abi/native`（`kernel/abi/native/syscall_table.def` 登记 175 个 syscall，面向能力、句柄与事件的新接口）。混合内核是这两套接口共享的执行底座：**把性能关键路径留在内核态**，可崩溃、可重启的用户态服务作为系统组成部分。

划分依据是一条判定规则：

> 经验启发：高频或延迟敏感路径优先留在内核；崩溃频繁、协议解析类工作优先迁到用户态服务。历史文档使用过“10k 次/秒、10µs”阈值，但当前没有通用实测证明它适用于所有设备，不能把它当作硬边界。

按此规则，调度器、MM/缺页、VFS 核心、dentry/inode/页缓存、TCP 数据面保留在内核；服务监管、设备驱动（低速）、注册/命名等作为用户态服务运行。

## 架构形态

```mermaid
graph TD
    subgraph UserSpace["用户态服务层 (可崩溃、可重启、强隔离)"]
        svcmgr["服务监管中心 (svcmgr)<br/>• 清单拉起 / 健康心跳探针<br/>• 指数退避自愈重启<br/>• 服务注册表按名重绑"]
        ufsd["文件系统宿主 (ufsd)<br/>• FAT32 / ext4 / ISO9660 / NTFS<br/>• 经 uxfs 代理转发 VFS 操作"]
        udrivers["用户态驱动服务<br/>• ubd (块设备) / uinputd (输入)<br/>• rtcd (时钟) / 串口与网络服务"]
        Apps["用户应用程序<br/>• Linux ABI (Alpine / BusyBox)<br/>• Native ABI 原生程序"]
    end

    subgraph HybridCore["混合内核层 (性能关键路径，零特权级切换损耗)"]
        CoreSubsystems["核心调度与内存<br/>• EEVDF 调度器 (支持时间片捐赠)<br/>• VMO / VMAR 单级虚拟内存与 COW 缺页<br/>• 全局对象句柄表与时态权限检查"]
        VFS["VFS 统一命名空间与页缓存<br/>• dentry / inode 缓存<br/>• uxfs 内核代理转发层<br/>• 块设备 I/O 调度"]
        IPC["零拷贝 IPC 与事件引擎<br/>• 双向 Channel (融合 channel_call RPC)<br/>• EventQ 多路事件等待队列<br/>• SPSC 共享内存环 (shmring)"]
        KernelDrivers["内核态驱动与硬件抽象<br/>• 平台 HAL / 中断控制器 (GIC/PLIC/APIC)<br/>• 物理网卡与 lwIP / BSD 网络协议栈<br/>• IOMMU 硬件安全隔离与 DMA 映射"]
    end

    subgraph CompatLayer["双 ABI 兼容与加速层"]
        LinuxABI["Linux ABI (384 Syscalls)<br/>兼容标准 musl / glibc 二进制"]
        NativeABI["Native ABI (175 Syscalls)<br/>面向能力、句柄与事件驱动"]
        vDSO["vDSO 零陷入加速页<br/>时钟读取与确定性系统参数"]
    end

    Apps --> LinuxABI & NativeABI
    Apps -.-> vDSO
    LinuxABI --> VFS & CoreSubsystems
    NativeABI --> IPC & CoreSubsystems
    svcmgr <-->|Channel IPC| IPC
    ufsd <-->|Channel IPC| VFS
    udrivers <-->|MMIO 授权 / IRQ EventQ| IPC & KernelDrivers
```

- 用户态服务层：以 Native ABI 编写的服务进程，通过 Channel/EventQ 与内核及其他服务通信。服务崩溃由 svcmgr 检测并重启，资源由内核按对象模型回收。
- 混合内核层：`kernel/ipc`、`kernel/mm`、`kernel/proc` 与 `kernel/include/core` 按自包含内部层组织，ABI 层原则上只把用户 syscall 线格式翻译成内部 API。`kernel/drivers/core/driver_manager.c` 已直接使用内部 `ipc/ipc.h` 与 handle table 安装服务启动句柄，不再通过 Native ABI 重导出头获取内核类型。
- 兼容层：Linux ABI 与 vDSO，让未修改的 musl 程序直接受益于内核机制（唤醒快路径、时间读取等）。

## 核心机制总览

| 机制 | 位置 | 语义 |
|------|------|------|
| `channel_call` 融合 RPC | `syscall 0x0508` | 一次陷入完成请求发送 + 回复等待 |
| 时间片捐赠 | `proc_park_commit_donate` | 同步 IPC 把剩余时间片直接交给同 CPU 的被调者（含 SMP 同核；跨核回退） |
| 服务监管 svcmgr | `user/svc/svcmgr.rs` | 清单拉起、健康探针、崩溃检测、指数退避重启、注册表 serve |
| 服务注册表 | `syscall 0x0A03` | 按名解析服务端点，崩溃后自动重绑 |
| 共享内存 SPSC 环 | `user/liba20rt/a20_shmring.h` | 跨进程数据面，非满非空路径零 syscall |
| 用户态驱动框架 | `syscall 0x0C00–0x0C09` | MMIO 白名单授权 + IRQ→EventQ + DMA 缓冲契约 + 所有权 claim/release |
| 内核块代理（udisk） | `syscall 0x0C05/0x0C06` | 页缓存留内核，块请求经共享环转发给用户驱动 |
| 统一驱动框架 | `kernel/drivers/core/driver_core.c` | `driver_t` 模块模型、class 设备、DriverStore 扫描 |
| drvmod 模块加载 | `kernel/drvmod/loader.c` | ELF ET_REL 装载 + `.a20drv` 描述段 + DriverEntry |
| 双态部署环境层 | `kernel/include/drivers/dual/drv_env.h` | 提供 `KERNEL/USER/DRVMOD` 三后端；当前样板实际使用 USER 与 DRVMOD，尚非完整同源双态驱动 |
| IOMMU bring-up | `kernel/drivers/iommu/riscv_iommu.c` | RISC-V IOMMU DDT/CQ/FQ、动态原生/用户 per-device domain、map/unmap 与 fault 消费；已有 QEMU EDU DMA/隔离验证，AMD-Vi 翻译后端仍未实现 |
| 对象统计与配额 | `/proc/a20/objects`、`task_spawn` v8/v9 | 七项实时对象计数 + 累计计数审计 + 句柄硬配额 + 服务资源组（VMO 物化页与 CPU 带宽配额） |
| vDSO | `kernel/vdso/riscv64/vdso.S` | `clock_gettime` 等零陷入读取 |
| 用户态文件系统层 | `kernel/fs/uxfs/` + `user/svc/ufsd.c` | uxfs 代理把 vnode ops 经 Channel 转发给 ufsd 多人格宿主（fat/ext4/iso9660/ntfs-ro）；块 IO 经受控 fs_block_io 进入内核块层 |

各机制的详细语义见 [01-mechanisms.md](01-mechanisms.md)。

## 设计原则

### 内核内部实现自包含，ABI 薄包装是目标边界

目标架构要求 IPC、MM、进程和驱动内部实现自持类型、常量与 API，`abi/linux` 与 `abi/native` 只负责 syscall 线格式翻译。期望依赖方向单向：

```
用户态 ── syscall 线格式 ──> ABI 层（薄包装）── 内部 API ──> 内部实现
```

设备管理器目前直接消费内部 IPC 类型、rights 与 handle table；Native 类型头只是相同内核定义的重导出，原先记录的该处反向包含已消除。这不代表所有子系统都经过零 ABI 依赖审计；新增驱动机制仍应自持对象/类型，Linux DRM 等线格式在 adapter 中转换，不把专用 ABI 或 VirtIO 协议扩展为所有原生驱动的依赖。

### 资源是类型化对象，生命周期显式

所有用户可见资源（文件、通道端点、事件队列、VMO、设备等）由 handle 引用，类型化对象带引用计数与销毁回调。服务崩溃后，内核按对象模型回收其全部资源（句柄表销毁 → 对象引用释放 → 类型化回收），七项实时对象计数器回归基线。

### 性能与隔离的边界可论证

- **留内核**：调度、MM、VFS、页缓存、TCP 数据面；高频、延迟敏感、崩溃后果严重。
- **迁用户态**：服务监管、设备驱动（低速）、协议/注册类；崩溃频繁、可重启、性能非关键。
- **主存储数据面不外迁**：历史 TCG 样本显示块/网驱动的 I/O 路径由多次上下文切换 + 数据拷贝构成，在当时调度成本下外迁明显劣化，故主存储 virtio-blk 数据面保留内核态；scratch 设备（udisk）仍可外迁演示（详见 [02-mainstream-plan.md](02-mainstream-plan.md) 的决策记录）。该数据为历史 TCG 样本，未在最近核对时重测。

## 已建成的子系统

### 对象与能力（Native ABI 底座）

统一句柄表 + 14 位 rights + 时态约束 + BLP 安全标签；类型化对象生命周期；Channel 句柄传递（`ρ_recv = ρ_send ∩ ρ_transfer`）；按撤销组批量失效能力副本（`handle_control` `MAKE_REVOCABLE`/`REVOKE`，dup/spawn/channel 传播同一组 id，撤销后所有副本查找返回 `ACCESS`）；EventQ 统一等待（任务退出、设备信号等事件源）。

### IPC 快路径

`channel_call` 一次陷入完成"发送请求 + 等待回复"，单次句柄查找与参数校验；阻塞调用默认使用每调用私有回复端点，避免共享服务端点上的多客户端回复错配；服务端唤醒走 priority-preempt 快路径，两个 ABI 共享。时间片捐赠在此基础上把同步 IPC 的两次调度排队减少为一次直接切换（同 CPU，含 SMP 同核；跨核回退 priority-preempt）。

### 服务化与稳定性

svcmgr 以声明式清单拉起服务（stdio 继承 + 固定槽位端点传递），用 EventQ 监控服务退出，按指数退避重启；注册表提供按名解析与崩溃重绑；健康探针（ping + 超时强杀）保证服务真实可用。资源隔离由对象配额 + 泄漏审计保障。

> 命名注意：仓库存在 `user/svc/svcmgr.rs`（带全局注册表与清单的系统监管者）与 `user/svc/svcman.c`（早期的最小自愈演示，只拉起 echod）。本文档与 [01-mechanisms.md](01-mechanisms.md) 中的"服务监管者"指 `svcmgr`；`svcman` 仅由 `smoke-native-svc` 用作最小回归。

### 共享内存数据面

SPSC 字节环（全相对偏移，跨进程不同虚拟地址可用；acquire/release 游标；futex 门铃以物理页为 key）。非满非空路径零 syscall，是用户态服务的大块数据传输通道。

### 用户态驱动框架

内核把白名单内的设备物理窗口以 PFNMAP 映射进驱动进程，把物理 IRQ 绑定为 EventQ 事件源（电平协议：屏蔽 → 投递 → ack 重新武装），DMA 缓冲只能来自内核分配的 VMO。低速设备（如 goldfish RTC）整体迁入用户态服务，崩溃后由 svcmgr 重启并恢复设备。设备所有权由 `device_claim/release` 仲裁，任务退出时自动清理（`udriver_task_cleanup`）。

### 统一驱动框架与双态部署

`kernel/drivers/core` 提供统一的 `driver_t` 模块模型：DriverStore（`/boot/drivers` 与 `/bin/lib/drivers`）扫描 `.a20drv` 描述段，`drvmod` 把内核态驱动模块装载为 ET_REL，char/block/net/input/display/audio/rtc class 设备统一注册。devfs 的 class 节点由注册表动态投影（`cardN`/`renderD`、`fbN`、`eventN`、`diskN`、`audioN`、`rtcN` 等），`/dev/rtc` 等聚合别名仅作兼容；net class 没有通用 devfs 节点，`/dev/net/tun` 是内核服务节点。`drv_env.h` 提供三种环境后端；当前 virtio-input 的内核只读 probe 与用户驱动共享协议头，但完整内核驱动使用另一套实现，goldfish RTC 的 alarm/写入仍归用户态 `rtcd`，内核 RTC class 只发布只读采样。因此“完整同一驱动源码双态部署”仍是阶段目标，见 [04-dual-placement.md](04-dual-placement.md)。

### IOMMU 硬件 DMA 隔离

`kernel/drivers/iommu/riscv_iommu.c` 完成 RISC-V IOMMU bring-up：DDT(1LVL)/CQ/FQ 编程与使能，devid 0 配置静态 SV39 翻译域并经 TR_REQ 验证已映射/未映射 IOVA，devid 1 保持 passthrough。该静态 probe 是早期 bring-up；后续已实现用户驱动 per-device domain 的动态 claim/map/unmap/release 与 fault 队列消费，PCI EDU 的授权内 DMA、越界 fault 阻断及重新 claim 已有 QEMU 门禁。当前适用范围和剩余限制见 [驱动运行时](../drivers/guide/native-runtime.md) 与 混合内核现状。

### Linux ABI 透明获益

vDSO（`clock_gettime`/`gettimeofday`/`getcpu`，与内核 timekeeping 位级一致）；唤醒快路径（pipe/AF_UNIX/futex/channel 的 wake 统一走 priority-preempt）对两个 ABI 自动生效。

### Linux ABI 对 Native 机制的直接消费

- `channel_fd`（`kernel/ipc/channel_fd.c`）：把 channel 端点包装成 fd（`read/write/poll/close`），Linux 程序经 `SYS_a20_channel_pair`（编号 900）与服务注册表 `SYS_a20_registry_client`（编号 901）使用同一 channel 机制；
- `eventfd`/`signalfd`/`timerfd`/`sysv_sem`/`sysv_shm`（`kernel/ipc/`）：ABI 无关的 vfile 后端，Linux 的 `eventfd2/signalfd4/timerfd_*/sem*/shm*` 建立在其上；
- 因此两套 ABI 共享同一套对象/等待/IPC 底座，Linux 侧只是线格式翻译。

### 用户态文件系统服务（uxfs + ufsd）

文件系统实现同样可以迁出内核：内核侧 `uxfs`（`kernel/fs/uxfs/`，fstype `"uxfs"`）把 vnode 操作翻译为 ufs 协议消息经 Channel 转发，用户态宿主 `ufsd` 按参数承载多个后端：fat（fat32lite 同源编译）、ext4/iso9660/ntfs（内核 diskfs 源码经 fscompat 环境原样编译；iso/ntfs 只读）。块 IO 经受控的 `fs_serve`/`fs_block_io` syscall 进入内核块层；只有注册挂载的服务任务可以访问其声明的块设备（含容量查询）。ufsd 由 svcmgr 清单托管（argv 传参、echo 健康探针、缺盘干净退出）；服务崩溃后在飞请求以 `-EIO` 收场，SIGKILL→umount→重启→数据持久的恢复契约由 `smoke-native-fs-all` 的 UXFS_RESTART 段实测。设计与边界见 [06-user-fs.md](06-user-fs.md)。
