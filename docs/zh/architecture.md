# A20OS 架构设计与系统概览

A20OS 是一款高性能、高兼容性的**混合内核操作系统**，旨在兼顾宏内核的高吞吐性能与微内核的强隔离纪律。

系统采用“单一内核、双重用户空间 ABI”设计：
* **Linux ABI**：兼容主流 Linux 静态链接应用程序（基于 musl libc），提供开箱即用的生态兼容性；
* **Native ABI**：基于权能（Capability）、对象句柄（Handle）和显式内存对象（VMO/VMAR）构建，为追求高可靠与强安全隔离的新一代应用与系统服务提供原生接口。

当前系统已支持 `riscv64`、`loongarch64`、`aarch64`、`x86_64`、`arm32` 和 `riscv32` 等主流计算架构，并提供面向嵌入式微控制器的 `armv7m` 独立配置。

完整的 Native ABI 规范详见 [Native ABI 概览](native-abi/00-overview.md)。

---

## 整体架构分层

```mermaid
graph TD
    subgraph UserSpace["用户空间 (User Space)"]
        LinuxApps["Linux 生态程序<br>(git, vim, fastfetch, busybox)"]
        NativeApps["Native 原生服务与应用<br>(svcmgr, ufsd, 驱动服务)"]
    end

    subgraph ABILayer["双 ABI 兼容与抽象层"]
        LinuxABI["Linux ABI 转换层<br>(386 Syscalls, musl 兼容)"]
        NativeABI["Native ABI 权能层<br>(188 Syscalls, Handle/Capability)"]
    end

    subgraph KernelSpace["A20OS 混合内核空间 (Kernel Space)"]
        subgraph CoreSubsystems["核心特权子系统 (高吞吐直接调用)"]
            Scheduler["EEVDF / RT 混合调度器"]
            MM["虚拟内存管理 (VMO/VMAR/COW)"]
            VFS["统一 VFS 框架与页缓存"]
            NetStack["集成网络栈 (lwIP / BSD)"]
        end
        subgraph DriverSubsystems["双态驱动与设备管理"]
            DrvMgr["统一驱动管理器 (Driver Manager)"]
            KernelDrivers["内核态驱动 (.a20drv / 静态)"]
            UserDrvBroker["用户态驱动代理 (Channel RPC)"]
        end
    end

    subgraph HardwareLayer["底层硬件与平台"]
        CPU["多架构 CPU<br>(RISC-V, ARM, x86_64, LoongArch)"]
        Buses["总线与外设<br>(PCIe, VirtIO, USB, UART, MMIO)"]
    end

    LinuxApps --> LinuxABI
    NativeApps --> NativeABI
    LinuxABI --> CoreSubsystems
    NativeABI --> CoreSubsystems
    NativeABI --> UserDrvBroker
    DrvMgr --> KernelDrivers
    DrvMgr --> UserDrvBroker
    CoreSubsystems --> HardwareLayer
    KernelDrivers --> HardwareLayer
```

---

## A20OS 是什么

A20OS 是一个内核、两套用户接口：

* **Linux ABI**（`kernel/abi/linux/`）：386 个系统调用（`syscall_table.def` 登记），可直接运行 git、vim、fastfetch、busybox 等静态链接 musl 程序，无需重新编译。
* **Native ABI**（`kernel/abi/native/`）：188 个系统调用（`syscall_table.def` 登记），基于 handle、capability 和显式内存对象，是面向 A20OS 新程序的现代接口。

内核代码位于 `kernel/`；自有协议栈（含 lwIP 衍生实现）位于 `kernel/net/backends/`，第三方源码与可选子模块（如 `musl`、`mlibc`、`lwip-upstream`、`f-stack`）隔离在 `user/external/` 和 `kernel/external/`。

---

## 混合内核的设计思路

A20OS 在运行空间上更像宏内核：

* 调度、内存管理、网络栈、VFS 核心和关键设备路径运行在同一个特权地址空间内；驱动可静态链接、以 `.a20drv` 内核模块部署，也可通过 Native 用户态驱动服务接入；文件系统实现另有用户态放置（uxfs 代理 + ufsd 宿主：fat/ext4/iso9660/ntfs-ro），内核副本因引导期挂载与发行版根依赖而并存。
* 子系统之间通过普通函数调用协作，中断路径和热路径保持低开销。

同时，它在逻辑抽象上吸收微内核思想：

* Native ABI 资源通过带 rights 位的 handle 引用。
* Native ABI 进程间通信使用 Channel，并用 EventQ 等待已接入的对象事件。
* Native ABI 内存接口使用 VMO（物理后备对象）和 VMAR（虚拟映射），让共享与权限检查变得显式。

为什么这样组合？内核内部路径因为函数调用而保持快速，而 Native 用户可见对象仍受 capability 检查约束。这样兼顾了宏内核的性能和微内核的对象纪律。

混合内核的分层设计、驱动外迁演进路线与 RPC 机制详见 [混合内核架构设计](hybrid-kernel/00-design.md) 与 [核心机制规范](hybrid-kernel/01-mechanisms.md)。

### 微内核风格的 RPC 交互机制（`channel_call`）

在 Native 体系中，应用与外迁的用户态服务（如驱动、文件系统宿主）通过高效的 Channel RPC 协作：

```mermaid
sequenceDiagram
    autonumber
    participant App as 应用程序 (Client)
    participant Kernel as A20OS 内核 (Fast Trap)
    participant Server as 系统服务 (Driver/FS Server)

    App->>Kernel: channel_call(req_ep, msg, handles)
    Note over Kernel: 校验调用者 Rights，原子入队消息并唤醒 Server
    Kernel-->>App: 挂起 Client 线程 (进入等待响应状态)
    Kernel->>Server: 投递请求事件与数据
    Note over Server: 执行服务逻辑 (如文件读取、外设 I/O)
    Server->>Kernel: channel_send(resp_ep, reply_data)
    Kernel->>App: 唤醒 Client 线程并拷贝应答数据
    Note over App: 一次 trap 完成请求与应答收集
```

---

## 两套 ABI 的实际用法

| ABI | 系统调用数 | 路径 | 使用场景 |
|-----|-----------|------|---------|
| Linux ABI | 386 | `kernel/abi/linux/` | 运行现有 musl 程序，无需改动。 |
| Native ABI | 188 | `kernel/abi/native/` | 编写面向 A20OS 的新程序，使用 handle/capability 接口。 |

两层 ABI 的用户线格式分开维护，`kernel/abi/linux/` 和 `kernel/abi/native/` 尽量把调用翻译成共同的内核内部 API。

当前实现细节中，驱动管理器（`kernel/drivers/core/driver_manager.c`）直接复用 Native ABI 的类型和权能定义来安装初始服务启动句柄。

CMSIS-RTOS2 是独立的第三方 source-level ABI（不属于 Native ABI），**不是**第三种 syscall ABI：A20OS 用用户态人格库 `user/cmsis_rtos2/` 实现它，通过 POSIX 或 Native 后端复用上述机制；Native/MCU 后端把 CMSIS 线程映射为内核 `SCHED_FIFO` 任务，RT 优先级继承和 `osKernelLock` 由内核调度器实现。对象族与 syscall 子集由 `cmsis_rtos2.toml` 声明，`tools/cmsis_trim.py` 生成并校验，见 [A20OS 实时执行模型与系统架构](rtos/overview.md) 与 [CMSIS-RTOS2 第三方 ABI](rtos/cmsis-rtos2.md)。

### 分层原则（内部实现 ↔ ABI 薄包装）

内核内部实现的目标是**独立且自包含**：自持类型、常量和 API，供 ABI 层调用；ABI 层负责把用户态 syscall 线格式翻译成内部调用。除上文记录的 driver manager 债务外，依赖方向应保持单向：

```
用户态 ── syscall 线格式 ──> ABI 层（薄包装）── 内部 API ──> 内部实现
```

具体落地：

- 内部 IPC 子系统（对象模型、Channel、EventQ、句柄表、启动信息）的头文件位于 `kernel/include/ipc/`（`ipc.h`、`handle_table.h`、`start_info.h`），不包含任何 `abi/` 内容；`kernel/include/abi/native/*` 里曾属于内部的部分现在只是再导出（shim）。
- Linux ABI 的线格式常量（errno、fcntl、mman、poll、signal、stat、ioctl、input）定义在 `kernel/include/core/*.h`，`kernel/include/abi/linux/*.h` 再导出；内部代码只 include `core/`。
- 例外：syscall 分派（`kernel/syscall/syscall.c`）与 arch 胶水（`kernel/arch/*/abi/`、`syscall_hook.h`）本身是 ABI 边界的一部分，有权感知 ABI。

这一原则的收益：内部实现（尤其 IPC/MM/调度）保持 ABI 无关，任何 ABI（包括 Linux ABI）都能直接包装内部机制而受益，无需复制实现。

### 具体示例

打开文件：Linux ABI 用 `openat(dirfd, "foo.txt", O_RDONLY)` 返回整数 fd；Native ABI 用 `path_open(parent_dir_handle, "foo.txt", A20_OPEN_READ, ...)` 返回带 READ 权限的 `a20_handle_t`。

创建进程分两步或一步。Linux ABI 先 `fork()`，再 `execve("/bin/sh", argv, envp)`；Native ABI 一次 `task_spawn(&args)`，参数结构体中指定可执行文件、能力和初始 handle。

等待 I/O 时，Linux ABI 用 `epoll_create` + `epoll_ctl` + `epoll_wait`。Native ABI 的 `event_queue_create` + `event_watch` + `event_wait` 可统一等待已接入的 Channel、task、timer 和用户态驱动 IRQ 事件；file/socket/pipe readiness 与 signal 尚未接入。

内存映射方面，Linux ABI 用 `mmap(addr, len, prot, flags, fd, off)`。Native ABI 先用 `vm_create_object` 创建 VMO，再用 `vm_map` 把它挂到指定 VMAR，并附带 rights 集合。

Native ABI 的完整规范见 [docs/zh/native-abi/00-overview.md](native-abi/00-overview.md)。

---

## 构建目标与已验证平台

A20OS 当前六个 hosted 架构都进入内核和用户态构建矩阵；ARMv7-M 与 RV32 MCU 使用独立 MCU profile。平台层按“**自描述通用固件目标** vs **固定硬件单板（SoC/MCU boards）**”区分组织：标准 PC 与通用 UEFI 系统依赖固件交接（Multiboot/UEFI + ACPI MADT/MCFG/IORT 或 DTB）运行期发现硬件，必要时由可选 `machine_profile` 注入单机型拓扑或兜底表，而不是把整机 PC 硬塞进静态开发板模型：

* **通用固件与仿真目标**：
  * `riscv64`：QEMU `qemu-virt-riscv64`
  * `aarch64`：QEMU `qemu-virt-aarch64`、VirtualBox `virtualbox-aarch64` 与通用 UEFI/ACPI 目标 `aarch64-efi`（可选 `MACHINE_PROFILE=surface-laptop-7`）
  * `x86_64`：QEMU `qemu-virt-x86_64` 与通用 PC 目标 `x86_64-pc`（Multiboot/UEFI + ACPI，涵盖通用 PC/笔记本及瘦客户机实例）
  * `loongarch64`：QEMU `qemu-virt-loongarch64`
  * `arm32`：QEMU `qemu-virt-arm32`
  * `riscv32`：QEMU `qemu-virt-riscv32`
* **物理开发板与嵌入式 MCU**：
  * 已有单板验收基线：`visionfive2`（StarFive VisionFive 2）、`ls2k1000`（龙芯 LS2K1000）及 MCU `stm32f103`（Cortex-M3、NOMMU）/ `esp32-c3`
  * 另有若干具备**交叉构建或局部验证基线**的物理开发板与整机适配：`rock5b`（RK3588）、`quartz64-zero`（RK3566）、`raspberrypi4`、`pine-a64`、`rk3328`、`sun50i-h616`、`licheerv-nano`、`milk-v-duo`（NOMMU）、`ox64`、`ls2k0300` 等（构建通过与真机运行验收是不同层级；详情见 [平台文档索引](platforms/README.md) 与 [not-yet-ported.md](platforms/not-yet-ported.md)）。

PPC64LE 与 LoongArch32 是保留源码的历史移植，不属于当前构建矩阵；Makefile 会在解析阶段拒绝它们。构建支持与运行验证是不同层级。`Makefile` 的已验证 SMP 白名单只包含 `riscv64`、`aarch64`、`loongarch64`、`x86_64` 及其同名 `qemu-virt-*` 板；其他活跃组合的 `NR_CPUS>1` 会被拒绝，除非明确设置 `ALLOW_UNVERIFIED_SMP=1` 做 bring-up。

NOMMU 构建支持集合为 `riscv64`、`riscv32`、`aarch64`、`arm32` 与 `armv7m`（`NOMMU_SUPPORTED_ARCHES`，声明于 `components/trim.toml` 的能力矩阵，经生成的 `components/trim.mk` 进入构建；实例校验读同一份 TOML）。其中 hosted 运行矩阵 `smoke-arch-mmu-matrix` 只覆盖前四个 hosted 架构的 MMU/NOMMU 组合；ARMv7-M 由 STM32 目标单独覆盖。LoongArch64 与 x86_64 的 NOMMU 构建在入口被拒绝；PPC64LE/LoongArch32 则由退休架构 guard 在构建入口拒绝。

典型构建命令：

```bash
make ARCH=riscv64 BOARD=qemu-virt-riscv64 run
make ARCH=aarch64 BOARD=qemu-virt-aarch64 run
make ARCH=x86_64 BOARD=qemu-virt-x86_64 run
make ARCH=loongarch64 BOARD=qemu-virt-loongarch64 run
make ARCH=arm32 BOARD=qemu-virt-arm32 run
make ARCH=riscv32 BOARD=qemu-virt-riscv32 run
```

在 Linux 主机上，`make check-kernel-build` 和 `make check-user-build` 的默认集合是上述六个 hosted 架构；macOS 默认集合较小。`make check-kernel-build-all`、`make check-user-build-all` 或 `make check-build-matrix-all` 使用显式六架构集合。PPC64LE 的旧独立入口已撤下。

---

## 主要子系统

### 内存管理（`kernel/mm/`）

Native ABI 的内存对象接口围绕两个核心抽象：

* **VMO**（`kernel/mm/vmo.c`）：物理页容器，可 resize、共享、按页 fault。
* **VMAR**（`kernel/abi/native/vmar.c`）：进程地址空间中的连续区域，维护自身的映射与保护规则（`mm_mmap_vmo`/`mm_munmap`/`mm_mprotect` 的薄包装）。

`mm_struct` 用一把 per-process 自旋锁保护映射记录链表（`mm->mmap`，记录类型 `mm_seg_t`），页表元数据 `pt_meta_t` 由内核 slab 分配并配合缓存行对齐的每 CPU MCS 节点池管理并发；跨核 TLB 事务与离线页表审计分别由 `kernel/mm/tlb.c` 与 `kernel/mm/pt_audit.c` 承载。对于全缺席页表区间，`mprotect`/`munmap`/非收缩 `brk` 与未重叠 `MAP_FIXED` `mmap` 在 `mm->lock` 内旁路 `mm->tlb_lock`；`copy_to_user`/`copy_from_user` 以至多 8 页驻留批处理执行拷贝；ELF 装载器对初始用户栈按需分页，仅即时映射栈顶 4 KiB 页。Fork 使用写时复制（COW）：`mm_fork_clone_present_level()` 按叶页表紧致有效区间建立只读 COW 映射，写操作触发缺页后内核分配新页并复制内容。`mm_demote_huge_page()` 在 fork 或 OOM 需要回收已映射的 2 MiB 大页时，将其拆分为 4 KiB 页，同时持有 `mm->lock` 避免并发缺页竞态。

`MAP_SHARED` 一致性由 `kernel/fs/page_cache.c` 的页缓存统一处理，包含 dirty-page/writeback 生命周期，并在页面逐出路径中插入内存屏障；私有文件页缺页在缓存页驻留时通过 `page_cache_get_resident_window()` 在单次 `mm->lock` 持锁窗口内批量安装连续页。

回收不是全部同步的：`oom_kswapd_thread()`（`kernel/mm/oom.c`，main.c 在 init_kthread 旁启动）每秒检查一次水位，依次动用 spare slab 释放、干净页缓存丢弃和有界换出（无 OOM 击杀、无冷却），把回收从分配最坏路径挪到后台；passes/pages 计数经 `/proc/a20/oom` 的 `kswapd_*` 字段暴露。`kmalloc` 快路径采用 64 字节缓存行对齐的 `slab_cache_t`、O(1) 尺寸分级与 per-CPU 对象数组（`kernel/mm/slab.c`，本地关中断 pop/push，与物理页分配器的每 CPU order-0 批量补给和 `frame_put_many()` 批量归还同纪律），缓存锁只按 refill/drain 批量持有。

### 进程调度与 SMP（`kernel/proc/`）

调度器使用 per-CPU 运行队列。级 0 承载实时任务（`SCHED_FIFO`/`SCHED_RR`，优先级 1..99）；普通任务使用 **EEVDF（最早资格虚拟截止时间优先）**：每个任务按权重累加虚拟运行时间（`vruntime += dt * EEVDF_NICE0_LOAD / weight`），runqueue 的系统虚拟时间 `vtime` 以排队中的 EEVDF 权重和推进，不包含当前运行任务。picker 沿按 deadline 排序的 treap 下降（子树以 `min_vruntime` 增广），选择第一个 `vruntime <= vtime` 的任务；若没有 eligible 任务，则回退到缓存的最早 deadline 任务保证进展。该下降最坏为 O(log n)，即树高而非队列长度。nice/weight 控制 CPU 份额；affinity 同时受 online CPU 与 cgroup cpuset 限制，CPU quota 由 `kernel/proc/cg_cpu.c` 执行。

“任务状态”和“CPU 所有权”是两个不同维度。`PROC_READY` 任务可能仍在 runqueue，也可能已经被本地 CPU 选中：

```text
on_rq -> dispatching -> on_cpu -> unowned
```

本地 picker 只持有本 CPU 的 runqueue 锁，在无实时任务时跳过 RT 路径并原子完成 `on_rq -> dispatching`；释放队列锁后，调度器在单次 `next->park_lock` 临界区内复核并发布 context switch，将远程抢占提示读取与 reschedule IPI 推迟到锁外执行。调度策略与亲和性控制分离于 `kernel/proc/sched_ctl.c`，内核互斥锁 `mutex_lock()`（`kernel/core/sync.c`）在持有者运行于其他 CPU 时执行有界乐观自旋。本地队列为空时，picker 会非阻塞地尝试从其他 CPU 窃取 EEVDF 任务（远端有富余、尊重 affinity），使空闲核吸收突发负载，避免 8 核失衡。旧任务的 `on_cpu` 跨底层切换保持有效，直到新任务在自己的内核栈上完成 switch cleanup。迁移同时获取源、目标 runqueue 锁，固定按 CPU 编号升序。

远程入队通过 per-CPU 持久 `need_resched` 请求抢占。IPI 只通知目标 CPU，不在中断处理中途切换；请求在 trap/syscall/timer 返回、显式调度安全点，以及（`CONFIG_KERNEL_PREEMPT`，hosted 默认开）内核态硬件中断处理完毕的返回点消费——内核里跑长 syscall 的任务会在 tick/IPI 到来时被切走，恢复经由既有栈切换路径，无需新汇编（机制与不变量见 `docs/zh/kernel/process-scheduler.md` §4.1）。

所有对象等待使用 tokenized Park/Wake。waiter 先生成 `(task, wait_seq)`token，在对象锁内重查条件并 link，释放对象锁后才 commit；waker 在对象锁内只把 task 引用和 token 转移到 wake queue，释放对象锁后再进入 scheduler。因此提前到达的事件、旧 timeout 和重复 wake 都不能唤醒后续等待。

带 deadline 的 Park 注册到持有 task 引用的最小堆；cancel 与 expiry 只有一方负责摘除和释放。信号状态由独立 `signal_state.lock` 保护；`INTERRUPTIBLE`、`KILLABLE`、`UNINTERRUPTIBLE` 对普通信号、致命信号和退出使用不同的唤醒规则。`PROC_STOPPED` 是独立 job-control 状态，不借用 Park。

锁遵循严格的部分顺序，记录在 `kernel/include/core/lock.h`：

```text
cg_node.lock -> proc_lock -> runq_lock -> pfa.lock
proc_lock -> park_lock
proc_lock -> signal_state.lock
park_lock -> signal_state.lock
park_lock -> g_wait_timer_lock
park_lock -> runq_lock
proc_lock -> files_struct.lock -> vfile bucket locks (per-gfd, 128)
vfile bucket lock -> vfile alloc lock
vnode.write_lock (per-vnode, leaf)
proc_lock -> mm_struct.lock
proc_lock -> a20_handle_table.lock
driver registry/IRQ locks -> device-private locks
g_lwip_lock -> g_net_lock
evq bucket lock -> owner eq->lock
```

核心规则：持有自旋锁时禁止阻塞；持有 `runq_lock` 时禁止获取`proc_lock`；对象/设备锁内只 collect waiter，实际 wake 在释放对象锁后 flush；持有设备或 lwIP 锁时，除非被调用方明确声明非阻塞，否则禁止调用 VFS、内存分配或调度路径。

Linux ABI 的 Futex 实现在 `kernel/abi/linux/sys_futex.c`，支持 wait、wake、requeue 和私有/共享键。Futex waiter 同样保存 task 引用和 `wait_seq`，wait 入队前在 `mm->lock -> futex lock` 下做不缺页的用户值二次检查。Native 程序使用 `event_wait` 替代。

完整状态机、所有权表和验证入口见 [进程、调度与阻塞协议](kernel/process-scheduler.md)；公平/延迟选择策略、资格门控、空闲窃取和虚拟 slice 旋钮见 [EEVDF 调度器设计](kernel/eevdf-scheduler.md)。

### 文件系统与 VFS（`kernel/fs/`）

`kernel/fs/vfs.c` 是顶层分发器，定义 `vnode` 和 `vfile` 接口，将调用路由到具体文件系统。

关键文件：

* `kernel/fs/vfs/path_resolution.c`：路径解析、挂载根、`..` 穿越、符号链接深度限制。
* `kernel/fs/vfs/mount_ops.c`：挂载与卸载。
* `kernel/fs/vfs/dcache.c`：目录项缓存。
* `kernel/fs/vfs/stat_perm.c`：权限检查与 sticky-bit。

mount 表是命名空间内的**堆分配稳定指针数组**（`kernel/fs/vfs/mount.c`）：umount 只把表项指针摘下并挂入命名空间墓园，对象到命名空间销毁才释放——`vnode->mnt`、dcache 与 quota 的缓存指针在 umount 之后读到的仍是同一个冻结对象，而不是旧内联数组搬移后指错的邻居。

支持的后端及当前限制：

| 后端 | rename | link | symlink | 关键限制 |
|------|--------|------|---------|---------|
| FAT32 | 支持 | 不支持 | 不支持 | rename 改写 `..` 项；无目录/FSInfo 的落盘回写之外没有事务机制，断电原子性不保证 |
| ext4 | 支持 | 支持 | 快链 <= 60 B | 运行时 metadata 更新写入 JBD2 事务（ordered 语义，commit 后元数据才落本位）；只支持 checksum v3 + `INCOMPAT_64BIT`，v1/v2 fail closed；不支持 `async_commit`/`barrier` 特性位；64 位文件大小 + 部分截断回收 |
| NTFS | 支持 | 不支持 | 不支持 | 索引无 B-tree 分裂；不支持 `$ATTRIBUTE_LIST` |
| ISO9660 | 不支持 | 不支持 | 不支持 | 只读 CD-ROM；名字转小写；跨块目录记录 |
| ramfs | 支持 | 支持 | 支持 | 单目录 entry 上限 256；总 inode 上限 4096 |
| pipe | 不适用 | 不适用 | 不适用 | `PIPE_BUF` 原子写 |
| uxfs | 经服务后端 | 不支持 | 不支持 | 用户态文件系统代理：能力取决于 ufsd 后端（见 hybrid-kernel/06-user-fs.md）；umount 单向断链通知服务退出 |

以上为内核态实现。文件系统实现另有用户态放置：`kernel/fs/uxfs/` 代理 + `user/svc/ufsd.c` 宿主承载 fat/ext4/iso9660/ntfs(只读)，内核副本因引导期挂载与发行版根依赖并存（定位说明见 hybrid-kernel/02-mainstream-plan.md 的放置策略审计）。
| devfs | 不支持 | 不支持 | 不支持 | 合成只读命名空间；保留静态兼容节点，并为 char/block/audio class 动态发布设备节点 |
| procfs | 不支持 | 不支持 | 不支持 | 合成文件；open 时生成快照 |
| sysfs | 不支持 | 不支持 | 不支持 | 合成只读视图；暴露 loop、DRM，以及 `/sys/class/{char,block,net,input,display,audio}` 动态 class 设备 |

Linux ABI 兼容层实现了高复杂度的边界语义，包括 `openat2` 解析标志、`renameat2` 的 `RENAME_NOREPLACE`/`RENAME_EXCHANGE`、`statx` mask，以及 `faccessat2`/`fchmodat2` 的 flag 校验。

fd 与 VFS 热路径的并发结构：进程 fd 表（`kernel/fs/fdtable.c` 的 `files_struct_t`）直接存储 `vfile_t *` 指针；`kernel/fs/file.c` 按 8 个 64 字节缓存行对齐的每 CPU 分片（`g_vfile_shards[]`）维护活跃 `vfile` 注册表与本地空闲缓存（hosted 上限 32 项）；挂载命名空间 `mntns` 通过 `table_seq` 顺序锁（seqlock）与原子变更门控支持无锁挂载表查询；`dcache`（`kernel/fs/vfs/dcache.c`）采用 64 字节缓存行对齐的分桶自旋锁与按挂载点定向失效；RAM 时间戳元数据通过 `g_time_meta_seq` 顺序锁读取；`ramfs` 维护 O(1) inode 哈希与空闲链（`g_inode_free_head`）；全局 RAM `xattr` 表（`kernel/fs/xattr.c`）维护原子条目计数 `g_xattr_count`，表空时查询与清理直接无锁返回；缓冲写序列化在每 vnode 一把的 `vnode_t.write_lock` 上；查找失败的 errno 记录在 task 私有槽（`vfs_lookup_errno()`）。

四条主线架构（riscv64、aarch64、loongarch64、x86_64）的 Linux syscall 编号覆盖均达 Linux 水平：riscv64/aarch64 覆盖 asm-generic 全表；loongarch64 补齐私有 `file_getattr(468)`/`file_setattr(469)`；x86_64 的映射表（`kernel/arch/x86_64/include/syscall_nr_x86_64.h`）扩展至 463 槽，包含 `io_uring`/`landlock`/`pidfd`/`mseal` 等现代 syscall。编号覆盖不等于语义完整：兼容层按 `partial` 保守记录（见 `kernel/abi/linux/syscall_coverage.md`），仅在支持的 flag/对象范围内主张 Linux 语义。

### 网络栈（`kernel/net/`）

网络栈采用可插拔后端框架：64 位非嵌入式实例默认启用 FreeBSD / F-Stack 后端（`NET_STACK=bsd`，TCP 接收路径以预分配 32 KiB 块直接入队，协议错误码经 O(1) 查表映射为 Linux errno）；32 位、NOMMU 与嵌入式板卡默认以 `NO_SYS=1` 模式集成原版 lwIP 后端（`NET_STACK=lwip`，其 INET 发送路径组织于 `kernel/net/backends/lwip/socket_inet_send.c`，协议核心调用在 `g_lwip_lock` 或多 lane 锁保护下由内核主动推进）；公共 Rust socket 收发路径（`socket_recv.rs`、`socket_sendto.rs`、`socket_unix.rs`、`socket_inet_send.rs`）以未初始化栈缓冲承载临时 `WakeQ` 与地址副本。

IRQ 可用时的典型数据流：

```text
网卡中断 -> a20_lwip_poll() -> progress_run() -> socket bottom-half -> 唤醒等待任务
```

`kernel/core/progress.c` 统一承接设备和 socket 进展：IRQ 路径发出 pending 提示，timer 提供 lwIP timeout 和丢失 IRQ 的安全网，scheduler/idle bridge 仍保留有界 polling fallback。因而当前模型是事件驱动优先、必要时轮询，而不是纯 IRQ 或纯轮询。

virtio-net 驱动位于 `kernel/drivers/net/virtio_net.c`，每个实例持有 `net->lock`。锁顺序为 `g_lwip_lock -> net->lock`：非阻塞 send 在 `g_lwip_lock` 下调用，阻塞 send/recv 不在 `g_lwip_lock` 下调用。

网络配置结构由 bootargs 键 `a20.ip`、`a20.netmask`、`a20.gateway`、`a20.dns`、`a20.dhcp`、`a20.hostname` 填充，并通过 `/proc/net/config` 只读暴露；DHCP 会更新生效值。没有通用 lwIP 编译期地址回退，但 `qemu-virt-aarch64` 与 `virtualbox-aarch64` 的 board 代码目前会合成 QEMU/VBox NAT 静态 bootargs，多个 smoke 目标也显式传入相同地址。没有地址或路由的接口保持未配置，需要路由的调用返回 `-ENETUNREACH`。

### 驱动模型（`kernel/drivers/`）

驱动模型按发现、绑定、协议、资源、执行和部署组织：固件/总线发布 device；每次绑定拥有独立 endpoint/publication；传统七类（char/block/net/input/display/audio/rtc）自动提供 primary protocol，无 class 服务可发布独立协议。consumer 持引用并通过 active access 调用，不缓存可跨卸载的裸 ops，也不让旧引用跟随重绑。

CPU/平台提供 MMIO、IRQ、DMA/cache 能力，硬件地址来自资源描述并经受管映射访问，不把板级常量当作通用驱动接口。native VMO/buffer、mapping、请求与 fence 各自持有明确的所有权；协议 capability 描述功能，用户权限由 Native broker/ABI adapter 验证。

native queue 支持有界 admission、多 active、FIFO 依赖通知、排队取消及 IRQ complete/任务 retire。只有安全退休后才 signal 最终 fence。退出为可选 pre-consumer prepare → consumer/child → offline → 可失败 execution stop → quiesce → active-call drain → remove → devres；停止/失效失败保留资源供显式重试。简单同步和专用批量路径仍可直接使用相应协议。

内建与 `.a20drv` 模块使用同一 driver_t；generic 的设备包通过 Early/Runtime DriverStore 部署，embedded 按显式源码账本链接。不是把所有类目录通配进镜像，也不建立第二套模型。MCU 有独立裁剪与轻量 publication，不能推断具备完整 hosted 异步运行时。

精确生命周期、启动顺序和能力边界分别见[核心模型](drivers/guide/core-model.md)、[启动模型](dev/boot-model.md)与[部署配置](drivers/guide/deployment-profiles.md)。编写具体驱动从[入门路线](drivers/guide/getting-started.md)开始，扩展框架从[维护指南](drivers/guide/framework-development.md)开始；锁契约见[锁顺序](drivers/guide/lock-order.md)。

### IPC（`kernel/ipc/`）

Native IPC 提供两个互补原语：

* **Channel**（`kernel/ipc/a20_channel.c`）：双向消息通道。单条消息最多 64 KiB 数据 + 8 个 handle，采用两阶段写入和类型化通道约束。
* **EventQ**（`kernel/ipc/a20_event.c`）：Native ABI 事件等待机制，维护 watch list、ring buffer 和按对象哈希的 256 桶反向索引（每桶独立自旋锁，锁序为桶锁 → 队列锁；任何路径都不同时持有两把桶锁）。当前实际生产事件的是 Channel、task 退出、Native timer 和用户态驱动 IRQ；file、socket 与 signalfd 尚未生产 EventQ 事件。

Channel 传递 handle 时，接收方权限为 `receiver_rights = sender_rights ∩ transfer_rights`。handle 采用共享语义而非移动语义：发送方在 `send` 后仍保留原 handle。

---

## 设计速查

哪些代码运行在内核空间？网络栈（lwIP/TCP 数据面）、VFS 核心与页缓存、内存管理、调度器和关键设备路径在同一个特权地址空间内运行；文件系统实现具备内核/用户态双态放置（用户态经 uxfs+ufsd，见 hybrid-kernel/06-user-fs.md）；驱动支持 `.a20drv` 内核模块和 Native 用户态服务两种部署形态。Native 用户空间能看到什么隔离？Native ABI 对象通过带 rights 的 handle 访问，内核在每次操作时校验 handle 及其权限；其显式内存对象通过 VMO/VMAR 共享或映射。Linux ABI 使用 fd、进程和 POSIX 兼容接口，不应描述为全部由 handle 暴露。

什么时候用 Linux ABI？需要直接运行现有 musl 程序（git、vim、fastfetch、busybox）而不重新编译时。什么时候用 Native ABI？编写面向 A20OS 的新程序，需要更小、基于 capability 的接口时。

两套 ABI 各有多少系统调用？Linux ABI 386 个，Native ABI 188 个（均为 `syscall_table.def` 当前登记数）。

支持哪些构建目标？六个 hosted 架构：RISC-V64、LoongArch64、AArch64、x86_64、ARM32、RISC-V32；另有 ARMv7-M 与 RV32 MCU profile。LoongArch32/PPC64LE 是不参与当前构建的历史移植。通用固件目标包括 `x86_64-pc` 与 `aarch64-efi`（配合可选 `machine_profile`，如 `surface-laptop-7`），物理单板源码包括 VisionFive 2、LS2K1000、ROCK 5B 等。构建支持不自动等于 SMP 或完整运行验证。

SMP 并发如何保证安全？通过文档化的锁顺序、per-CPU 运行队列、显式 `on_rq/dispatching/on_cpu` 所有权、带序号 Park/Wake、异步 task 引用和持久抢占请求。验证见 [testing-gates.md](testing-gates.md)（主仓 `make check` 及可选 `tests/` 下的 `make check-pt-mcs-preempt-window`、`make check-proc-wait-window`、`make check-integration-host` 等）。

Native ABI 内存共享怎么工作？先用 `vm_create_object` 创建 VMO，再用 `vm_map` 把它映射到一个或多个 VMAR。最终生效的保护位是请求保护、handle rights 和 VMAR 标志三者的交集。Native IPC 如何处理通知？进程间通知通过 Channel 消息，已接入事件通过 EventQ 等待，子进程终止通过 `task_wait`。Linux POSIX 信号由 `kernel/proc/signal.c` 及 Linux signal syscall 路径直接管理，不建立在 EventQ 上。

网络如何配置？通过 `a20.*` bootargs 或 DHCP 填充运行时配置；部分 QEMU/VirtualBox board 当前会提供 NAT 静态 bootargs。`/proc/net/config` 是只读状态面，不是通用写配置接口。

如何为特定板子构建运行？`make ARCH=<arch> BOARD=<board> run`。用 `make check-build-matrix-all` 显式构建六个 hosted 架构的内核和用户态；`make all` 只构建 RISC-V64/LoongArch64 发布产物。

Native ABI 完整规范在哪里？见 [docs/zh/native-abi/00-overview.md](native-abi/00-overview.md)。

---

## 接下来看什么

* Native ABI 完整规范：[docs/zh/native-abi/00-overview.md](native-abi/00-overview.md)
* 进程、调度与阻塞协议：[docs/zh/kernel/process-scheduler.md](kernel/process-scheduler.md)
* 驱动锁顺序：[drivers/guide/lock-order.md](drivers/guide/lock-order.md)
* 构建与运行：[README.md](../../README.md)
* 测试门禁与质量验收：[testing-gates.md](testing-gates.md)
* 安全架构与用户认证模型：[security/README.md](security/README.md)
* 源码布局：
  * `kernel/abi/`：两套 ABI
  * `kernel/arch/` 和 `kernel/arch/<arch>/boards/`：HAL 与板级初始化
  * `kernel/mm/`：VMO/VMAR、页缓存、COW、OOM
  * `kernel/proc/`：任务、调度器、信号、Futex、nsproxy、cgroup
  * `kernel/security/` 与 `kernel/include/security/`：DAC 代数、不可变凭证快照、capability/userns、Landlock、seccomp、keyring、MLS/Biba 与审计环
  * `kernel/fs/`：VFS、FAT32、ext4、NTFS、ISO9660、ramfs、伪文件系统
  * `kernel/net/`：Socket 层、lwIP 集成、DHCP、per-netns 控制面
  * `kernel/drivers/`：驱动核心（`core/`）、DMA/VMO（`dma/`）、用户态驱动框（`udriver/`）、固件加载（`firmware/`）、IOMMU（`iommu/`）、整机 profile（`platform/`）、内建自检（`tests/`，受 `KERNEL_SELFTESTS ?= 0` 门控）、总线、聚合服务与共享/embedded 设备驱动源码
  * `kernel/drvmod/`：`drvmod` 装载框架与 `modules/`（generic `.a20drv` 包装）、`probes/`（探测/测试模块，受 `DRIVER_PROBES ?= $(KERNEL_SELFTESTS)` 门控）
  * `kernel/ipc/`：Channel、EventQ
  * `kernel/core/`：锁、时间、panic、progress bottom-half
  * `user/lib/a20auth/` 与 `user/svc/`：认证库、`a20-authd`、session broker 与 Rust `svcmgr`
