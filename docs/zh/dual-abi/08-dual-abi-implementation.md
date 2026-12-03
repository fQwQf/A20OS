# 双 ABI 对象与等待机制实施指引

本指引面向内核实现者、审查者及测试人员。以仓库根目录执行文中命令。阶段 0 建立基线，阶段 1–5 交付 ABI 解耦，阶段 6 按负载优化容量和并发。[架构提案](07-dual-abi-objects-and-wait.md)

## 一、建立基线并固定判据

开始前记录提交号、工作树差异、测试子模块版本、工具链、板型、ABI、CPU 数、内存和实例参数。分别选取一个 Native MCU、一个带 Linux shell 的嵌入式板卡、一个桌面和一个服务器实例。先确认实例实际启用哪些调用。仅有启动横幅的板型只能证明启动路径。[MCU 示例](../../../instances/qemu-riscv32-mcu.toml) · [嵌入式 Linux 示例](../../../instances/quartz64-zero-shell.toml) · [桌面示例](../../../instances/surface-laptop-7-desktop.toml) · [服务器示例](../../../instances/server-riscv64.toml)

建立三个基线清单。第一份列出每个 Native 文件、目录和网络入口调用的 FD 安装、查询、关闭函数，区分内部临时 FD 与协议明确要求的桥接。第二份跟踪文件表、能力表、eventpoll 和 Native eventq 的所有者、订阅键、取消键、引用类型、预算及错误返回。第三份列出按 `MAX_FILES` 遍历或分配空间的调用者，包含 procfs、检查点、fork、exec、退出与诊断路径。C/Rust 交界处同时核对结构布局和长度单位。

~~~bash
git rev-parse HEAD
git submodule status tests
rg -n 'fdtable_|vfs_open(at2)?\(|gfd|dirfd' kernel/abi/native
rg -n 'max_handles|limits\.nofile|RLIMIT_NOFILE' kernel/abi kernel/proc
rg -n 'MAX_FILES|EPOLL_MAX_FDS|files->capacity' kernel/fs kernel/proc kernel/abi
~~~

### 1.1 基线记录（2026-12-03）

环境与原始输入已落盘到[阶段 0 证据](evidence/2026-12-03-stage0/README.md)：

| 产物 | 内容 |
|---|---|
| [environment.txt](evidence/2026-12-03-stage0/environment.txt) | commit `e825b32d`、dirty 文件数、`tests` 子模块、GCC/Rust/QEMU、宿主 CPU、MCU/桌面/服务器构建参数 |
| [清单 1](evidence/2026-12-03-stage0/inventory-native-open.md) | Native 文件/目录/网络入口的 FD 安装、查询、关闭；普通入口为零临时 FD，保留 ELF loader/checkpoint/早期 startup 三个内部桥接 |
| [清单 2](evidence/2026-12-03-stage0/inventory-objects.md) | fdtable、能力表、eventpoll、eventq 的所有者、名字键、订阅/取消键、引用类型、预算、错误和锁顺序 |
| [清单 3](evidence/2026-12-03-stage0/inventory-max-files.md) | 按 `MAX_FILES`/`files->capacity` 遍历或分配的 procfs、checkpoint、fork、exec、exit、诊断和测试路径 |
| [差分记录](evidence/2026-12-03-stage0/diff-record.md) | Linux 参考探针、A20OS 客体标记、逐项结果与差异决定 |

第一份清单确认普通 Native 打开/创建/解析/socket/socketpair/accept/SCM_RIGHTS/metadata 不再安装临时 FD；剩余 FD 使用仅为 `sys_core.c` 的 ELF 镜像加载和 `sys_native_ckpt.c` 的镜像路径桥接。`startup.c` 的早期 console/root 打开现在只用于取得 vfile 引用，安装 handle 后调用 `fdtable_close_all_fds()` 清空整个 Linux fd 表，Native 进程启动后不保留 fd 表项（表本身保留为空）。第二份清单记录 Linux fd 表按 `(fd,vfile identity)`、Native 表按 handle 槽、eventpoll 按 `(fd,identity)`、eventq 按 `(object,type)` 更新并以最后 `target_handle` 取消；预算分别为 `limits.nofile`/`MAX_FILES`、`max_handles`、`EPOLL_MAX_FDS=1024`、`A20_EVQ_DEFAULT_CAP=256`。第三份清单确认 procfs 使用 `fdtable_next_open` 按序枚举，checkpoint 上限 `CKPT_MAX_FD=64`，fork/CLONE_FILES/exec/exit 围绕同一 `files_struct` 所有权协议。

差分夹具位于 [stage0_linux_probe.py](../../../tests/tools/host-tests/stage0_linux_probe.py) 和 [stage0_diff.py](../../../tests/tools/host-tests/stage0_diff.py)。Linux 参考覆盖 `O_EXCL`、`O_TRUNC`、相对目录、`O_PATH`、dup 偏移、poll 超零、epoll LT/ET/ONESHOT/dup 别名、`RLIMIT_NOFILE=0` 创建副作用；A20OS 侧复用 `smoke-native-ipc`、`smoke-poll-edge`、`smoke-native-handle`、`smoke-native-futex` 的既有标记。首轮 20 项全部匹配；已记录差异及采用决定：Native `path_open` 继续使用 `A20_ERR_NOT_FOUND` 粗粒度映射，无效名称为 `BAD_HANDLE`，STAT-only 读取为 `ACCESS`，eventq 满环保留旧记录、新记录不入环但唤醒，recv 用户拷贝失败按现有事务回滚，目标析构弱登记摘除返回 `NOT_FOUND`。这些是 ABI 现有语义，本阶段不精化。重放：

```bash
python3 -I tests/tools/host-tests/stage0_linux_probe.py
python3 tests/tools/smoke.py smoke-native-ipc
python3 tests/tools/smoke.py smoke-poll-edge
python3 tests/tools/smoke.py smoke-native-handle
python3 tests/tools/smoke.py smoke-native-futex
python3 -I tests/tools/host-tests/stage0_diff.py
```

`smoke-native-futex` 最初的失败点是 `NATIVE_SPAWN_ERROR: 02`：契约夹具把“未知参数版本”探针写死为 version 3，而内核的 `a20_spawn_copy_params()` 已接受 v1–v7，version 3 会真正派生任务而不是返回 `INVALID_ARGUMENT`。把探针改为 version 8（当前最高版本加一）后，`NATIVE_FILES`、`NATIVE_ATOMIC32` 与 `NATIVE_FUTEX` 全部 PASS；这是夹具假设过期，不是 spawn 或 futex 实现缺陷。

## 二、实施顺序

| 阶段 | 修改入口与实施动作 | 完成条件 |
|---|---|---|
| 0　记录当前契约 | 对 Linux 环境做普通 open、dup、poll/epoll 的差分，对 A20OS 当前构建记录 Native 的错误码、登记更新、取消、已入环事件、队列满和用户拷贝失败行为。标出已有差异，按接口归属建立夹具。 | 相同输入可以在改动前后重放。对期望语义与当前实现已有差异的用例，记录两份结果和采用哪一项。 |
| 1　抽出对象打开操作 | 从 VFS 四类路径梳理公共打开逻辑，包括普通路径、相对目录、直接 vnode 和 procfs 特殊路径。共享参数检查与 VFS 安全策略。新增接收目录引用、返回打开引用的内部入口。先让现有 Linux 包装调用它。把 FIFO 会合改成基于持有的文件引用。 | Linux 打开、路径解析、截断、命名管道和错误返回通过对照。此阶段仍使用原文件表存储。[VFS](../../../kernel/fs/vfs.c) |
| 2　让 Native 直接发布 handle | 用按引用解析的目录起点替换临时目录 FD。`path_open` 与同族创建路径将结果直接发布到能力表，统一引用转移和失败清理。按清单逐项迁移 Native 文件、目录和网络操作，例如 socketpair。保留显式传递和启动交接，核对双 ABI 进程的 stdio。 | 文件及网络的普通 Native 操作在 Linux FD 满额时仍按 Native 配额工作。跟踪器显示零临时 FD 安装。相反方向也通过。纯 Native 任务运行普通工作负载时 Linux 表分配计数为零。[文件](../../../kernel/abi/native/sys_file.c) · [目录](../../../kernel/abi/native/sys_native_fs.c) · [网络](../../../kernel/abi/native/sys_native_net.c) |
| 3　独立管理生命周期与预算 | 将 Linux 表与 Native 表的创建/共享决策落实到任务创建、fork、spawn、exec 及早期控制台。正常执行只保留当前 `abi_mode` 的名字表；exec 负责 fd↔handle 转换并在成功后销毁旧表。把历史 `max_handles` 联动局限于兼容入口，接通真实能力表配额和查询；Linux spawn 的 NOFILE 仍设置子进程的 Linux 限制。容量默认值来自实例策略，两张表共享 chunked slot arena 的分配算法。 | 旧接口基线通过；一个进程退出或切换 ABI 后不存在常驻的非活动名字表；Linux fd 与 Native handle 的默认上限来自同一实例配置；`[ONE-ABI-STATE]`、`[EXEC-FD-HANDOFF]`、`[EXEC-STDIO-RESTORE]` 通过。进程退出后表、订阅与内存收费回到基线。[任务初始化](../../../kernel/proc/task.c) · [能力表](../../../kernel/abi/native/handle_table.c) · [限制接口](../../../kernel/abi/native/sys_phase2.c) |
| 4　抽出按对象等待的内部接口 | 从 readiness 提取持有引用的查询、等待源枚举、订阅与复查。Linux poll/select 在其入口固定目标，另行保留并发关闭和复用时本调用需要的重验。Native 的文件就绪与 Linux eventpoll 先共用一个已支持推送的端点，再推广至其余源。保留现有 file/extra source 回退、key 和 deadline。 | 同一对象一次变更可触发两侧各自的登记。阻塞等待在就绪、取消、目标销毁、截止时间和信号竞争时都能结束。Linux-only 与 Native-only 构建各自通过。[公共等待](../../../kernel/include/fs/readiness.h) · [同步机制](../../../kernel/include/core/sync.h) |
| 5　分别迁移交付规则 | 由 eventpoll 管理 LT、ET、ONESHOT、嵌套、登记键与就绪顺序，由 Native eventq 管理记录格式、对象更新、取消、队列容量、level watch 和目录前缀。多个订阅借用同一源时独立摘链。公共层只做查询、挂接与唤醒。 | 本文功能矩阵通过。针对高连接数，把稳定订阅的唤醒工作限制在匹配观察者与就绪登记，记录需要回退采样的类型。[Linux 入口](../../../kernel/abi/linux/sys_epoll.c) · [Native 入口](../../../kernel/abi/native/sys_native_ipc.c) |
| 6　最后替换容量策略 | 先实现按序枚举使用槽与按范围寻找最低空槽，再切换桌面位图和服务器分块表。按实际登记数分配 eventpoll 条目，独立设置观察配额。MCU 对纯 Native 构建验证裁剪、固定池和栈预算。最后按测量结果决定是否增加 RCU。 | 原行为测试在每种启用的后端一致；高编号、密集连接和内存不足三组测试分别通过；性能报告附原始数据。[文件表](../../../kernel/fs/fdtable.c) · [eventpoll 容量](../../../kernel/include/fs/eventpoll.h) · [procfs 枚举](../../../kernel/fs/procfs/procfs.c) |

阶段 2 可拆成文件、网络、启动三个提交。纯 Native 零文件表分配的最终验收依赖阶段 3。每个提交保留旧入口的可运行包装，待最后一个内部调用者完成迁移再删除旧通路。切换按构建或实例进行。回退以重新构建上一已通过阶段并重启测试镜像为单位；涉及检查点格式时，先验证已有版本的恢复，再决定是否确需版本化。运行中的表、在途引用和已排队记录均有明确的所属后端。

## 三、给实现者的接口与锁指引

### 路径与授权

- Linux 相对路径解析保留 dirfd、cwd、root、挂载命名空间和 `openat2` 约束。Native 在一次经过授权的 handle 查找中固定目录引用；驻留时间、使用次数等按已有操作检查与计费，避免一次 syscall 因内部转换多次消费能力。保持目录 FD 不是目录、绝对路径忽略起点、空路径及符号链接各自的错误顺序。`/proc/self/fd` 是显式的 Linux 文件系统接口，按它自己的访问检查解析。
- 独立区分“句柄有效”“调用方有操作权限”“内核引用仍存活”。同一对象可由不同名字以不同权限访问。将路径起点、对象引用和授权上下文作为不同参数传递，路径安全检查仍走现有 VFS。Native 侧返回错误按该 syscall 已公开的映射，先记录当前 `path_open` 的粗粒度映射，再单独评估精化。
- 资源提交按“预留、取得对象、提交绑定、返回用户结果”审查。每个失败出口列明调用者此时拥有的引用、槽、预算、端点计数和副作用。拷贝失败的清理使用绑定身份校验。已有显式 SCM_RIGHTS 接收桥接保留类型、授权降级、截断标志和部分失败清理。[桥接实现](../../../kernel/abi/native/sys_native_net.c) · [Native 错误约定](../native-abi/02-errors.md)

### 编号、扩容与并发

- 占用位、预留位、CLOEXEC、查找指针和容量应作为同一表状态发布。普通 open 与 `F_DUPFD(min)` 得到合法区间内最低空槽。固定高位 dup 成功后，搜索提示仍应能发现更低的空洞；“已满组”位只在组满时成立。`fork` 复制已发布项；遇到父表尚未完成的预留，按已固定的 Linux 行为处理。`CLONE_FILES`、`close_range(..., UNSHARE)` 和 exec 的表拆分均须走同一所有权协议。
- 分块时对“从未分配的块”和“已分配但未满的块”都能找到最低空位。查找、回收、`/proc` 枚举、退出和检查点遍历共享同一个按序迭代接口。按 Linux 的目录游标语义支持分页 readdir 与并发变更。批量关闭或 exec 用有界的临时引用数组分批处理，遵守表的私有化或选中项快照语义后再解锁；锁外执行 VFS 关闭、通知及可能睡眠的操作。保留查询临时引用直至本次操作结束。
- 在锁外预分配扩容候选项，在表锁下复查并提交。并发扩容有且仅有一个提交者，其余释放多余内存并重试。申请失败保留原表和原绑定。RCU 方案另需验证对象引用取得后的身份、宽限期和 CPU/内存资源预算，细节可对照[Linux 文件表文档](https://docs.kernel.org/filesystems/files.html)。

### 订阅与投递

- 每一登记记录区分内部身份、目标对象身份、ABI 查找键和用户 cookie。区分“登记有效”“已在就绪队列”“正在交付”“等待重新启用”；LT、ET、ONESHOT 的状态归 eventpoll。ready 队列用登记身份去重。读者快照须能察觉登记被修改或重装。
- 退出、取消、重复通知与交付竞争时，原子决定谁负责摘链。唤醒回调只做有界工作，不能在持源锁时分配可睡眠内存或把数据写入用户地址。对不可合并的 Native 载荷，先按其队列策略提交记录再唤醒。环满、重注册、并发 cancel 与已经入环记录的可见顺序要有测试。
- 保留 Linux 对最后有效打开实例持有者的处理。`dup` 别名仍在时关闭原 FD，随后复用同号，旧登记仍指向原对象。对在途 SCM_RIGHTS、跨进程共享表、纯 Native 保活和 epoll 自身 pin 分别跟踪，避免把名字复用或临时引用误判为观察权限。锁顺序、销毁回调和对象最终释放分别做竞争测试。
- 两个 syscall 层只做数据布局、指针检查、超时单位与错误转换。Linux 的 sigmask 原子换入/恢复、Native 时态能力和带负载的事件由各自权威子系统执行。枚举对象类型时声明哪类源支持可读、可写、关闭、一次性通知或载荷，不支持的组合按对应 ABI 现有规则返回。

## 四、回归矩阵

下表是实现的验收要求。“目标”表示需要新增跨层测试；宿主单测通过仅说明其覆盖的状态转换成立。

| 测试 | 构造及应观察的结果 |
|---|---|
| 两侧配额隔离（目标） | 双 ABI 任务预留一个可写目标和合法目录能力，用 Linux FD 填满低配额。Native 直接打开、读、关闭成功，Linux 新 open 得到 `EMFILE`。反向耗尽 Native 能力槽，Linux 还能分配 FD。保留公共内存余量；分别记录文件、绑定、表页的计数。 |
| 打开副作用与回滚（目标） | 分别在预留、分配、路径解析、VFS 打开、FIFO 会合、发布、copyout 注入失败。覆盖 `O_CREAT` 搭配 `O_EXCL`、`O_TRUNC`、只读挂载、相对目录、Landlock、`O_PATH`、已移除或改名目录、被信号打断的 FIFO。对照返回码、磁盘结果、端点数和预留余额。 |
| 最低 FD、绑定复用与限制（目标） | 只占 0/1/2 时定点复制到高编号，下一次分配应得 3。跨槽 63/64、块首尾和最后一个合法编号，降低 soft limit 后高位原绑定仍能访问。并发关闭/重开与输出回滚时，新绑定保持有效。 |
| 共享、复制和交接（目标） | 覆盖普通 fork、`CLONE_FILES`、带 CLOEXEC 的 dup、共享表上 exec、失败 exec、启动 stdio/根目录、跨 ABI exec。核对引用、偏移、名字继承、限制继承和启动包。用有约束的 handle 做转交，接收权能受原授权边界约束。 |
| 双 ABI 观察同一端点（目标） | 测试夹具用已有授权桥接或内部测试安装把同一打开实例绑定到两侧。Linux 用 fd 与其 dup 别名注册不同 cookie，Native 用两个同源别名更新普通 watch。使端点变为可读，预期两条 Linux 登记可独立交付，Native 按更新后的登记交付。分别取消其中一侧、关闭原 fd、复用数字，再验证另一侧。 |
| Linux 交付 | 覆盖注册时已就绪、LT 重报、ET 排空后再次可读、ONESHOT 经 MOD 重启、ERR/HUP、等待者被信号打断、超时、嵌套 epoll 环与最后一份有效引用释放。与 Linux 比较关键结果，不依赖未规定的并发事件顺序。[Linux epoll 手册](https://man7.org/linux/man-pages/man7/epoll.7.html) |
| Native 交付 | 覆盖已有消息再订阅、普通 watch 更新与别名取消、目录过滤、信号携带 signo、满环、超时、用户缓冲区拷贝失败和对象销毁。区分电平状态与 push 载荷，用可识别的事件值核对顺序和丢弃规则。 |
| 等待竞争与销毁（目标） | 通过测试屏障让变更发生在首次采样与挂接之间、挂接与复查之间、复查与 park 提交之间。另测取消或析构与回调并发、多个等待者、嵌套通知、时钟到期。每例应获得允许的就绪、取消、超时或中断结果，最终无悬挂登记、漏引用和重复释放。 |
| 资源计费与诊断（目标） | 分别耗尽 FD 编号、能力槽、队列容量、登记额度和域内存。记录分配拒绝原因。失败的成组操作归还预扣，跨进程共享的表及对象按实际分配收费。覆盖在途传递中发送者退出、接收失败、exec 清理。 |
| 构建与恢复（目标） | Native-only MCU、Linux-only 与双 ABI 构建分别启动。检查 Native-only 文件路径和映射文件中的依赖，桌面/服务器跑同一套 Linux/Native 契约。对原有支持范围内的检查点保存后恢复；旧格式无法表达的新编号按明确的格式限制处理。 |

## 五、可执行基线

在 x86-64 Linux 宿主机准备仓库指定的 Rust 工具链、C 编译器和 Python 3。以下 Bash 命令运行文件表、eventpoll、Native 事件队列、Native 句柄槽四组 Rust 状态测试及 readiness 过滤测试。临时二进制在子 shell 退出时清理。

~~~bash
(
  set -eu
  work_dir=$(mktemp -d)
  trap 'rm -rf -- "$work_dir"' EXIT
  for source in kernel/fs/fdtable_state.rs kernel/fs/eventpoll_state.rs kernel/ipc/event_queue.rs kernel/abi/native/handle_slot.rs
  do
    binary="$work_dir/$(basename "$source" .rs)"
    rustc --edition=2021 --test "$source" -o "$binary"
    "$binary" --test-threads=1
  done
  sh tests/tools/host-tests/test-readiness-filter-host.sh
)
~~~

现有 Native 句柄表 C 联合夹具对 install/commit 的调用参数少于当前头文件的声明，单独编译该夹具会失败。阶段 0 应同步夹具的参数及结构布局，保留原来的增长失败、成组回滚断言，再将它加入跨语言回归。上面的句柄槽测试单独覆盖槽位状态机。[C 联合夹具](../../../tests/tools/host-tests/test_handle_table_state.c) · [当前 C/Rust 接口](../../../kernel/abi/native/handle_table_state.h)

完成内核改动后运行以下现有 QEMU 客体回归。从仓库根目录可先用 `--print-argv` 检查 runner 使用的命令。每个用例的构建变量、内存、CPU 数、超时和串口断言见[用例登记](../../../tests/tools/smoke_cases.py)。实现者另把上表的目标用例加入相应宿主或客体测试入口。

~~~bash
python3 tests/tools/smoke.py smoke-native-handle
python3 tests/tools/smoke.py smoke-native-ipc
python3 tests/tools/smoke.py smoke-poll-edge
~~~

## 六、性能与交付记录

| 实例 | 工作负载 | 需记录的结果 |
|---|---|---|
| MCU | 用实际启用的 Native 固件配置，测空任务、少数文件/通道、一满一空的订阅池、连续耗尽再回收 | 镜像 text/data/bss、栈与池高水位、峰值 SRAM、最坏分配/唤醒时间、预算内是否仍发生堆分配 |
| 桌面 | shell 的 fork/exec，64 槽边界，几千个连续文件，资源重载，少量与大量 CLOEXEC 混合 | 常驻及峰值表字节、fork/exec 时间、正常查找与跨容量 open 的 P50/P99、锁持有时间 |
| 服务器 | 同一表上单线程与多线程，顺序打开与高位稀疏 dup，突发连接；固定登记数改变就绪比例，分别跑 Linux、Native 和双侧观察 | 每千个有效登记的内存、每次扩容搬移字节、吞吐、查找/注册/投递 P99、一次等待检查的登记数、回退采样比例和公平性 |

固定架构、分配器、编译优化、CPU 数及内存。对每种方案重复相同的预热和采样过程，同时记录最高 FD、实际绑定数、订阅数、就绪数和并发度。可把“10 万个登记、1% 就绪”和“仅少量绑定、最高编号接近 100 万”作为服务器候选负载；在显式放宽限额的试验构建中运行，并同时记录预算不足的拒绝路径。业务容量和可接受的 P99 由目标实例的服务预算决定，报告给出原始值、基线差异及波动。

### 6.1 2026-12-03 最小采集

本次先跑现有客体基准；eventpoll 动态观察存储与服务器分块表落地后，重新采集平面桌面/服务器数据，补一组 2 vCPU 分块服务器对照，并增加服务器 10 万登记/1% 就绪的 Linux/Native/双侧容量基准。完整原始行见[证据目录](evidence/2026-12-03-stage6/README.md)。环境固定为 commit `e825b32d`（工作树 dirty）、`riscv64-unknown-elf-gcc` 14.2.0、`rustc` 1.96.0、QEMU 10.0.13、宿主 AMD Ryzen 7 7840H；全部数值是 QEMU TCG 客体时间，不是宿主 KVM 或硬件周期。

**基线定义。** 桌面 1 vCPU 为本次服务器对照的基线；服务器增量是 `(server-desktop)/desktop`。设计引用的历史基线 `5317c5a6` 不在当前 checkout，无法构造同参数旧版本镜像，因此不伪造版本基线。MCU 使用实例预算（320 KiB 内核窗口、4 MiB 机器内存）作为静态基线和裁剪核对。

**fdtable/VFS：`vfs_bench`，每组 3 轮，取各轮 `ns_per_op`/`p99` 的中位数。** 每轮 create/read 200 个 4 KiB 文件，stat 4000 次，rename 1000 对，mixed 为并发改名+2000 次 stat，procfs 各 128 次完整读取。

| 阶段 | 桌面 1 vCPU ns/op | 服务器 2 vCPU ns/op | 服务器相对基线 | 桌面 p99 ns | 服务器 p99 ns |
|---|---:|---:|---:|---:|---:|
| create | 126454 | 139971 | +10.7% | 619800 | 789600 |
| read | 72348 | 74028 | +2.3% | 516500 | 436900 |
| stat | 18517 | 17604 | -4.9% | 28500 | 29700 |
| rename_pair | 174900 | 171502 | -1.9% | 662500 | 387100 |
| mixed | 34415 | 78658 | +128.6% | 25000 | 491500 |
| unlink | 38522 | 38041 | -1.2% | 84300 | 86700 |
| mount_umount | 300360 | 303272 | +1.0% | 972400 | 908300 |
| proc_maps | 102914 | 100243 | -2.6% | 525900 | 353800 |
| proc_smaps | 286799 | 252867 | -11.8% | 845400 | 442900 |
| proc_net_tcp | 183670 | 165870 | -9.7% | 820400 | 431000 |

服务器 `mixed` 的均值显著变慢，符合两个 vCPU 上并发 renamer 与 stat 竞争；其余多数阶段差异在单轮波动范围内，不能据此声称 2 vCPU 普遍更快。每轮原始值、`p50`、`max` 和完整 QEMU 上下文在 `desktop-vfs-bench-final.log`/`server-vfs-bench-final.log`；这两组重采于 eventpoll 动态存储落地后的最终平面构建，早期平面原始行仍保留在 `desktop-vfs-bench.log`/`server-vfs-bench.log`。

**桌面 `vfs_bench --desktop`：3000 文件重载、64 槽边界与 fork/exec。** 桌面 1 vCPU/1 GiB 构建在 FAT32 `/bin/desktop_bench` 建立 3000 个常规文件（根 ramfs 目录上限 256，不能承载该负载）。`desktop_reload` 做 3 轮全量打开并保持 3000 个 fd 同时打开后统一关闭，共 9000 次 open/close；`desktop_lookup` 在 3000 个已打开 fd 上做 6000 次 fstat；`desktop_cloexec_sparse` 每 256 个文件设置一个 `O_CLOEXEC`，`desktop_cloexec_all` 全部设置；`desktop_fork_exec` 连续 30 次 fork 并 exec 基准自身。三轮独立启动的中位数如下：

| 阶段 | 操作数 | mean ns | P50 ns | P99 ns | max ns |
|---|---:|---:|---:|---:|---:|
| desktop_reload | 9000 | 929360 | 878600 | 2059900 | 3030000 |
| desktop_lookup | 6000 | 13618 | 11800 | 15400 | 499800 |
| desktop_cloexec_sparse | 3000 | 912056 | 890500 | 2151400 | 3361300 |
| desktop_cloexec_all | 3000 | 921472 | 901200 | 2183400 | 4643600 |
| desktop_fork_exec | 30 | 4280943 | 4144900 | 7660600 | 7660600 |
| desktop_cross_open | 100 | — | 23700 | 43900 | 43900 |

`desktop_cross_open` 的 P50/P99 是子进程第 62 次实际 `open()`（fd 64，触发 64→128 槽扩容）的样本分位数；`mean` 列不使用报告里的 `ns_per_op`，因为该总时间包含 fork/wait，不是单次 open。`desktop_lookup` 是正常 `fstat` 查找。

fd 编号从 3 连续增长到 3002，跨过 64 槽边界：三轮中位 `fd63=64100 ns`、`fd64=79600 ns`、`fd65=73600 ns`；其中一轮 fd64 出现 716000 ns 的单次尾延迟。跨容量的分布以 `desktop_cross_open` 的 P50/P99 为准。峰值时 `/proc/meminfo` 的 Slab 从 2624 KiB 增至 7320 KiB（+4696 KiB），`/proc/self/status` 的 VmRSS 从 88 KiB 增至 120 KiB（+32 KiB）；该 Slab 数包含 FAT 目录项和 inode，不能当作隔离的表字节。

**桌面表字节与锁持有。** `DESKTOP_TABLE_BENCH=1` 在私有任务上只对同一个 `vfile` 发行 3000 个 fd 别名（加 stdio 共 3003 个绑定），直接查询 `files_struct_t` 的容量和存储分配，因此字节数不混入 FAT/inode：`sizeof(files_struct_t)=880 B`，capacity=4096，动态槽/CLOEXEC/占用位图合计 37376 B，总计 **38256 B**（逻辑字节，未计分配器取整）。同一任务的 3000 次安装和 6000 次 `fdtable_get_file_ref` 中位：安装 P50/P99 5900/8300 ns，查找 P50/P99 5900/7200 ns。fdtable 表锁等待/持有（`timer_get_ticks` 10 MHz，三轮中位/最大值）：

| 路径 | 等待最坏 | 持有最坏 | 持有均值 |
|---|---:|---:|---:|
| install | 87900 / 4356200 ns | 498700 / 599600 ns | 2100 ns |
| lookup | 29600 / 43900 ns | 52300 / 87900 ns | 1300 ns |

容量边界单次安装成本约 fd64=146100 ns、fd128=241100 ns、fd256=504600 ns、fd512=205500 ns、fd1024=123500 ns、fd2048=152000 ns；它们是扩容/复制事件，不是常态 P50/P99。锁等待的最坏值受调度抢占影响，超过 4 ms 的单个样本保留在原始日志中，未剔除。原始日志为 `desktop-table-run1.log` 至 `run3.log`，汇总见 `desktop-table-summary.txt`。FAT32 写入 3000 个文件后，poweroff 时仍报 `/bin` 同步失败；基准断言和 cleanup 已完成，这是独立于测量结果的关机路径问题。

**eventpoll：`poll_edge --bench-close`，每组 3 轮，每轮 5 个样本×256 次最终 close。** 表中为各轮 `mean_ns_per_close` 的中位数；每轮 5 个原始样本数组在证据日志中。桌面/服务器平面数据来自最终动态存储构建；分块服务器沿用同一存储实现。

| 注册 watch 数 | 桌面 1 vCPU ns/close | 服务器 2 vCPU ns/close | 服务器相对基线 |
|---:|---:|---:|---:|
| 0 | 9316 | 8735 | -6.2% |
| 1 | 9633 | 9045 | -6.1% |
| 64 | 11094 | 9622 | -13.3% |
| 256 | 18763 | 16967 | -9.6% |

watch 从 64 增至 256 时桌面 close 均值从 11094 升至 18763 ns（+69.1%），服务器从 9622 升至 16967 ns（+76.3%）；动态存储让 close 还要释放三组条目数组和两组按配额位图，256 watch 组较旧固定数组数据约高 10–13%，但仍只覆盖 256 个 watch，不能替代服务器 10 万登记测试。分块服务器的同一基准中位数为 8457/8817/9476/16327 ns（0/1/64/256 watch），与平面服务器 8735/9045/9622/16967 ns 同量级，差异在单次启动噪声范围内；原始样本在 `server-chunk-eventpoll-close.log`。

**服务器 10 万登记、1% 就绪（内核容量基准）。** 专用镜像 `DUAL_ABI_BENCH_100K=1` 在 `init_kthread` 中建立 1000 个真实 pipe 端点。Linux 侧为每个端点发布 100 个 fd 别名，共 100000 个 `(fd, identity)` epoll 登记；Native 侧建立 100 个 EventQ，每个队列观察全部 1000 个端点，共 100000 个 watch；两侧同时保留，因此同一批 1000 个端点由 Linux epoll 与 Native EventQ 双侧观察。写 10 个端点后两侧各有 1000 个登记就绪（10/1000=1%）。Linux 一次 `eventpoll_wait` 扫描 100000 个登记并返回 1000 个事件；Native 每个队列扫描 1000 个 watch、返回 10 个事件，100 个队列合计 1000 个事件。该基准直接调用内核 eventpoll/eventq 接口，绕过 syscall 与 Native handle 层；Linux fd 发布仍走真实分块 fd 表，Native 目标仍是真实 vfile。原始日志为 `server-100k-linux-native-dual-run1.log` 至 `run3.log`，汇总值取三轮中位数：

| 指标 | Linux eventpoll | Native EventQ |
|---|---:|---:|
| 有效登记数 | 100000 | 100000（100 队列×1000） |
| 就绪登记数（1%） | 1000（10 端点×100 fd） | 1000（10 端点×100 队列） |
| 单次登记耗时 mean | 618302 ns | 8368 ns |
| 单次登记 P50/P99 上界 | 1048575 / 2097151 ns | 8191 / 32767 ns |
| 登记吞吐 | 1617 ops/s | 119495 ops/s |
| 一次等待检查的登记数 | 100000 | 1000/队列（100 队列合计 100000） |
| 等待返回/吞吐 | 1000 事件，50800 事件/s | 1000 事件，6827 事件/s |
| 等待耗时 mean | 19684700 ns | 1464746 ns/队列 |
| 每千有效登记内存 | 169287 B | 618659 B |
| 单 EventQ 10 万 watch | — | 121833 ns/登记，8207 ops/s；1000 就绪 65300 ns（15313935 事件/s），内存 61997056 B（619970 B/1k） |

双侧触发一次后，Linux 每次等待均返回 1000 个就绪登记，Native 100 个队列合计返回 1000 个就绪事件，两个数字都等于 1% 目标；两侧的登记与等待计数分别记录，不共享交付结果。Linux 的 5 次等待中第一次包含 100000 项 interest/snapshot 分配（p99 上界 134217727 ns），后续等待约 1 ms；Native 每队列等待约 1.5 ms。P50/P99 是 64 桶对数直方图的上界，不是精确分位数；4096 个每次登记样本的 min/mean/max 也在原始日志中。Linux 顺序登记 10 万条耗时约 60–80 s，样本最小值约 4.7 µs、均值约 0.72 ms，说明当前 ADD 的重复键查找和空闲槽查找仍随登记数线性增长；这是本轮测到的明确容量瓶颈，不是分块 fd 表的开销。Native 的分布基准为 100 队列×1000 watch；另补单 EventQ 10 万 watch 基准：用 100000 个独立 push-only 合成对象（不 dereference）填充一个队列，通知 1000 个目标后一次 wait 收到 1000 个唯一事件。单队列登记 mean 121833 ns、p50/p99 上界 131071/524287 ns、8207 ops/s；1000 事件 drain 65300 ns（15313935 事件/s），watch 内存 61997056 B（619970 B/1k）。这条路径绕过 handle-table 上限，专门测 EventQ registry/ring；实现上 watch 更新在 ≤4096 watch 时走队列链表，超过后走对象反向哈希桶，避免单队列 O(n²)。扩容共 13 次、复制 9436032 B，最终 capacity/quota 均为 100000；按配额预分配的 pending/unobserved 位图不参与搬移。

`smoke-dual-abi-bench-100k` 以相同构建变量启动并检查上述标记；该用例耗时较长，独立运行，不加入默认短门禁。

**服务器同一 fd 表：单线程/多线程、稀疏 dup、突发连接与回退公平性。** 服务器 2 vCPU/1 GiB 分块构建运行 `vfs_bench --server`。单线程和多线程各做 20000 次同一文件 open/close；多线程为 4 个 pthread，共享同一 Linux fd 表（CLONE_FILES），每线程 5000 次。稀疏 dup 用 `dup2` 发布 100000、999999，用 `F_DUPFD` 发布 500000；默认 `RLIMIT_NOFILE` 与硬上限均为 1048576。突发连接用回环 TCP：4 个客户端线程共发起 256 次 connect，服务端 256 次 accept。回退/公平性使用一个 epoll 实例登记 512 个 timerfd 和 512 个 pipe：timerfd 没有 `poll_notify_sources`，只能回退采样；pipe 走推送；交替登记并全部置为就绪，以 64 事件/次等待，记录回退等待比例、每登记首次交付轮次跨度和同类连续交付长度。三轮独立启动中位数：

| 阶段 | 操作数 | mean ns | P50 ns | P99 ns |
|---|---:|---:|---:|---:|
| server_seq_open | 20000 | 30395 | 24900 | 68800 |
| server_mt_open（4 线程） | 20000 | 16039 | 27300 | 67700 |
| server_burst_accept | 256 | 758493 | 21400 | 378700 |

- 多线程共享表的平均吞吐约为单线程的 1.90 倍；四线程完成时间的最差/最好比为 `fairness_permille=885`（1000 为完全相等），说明 2 vCPU 下线程间有约 11% 的不均衡，但无饥饿。
- 高位稀疏 dup 中位：fd 100000 为 663700 ns、fd 500000 为 295600 ns、fd 999999 为 51000 ns；关闭后下一次普通 open 回到 fd 3，证明高位发布没有污染低位搜索。
- 突发连接 accept 的 P50 为 20200 ns、P99 为 276600 ns。
- 回退/公平性：1024 个登记中 512 个（5000 bp=50%）为回退采样登记；16 次等待全部含回退登记（10000 bp=100%）；1024 个事件全部交付（timer=512、pipe=512），首次交付轮次跨度 15（理想值 `ceil(1024/64)-1=15`），同类连续交付最大长度 1（完全交替），本夹具内未观察到饥饿或重复交付。
- 原始日志为 `server-table-run1.log` 至 `run3.log`，汇总见 `server-table-summary.txt`；`smoke-server-table-bench` 复跑同一门禁。

**eventpoll 观察存储。** `epoll_t` 不再内嵌 1024 项固定数组：每实例的条目数组从 16 项开始，按实际登记数倍增到实例 `quota`（默认 1024，`eventpoll_create_quota()` 可独立指定），旧条目数组在表锁内替换并释放；pending/unobserved 位图按 quota 一次分配，扩容时只搬移条目、目标和 watch 指针，因此已挂接等待源持有的 pending 字指针不会失效。`[RES-EPOLL-CAP]` 验证 quota=4 时初始/最大 capacity=4、第 5 个 ADD 返回 `ENOSPC`；`[RES-EPOLL-MEM]` 验证 quota=64 时 16→32 扩容，注入分配失败返回 `ENOMEM` 且 capacity 保持 16，重试成功后为 32。两标记已纳入 `smoke-native-ipc`；Linux `poll_edge` 的 LT/ET/ONESHOT/dup/嵌套语义仍全部通过。默认条目容量仍随登记增长，未分配满 1024 项。

**服务器分块 fd 表。** `FDTABLE_CHUNKED=1` 时低 0–4095 保持现有平面/Rust 快路径，4096 以上按 256 槽块惰性分配；高 fd 区与 Native handle 表共用 `kernel/core/slot_arena.c` 的 chunk 目录/bitmap/free-hint 算法。`MAX_FILES` 提升到 1 MiB 个逻辑编号，目录和块只在首次发布高编号时分配。`server-riscv64.toml` 的 `[kernel] fdtable_chunked = true` 派生该变量，`native_handle_quota = 1048640` 同时把 Native 表预算对齐到同一 fd 映射范围；`smoke-native-ipc-chunked` 也用同一 chunk 变量构建测试镜像。`[SERVER-CHUNK-HIGH]` 发布 fd=100000；`[SERVER-CHUNK-DENSE]` 连续发布 5004 个槽（4096 以上 908 个）；`[SERVER-CHUNK-MEM]` 注入块分配失败返回 `ENOMEM`、不留下绑定，重试成功。高编号关闭、查找、按序枚举、dup、clone、CLOEXEC 清理和退出释放均走同一块目录。这些标记由 `smoke-native-ipc-chunked` 门禁（构建变量 `FDTABLE_CHUNKED=1`），该门禁同时要求 `[WAIT-CANCEL-RACE]`/`[WAIT-DESTROY-RACE]`/`[WAIT-MULTI]`/`[WAIT-NESTED] PASS`。首次 chunk 启动暴露等待用例把 10 MHz 原始 tick 当毫秒计（`+5000` 实为 0.5 ms）；现改用 `MS_TO_TICKS()`，pre-fix 原始日志保留为 `chunk-server-boot-tests-before-timeout-fix.log`。同镜像 2 vCPU/1 GiB 的 `vfs_bench` 与平面服务器对照为：

| 阶段 | 平面服务器 ns/op | 分块服务器 ns/op | 分块相对平面 |
|---|---:|---:|---:|
| create | 139971 | 137864 | -1.5% |
| read | 74028 | 71951 | -2.8% |
| stat | 17604 | 17721 | +0.7% |
| rename_pair | 171502 | 187341 | +9.2% |
| mixed | 78658 | 87452 | +11.2% |
| unlink | 38041 | 43105 | +13.3% |
| mount_umount | 303272 | 309144 | +1.9% |
| proc_maps | 100243 | 102915 | +2.7% |
| proc_smaps | 252867 | 263378 | +4.2% |
| proc_net_tcp | 165870 | 173485 | +4.6% |

分块路径的低位 fast path 与平面相同；高位块开销只在首次分配及高编号枚举出现。两组是不同启动的三轮中位数：分块路径的 create/read 略低，rename/unlink 高约 9–13%，mount/procfs 差异在 1–5% 内，包含单次启动噪声，不能据此把差异全部归因于分块表；原始行在 `server-chunk-vfs-bench.log`，事件队列对照在 `server-chunk-eventpoll-close.log`。分块服务器仍覆盖 Linux fdtable；Native handle 表不受该模式影响。

**MCU：Native-only 固件静态与启动数据。**

| 指标 | 原始值 | 预算/说明 |
|---|---:|---|
| `.text`（含 rodata） | 151264 B | 320 KiB 窗口的 46.2% |
| `.data` | 392 B | — |
| `.bss` | 33840 B | — |
| text+data+bss | 185496 B | 320 KiB 窗口的 56.6% |
| `kernel.elf` / `kernel.bin` | 197.4 KiB / 148.1 KiB | bin 为 4 MiB 机器内存的 3.6% |
| eventpoll / a20_channel 符号 | 0 / 0 | Linux fdtable/eventpoll 与通道运行时被裁剪 |
| fdtable 符号 | 1 | 仅 `fdtable_close_all` 桩 |
| a20_ht 符号 | 9 | Native 句柄表保留 |
| 到 `A20OS MCU READY` | 0.897 s | QEMU TCG 串口行时间戳 |
| 到 `[DEMO]` | 1.382 s | 同一轮 |
| MCU 测试 | `[MCU TEST] PASS` | 既有诊断覆盖 |
| 既有 MCU demo | `[DEMO] experiments 4.1-4.9: FAIL (checks=61, heap-free=3920)` | 生产 build；benchmark build 为 54 checks/heap-free=1712 |

MCU 没有 Linux fdtable/eventpoll 运行时基准可比；其最小交付是静态预算、裁剪符号和启动/诊断原始数据。`vfs_stress` 在桌面配置另经 `smoke-vfs-stress` 通过，但它只报告功能覆盖（absent/skipped），不提供时间序列，故未混入上表。

**MCU 栈/池高水位与最坏分配/唤醒时间。** 专用 `MCU_BENCH=1` 固件在任务创建时以 `0xA5` 填充 3072 B 内核栈，启动完成后扫描未覆盖区域得到高水位；MCU 普通堆记录当前/峰值占用、最大空闲块、分配/释放/失败/外部后端调用次数和最坏分配 tick；另建一个睡眠 100 次的任务，记录每次 `sleep 2 ticks` 的实际超调作为唤醒延迟。三轮 QEMU RV32IMC 启动中位数（`ARCH_TIMER_FREQ=1000`）：

| 指标 | 原始值 | 说明 |
|---|---:|---|
| 内核栈大小 | 3072 B | 每任务 |
| console 栈高水位 | 1848 B | 60.2%；三轮最大值，含基准调用开销 |
| worker 栈高水位 | 1724 B | 56.1% |
| wake 任务栈高水位 | 1400 B | 45.6%；三轮最大值 |
| 堆 arena | 129792 B | 固定 MCU 堆（slot arena 进入 trim 后缩小） |
| 堆最终 used / 峰值 | 116608 / 128976 B | 峰值占 arena 99.4% |
| 堆 free / largest free | 13184 / 6512 B | 测量时刻 |
| alloc / free / fail / backend | 174 / 140 / 0 / 0 | 全部使用固定堆，无外部后端 |
| 最坏 allocation | 1 tick | 1000 Hz 契约；三轮 0/1/13 |
| 最坏 wake 超调 | 8 ticks（最大 9） | 1000 Hz 契约；100 次睡眠，三轮 9/8/8 |
| static SRAM | 189696 B | `_heap_start - 0x80000000` |
| heap peak + reserved stack | 128976 + 8192 B | 链接器保留 8 KiB |
| 峰值 SRAM | 326864 B | 预算 327680 B，余量 816 B |

**MCU 可用池与类型排除。** 该 MCU 裁剪配置的 `a20_channel`、eventq 创建/观察/等待和 eventpoll 符号计数为 0；`a20_type_valid_rights()` 对 `FILE`、`CHANNEL_ENDPOINT`、`EVENT_QUEUE` 均返回 0（日志中 `file_rights=0x0 channel_rights=0x0 eventq_rights=0x0`），因此该固件没有可创建的文件/通道或订阅池负载。可测量的可用池是 Native handle table：独立表 quota=16，连续 3 轮填满到 16 个 TASK handle、第 17 个返回 `NO_SPACE`、全部关闭后重新安装成功；三轮 `fill_ok=1`，fill/drain 最坏 1/0 tick，`fail_code=0`，回收 handle 为 0。该数据只覆盖本 profile 实际启用的 TASK/THREAD 能力池，不把被裁剪的通道/订阅路径当作已测试。

基准 build 的 text/data/bss 为 155352/392/33920 B（189664 B），比生产 build 多约 2.7 KiB。`[MCU TEST] PASS` 仍成立；`MCU_BENCH=1` 的既有 demo 为 54 checks FAIL，生产 build 仍为 61 checks FAIL，均为既有运行时差异。原始日志为 `mcu-highwater-run1.log` 至 `run3.log`，汇总见 `mcu-highwater-summary.txt`，footprint 见 `mcu-highwater-footprint.txt`。栈高水位是任务自创建以来的最大使用量，扫描不区分正常调用栈与中断帧；console 数值包含基准自身的扫描/打印栈帧，因此是保守上界。

**本期已补与仍未覆盖。** 服务器 10 万有效登记、1% 就绪已按 Linux/Native/双侧采集原始基准；服务器同表单/多线程、顺序打开、高位稀疏 dup、256 突发连接以及回退采样/公平性也已补；桌面 fork/exec、3000 文件重载、64 槽边界、CLOEXEC 混合、隔离表字节、跨容量 open 与 fdtable 锁等待/持有也已补；MCU 栈/池高水位、峰值 SRAM、最坏分配/唤醒时间、固定堆拒绝路径和本 profile 可用的 handle 池满/空/耗尽/回收已补；MCU 裁剪配置不提供 FILE/CHANNEL/EVENTQ，已在第六节明确记录。Native 既有 100 队列×1000 watch，也有单 EventQ 10 万 push-only watch 基准。分块服务器已补同日表 2 万次顺序/多线程 open/close、最高到 fd 999999 的稀疏 dup 和 256 突发连接，但仍不是长期高连接压力。Linux 顺序登记 10 万条约需 60–80 s，重复键与空闲槽查找随登记数线性增长，已作为明确的后续优化项；上表是阶段 6 的可重放基线，不是最终容量决策。

**可恢复的上一版本。** 当前已验证工作树已提交为 `bc1e428765b1df8fe9b848fffec2d228e9bd939b`，分支 `wip/dual-abi-verified-20261203`，annotated tag `dual-abi-verified-20261203`；`tests` 子模块指针为 `047d44cf33599654afe25e12790103a10ed5db13`。该提交包含本轮全部内核、用户态、实例、文档和证据文件（包括 43 个被 `*.log` 规则忽略、以 `git add -f` 纳入的原始日志）。提交后在同一提交上复跑 `smoke-native-ipc`、`smoke-native-ipc-chunked`、`smoke-poll-edge`、`smoke-desktop-3000-bench`、`smoke-server-table-bench`、`smoke-native-handle`、`smoke-native-futex`、`smoke-dual-abi-bench-100k`，八条均 PASS；完整串口日志、提交号、标记行和日志 SHA256 见 `docs/zh/dual-abi/evidence/2026-12-03-stage6/post-commit-gates-bc1e428.txt` 及同前缀日志。上一版 `0c5dfab` 及其六门禁记录保留为前一个可恢复点。设计引用的 `5317c5a6` 历史基线仍不在当前 checkout，但 `bc1e428`/tag 可用作本轮可恢复版本。

每次合并提交以下证据：启用的构建组合、实际跑过的测试与日志、行为或 ABI 差异、每项配额与引用的最终余额、剩余回退路径、性能报告以及可恢复的上一版本。阶段 0–5 的完成标志是两侧独立命名、独立交付与共享对象生命周期通过矩阵验收。阶段 6 的选择依据是各实例上的实测结果。

## 七、当前实现状态（2026-12-03）

本轮实现已落地阶段 1、阶段 2 的文件/目录/网络创建路径、阶段 3 的独立句柄配额以及阶段 4 的等待对象引用安全化：

| 项 | 位置 | 状态 |
|---|---|---|
| `vfs_open_ref`、`vfs_path_at_ref`、按引用完成 FIFO 会合 | `kernel/fs/vfs.c`、`kernel/include/fs/vfs.h` | 已实现；Linux `vfs_openat2` 与 Native 路径共用解析核心 |
| Native `path_open` / `path_create` / `path_resolve` 直接发布 handle | `kernel/abi/native/sys_file.c`、`sys_native_fs.c` | 已实现；不再安装临时目录/结果 FD |
| Native 元数据操作按持有引用执行 | `kernel/abi/native/sys_native_handle.c`、`vfs_stat.c`、`vfs/mount_ops.c` | 已实现；`handle_set_meta` 不再借 FD |
| Native socket / socketpair / accept 直接生成 vfile | `kernel/net/socket/socket.c`、`socket_accept.rs`、`kernel/abi/native/sys_native_net.c` | 已实现；普通与 AF_ALG accept 均不再安装结果 FD |
| 能力表配额查询/设置与 `task_get/set_limits` 解耦 | `kernel/abi/native/handle_table.c`、`sys_phase2.c` | 已实现；`max_handles` 只作用于活动 handle 表，Linux `nofile` 由 rlimit/spawn 管理；两者默认值由实例策略分别设置，绝对上限提升到 `2<<20` 以覆盖 fd 映射 |
| fd 表空槽准入检查与按序枚举 | `kernel/fs/fdtable.c`、`kernel/include/fs/fdtable.h` | 已实现；`vfs_openat2` 在路径解析前返回 `EMFILE`，procfs 使用 `fdtable_next_open` |
| Native eventq 等待期间持有 vfile 引用 | `kernel/ipc/a20_event.c`、`kernel/fs/file.c` | 已实现；弱登记在采样时 `try_get`，避免目标析构与等待并发 |
| Native 句柄 C 联合夹具与宿主脚本路径 | `tests/tools/host-tests/` | 已同步 `install_at`/`commit` 的类别参数并修复脚本路径 |
| 通道消息头 C/Rust 布局 | `kernel/ipc/channel_send.rs` | 已修正发送者凭据块，typed channel 的接收类型校验恢复 |
| Linux-only 构建的句柄表弱符号 | `kernel/ipc/a20_pager.c` | 已补齐，`smoke-poll-edge` 可构建 |
| FD 配额耗尽后的 Native 打开端到端用例 | `user/tests/test_native_handle.c` | 已实现：以 `RLIMIT_NOFILE=0` spawn 子进程，子进程确认 limits 后直接 Native 打开并回报 |
| Native accept 零临时 FD 用例 | `user/tests/test_native_handle.c` | 已实现：AF_UNIX 监听/连接/accept 前后 `/proc/self/fd` 计数不变 |
| 双 ABI 同时观察同一端点 | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：同一 pipe 打开实例通过 fd 与 dup 别名登记两个不同 cookie 的 epoll，Native 用两个同源 handle 更新普通 watch；随后取消一侧、关闭原 fd 并复用编号，验证 dup 登记与 Native 登记各自继续交付 |
| 两侧配额隔离反向用例 | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：Native 能力配额置零后 handle 发布失败，Linux `vfs_open` 仍能分配 FD |
| EMFILE 与创建副作用 | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：`nofile=0` 时 `O_CREAT` 返回 `EMFILE`，且探测路径未被创建 |
| O_EXCL / O_TRUNC / 相对目录 / O_PATH | `kernel/fs/dual_abi_wait_test.c`、`kernel/fs/vfs/file_state.rs`、`smoke-native-ipc` | 已实现：已存在文件的 `O_CREAT|O_EXCL` 返回 `EEXIST` 且长度不变；`O_TRUNC` 后长度为 0；持有目录引用可解析并打开相对路径，文件引用返回 `ENOTDIR`；`O_PATH` 可 fstat 但读写返回 `EBADF`，磁盘内容不变 |
| copyout 发布回滚 / 只读挂载 / Landlock | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：槽被替换后 stale 凭据的 `close_if_file` 不关闭新绑定，匹配凭据才关闭；只读 tmpfs 上 `O_CREAT` 返回 `EROFS` 且不产生文件；Landlock 允许目录内读取、拒绝目录外读取，释放后恢复 |
| 信号打断阻塞 FIFO 打开 | `kernel/fs/dual_abi_wait_test.c`、`kernel/fs/vfs.c`、`smoke-native-ipc` | 已实现：独立 kthread 阻塞打开 FIFO 读端后收到 `SIGUSR1`，打开返回 `-ERESTARTSYS`；随后非阻塞写端仍得 `ENXIO`，证明读者计数已回退；FIFO 可再次打开，调用者 fd 数不变 |
| 等待竞争屏障 | `kernel/fs/readiness.c`、`kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：在首次采样后、挂接后、park 提交前注入可唤醒写；前两者由复查发现，第三者由已挂接等待队列唤醒，均不睡到截止时间 |
| 时钟到期与目标析构 | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：空队列等待返回 `TIMED_OUT`；丢弃目标最后一个引用后弱登记由销毁钩子摘除，cancel 返回 `NOT_FOUND`、后续等待返回 `WOULD_BLOCK` |
| 取消/析构并发、多等待者与嵌套通知 | `kernel/fs/dual_abi_wait_test.c`、`kernel/ipc/a20_event.c`、`kernel/fs/eventpoll.c`、`smoke-native-ipc` | 已实现：EventQ 的 cancel 与 notify 回调并行、队列最后一个引用释放与 notify 回调并行均无悬挂；同一 EventQ 上三个等待者被一次 pipe 可读变化同时唤醒并各自返回源/事件；外层 epoll 观察内层 epoll 的嵌套通知可交付，反向注册返回 `ELOOP` |
| 资源拒绝与计数 | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：小 nofile 下 FD 分配 `EMFILE`（denied=1）；能力配额 0 时 handle 发布拒绝；EventQ 环容量 2 时交付 2 条、丢失 1 条；eventpoll 注册 1024 条后第 1025 条 `ENOSPC`；域内存限额 0 时 VMO 页预扣失败并记录 `failcnt`/rss，放开后只计费一次并在最终释放归还；handle 成组预留超配额失败不消耗槽，abort 后可再次完整预留；复制表与 CLONE_FILES 共享表的所有者计数、共享 VMO 的单次计费；在途 channel 消息在发送表销毁后仍持有对象，接收方配额不足时消息保留，扩容后两个 handle 成组提交。所有临时 fd/对象与限制在退出时归还 |
| 最低 FD、63/64 边界、最后编号与 soft limit | `kernel/fs/dual_abi_wait_test.c`、`smoke-native-ipc` | 已实现：仅 0/1/2 时定点 dup 到 100/63/64/4095 后下一次分配为 3；超过最后编号返回 `EMFILE`；soft limit 降到 100 后 fd 200 仍可查找和关闭，新的 150 分配被拒绝 |
| 检查点保存与恢复 | `user/cmds/core/ckpt_handle_test.c`、`kernel/proc/checkpoint.c`、`kernel/proc/ckpt_restore.c`、`smoke-native-ipc` | 已实现（A20CKPT1 原支持范围）：子任务以固定 fd 42 打开常规文件，写入 `ABCDEF` 并把偏移留在 3；父进程保存镜像并终止原任务，新进程执行恢复后继续原任务代码，核对 fd 编号 42、偏移 3 与文件内容，输出 `[CKPT-HANDLE] PASS`。恢复前的不可保存 fd 按 `A20_CKPT_F_SKIP_UNSUPPORTED_FDS` 记录为关闭 |
| 阶段 6 最小性能采集 | `user/cmds/stress/vfs_bench.c`、`user/cmds/stress/poll_edge.c`、`docs/zh/dual-abi/evidence/2026-12-03-stage6/` | 已采集桌面 1 vCPU/平面服务器 2 vCPU/分块服务器各 3 轮 `vfs_bench` 与 `poll_edge --bench-close` 原始值，以及 MCU 静态 text/data/bss、裁剪符号、启动/诊断数据；表格和基线差异见第六节 |
| 服务器 10 万登记/1% 就绪 | `kernel/fs/dual_abi_capacity_bench.c`、`Makefile`（`DUAL_ABI_BENCH_100K=1`）、`smoke-dual-abi-bench-100k`、`server-100k-linux-native-dual-run{1,2,3}.log` | 已实现内核容量基准：1000 个真实 pipe、Linux 100000 个 epoll 登记、Native 100000 个 EventQ watch（100×1000），双侧同时观察；触发 10 个端点后两侧各 1000 个就绪（1%）。三轮中位：Linux 登记 618302 ns/次、1617 ops/s，Native 8368 ns/次、119495 ops/s；每千登记 Linux 169287 B、Native 618659 B；13 次扩容共搬移 9436032 B。另补单 EventQ 100000 watch：登记 121833 ns/次、8207 ops/s，1000 就绪 drain 65300 ns，watch 内存 61997056 B（619970 B/1k） |
| Native handle 表 10 万容量 | `kernel/fs/dual_abi_capacity_bench.c`、`kernel/abi/native/handle_table.c`、`smoke-dual-abi-bench-100k` | 已实现：私有 handle 表 quota=100001，连续安装 100000 个 TASK handle，验证 slot=999999 稀疏 lookup，再全部移除；三轮中位登记 1467 ns/次、681601 ops/s，drain 50935500 ns，条目/块分配 6393856 B（63938 B/1k），capacity 1048576。对应标记 `[A100K-NATIVE-HANDLE-*]` |
| 桌面 3000 文件/64 槽/fork-exec | `user/cmds/stress/vfs_bench.c`（`--desktop`）、`smoke-desktop-3000-bench`、`desktop-3000-fork64-run{1,2,3}.log`、`desktop-table-run{1,2,3}.log` | 已实现：3000 文件×3 轮全量 open/close（9000 次，峰值 3000 fd），fd 从 3 到 3002；三轮中位 reload 929360 ns/次、fork+exec 4280943 ns/次（P99 7660600 ns）、fstat 13618 ns/次；跨容量 open P50/P99 23700/43900 ns；隔离 fdtable 38256 B（static 880 + dynamic 37376，capacity 4096）；install/lookup 锁持有均值 2100/1300 ns，最坏 498700/52300 ns |
| 桌面 fdtable 字节与锁持有 | `kernel/fs/desktop_table_bench.c`、`kernel/fs/fdtable.c`、`DESKTOP_TABLE_BENCH=1`、`desktop-table-summary.txt` | 已实现：3003 个绑定、capacity 4096、精确表字节 38256 B；install P50/P99 5900/8300 ns，lookup 5900/7200 ns；install 锁等待/持有最坏 87900/4356200 与 498700/599600 ns，lookup 29600/43900 与 52300/87900 ns；边界安装 fd64/128/256/512/1024/2048 为 146100/241100/504600/205500/123500/152000 ns |
| 服务器同表单/多线程、稀疏 dup、突发连接、回退公平性 | `user/cmds/stress/vfs_bench.c`（`--server`）、`smoke-server-table-bench`、`server-table-run{1,2,3}.log` | 已实现：单线程/四线程各 20000 次同表 open/close，多线程均值 16039 ns（单线程 30395 ns，约 1.90×），线程完成公平度 885‰；dup fd 100000/500000/999999 中位 663700/295600/51000 ns，关闭后低位回到 3；256 突发连接 accept P50/P99 21400/378700 ns；1024 登记中 512 为回退采样，16/16 次等待含回退，1024 事件全交付，首次轮次跨度 15、同类连续长度 1 |
| eventpoll 按登记分配与观察配额 | `kernel/fs/eventpoll.c`、`kernel/fs/eventpoll_state.rs`、`smoke-native-ipc` | 已实现：条目数组初始 16 项、按 count 倍增到实例 quota（内部上限 `EPOLL_ABS_MAX_FDS=131072`），pending/unobserved 位图按 quota 固定分配、扩建不搬移；`[RES-EPOLL-CAP]` 固定 quota=4/ENOSPC，`[RES-EPOLL-MEM]` 覆盖 16→32 扩容与分配失败 `ENOMEM` 回退 |
| 共享 chunked slot arena | `kernel/include/core/slot_arena.h`、`kernel/core/slot_arena.c`、`kernel/fs/fdtable.c`、`kernel/abi/native/handle_table.c` | 已实现：bitmap/free-hint/按需 chunk/directory 抽成公共 arena；Linux 高 fd 区（256 槽/块）与 Native handle 表（桌面 256、MCU 32）共用；fd 槽仍保留 CLOEXEC 和最低编号语义，handle 槽保留类型/rights/时态/标签 |
| Native handle 表分块与 1 MiB 容量 | `kernel/abi/native/handle_table.c`、`kernel/include/ipc/handle_table.h`、`Makefile`（`NATIVE_HANDLE_QUOTA`）、`instances/server-riscv64.toml` | 已实现：`A20_HT_MAX_CAP=(2<<20)` 覆盖 fd 映射范围，默认 quota 4160，服务端 `native_handle_quota=1048640`；100k 连续 handle、slot 999999 稀疏 lookup、drain 和内存见 `[A100K-NATIVE-HANDLE-*]` |
| 单活动 ABI 名字空间 | `kernel/proc/exec.c`、`kernel/abi/native/startup.c`、`kernel/fs/dual_abi_wait_test.c` | 已实现：Native startup 安装 handle 后关闭 root/stdio 临时 fd；Linux→Native exec 把非 CLOEXEC fd 转为 `A20_NATIVE_FD_HANDLE_BASE+fd`，Native→Linux 由 stdio handle 重建 fd 0/1/2，成功后销毁旧表；`[EXEC-FD-HANDOFF]`/`[EXEC-STDIO-RESTORE]`/`[ONE-ABI-STATE]` 通过 |
| 服务器分块 fd 表 | `kernel/fs/fdtable.c`、`kernel/include/fs/fdtable.h`、`Makefile`（`FDTABLE_CHUNKED=1`）、`instances/server-riscv64.toml`（`kernel.fdtable_chunked`）、`smoke-native-ipc-chunked` | 已实现并接入服务器实例：低 4096 平面快路，高位 256 槽惰性块（共享 slot arena），逻辑上限 1 MiB；`[SERVER-CHUNK-HIGH]` fd=100000、`[SERVER-CHUNK-DENSE]` 5004 槽、`[SERVER-CHUNK-MEM]` 块分配失败回滚；clone/CLOEXEC/退出释放按块遍历 |
| 阶段 0 基线清单与差分 | `docs/zh/dual-abi/evidence/2026-12-03-stage0/`、`tests/tools/host-tests/stage0_linux_probe.py`、`stage0_diff.py` | 已落盘三份清单（Native 临时 FD、四类对象账本、MAX_FILES 调用者）与 Linux/A20OS 归一化差分；20 项首轮全部匹配，差异决定和重放命令见 1.1 与证据目录 |
| 共享、复制和交接 | `kernel/fs/dual_abi_wait_test.c`、`kernel/proc/exec.c`、`kernel/mm/elf.c`、`user/tests/test_native_ipc.c`、`smoke-native-ipc` | 已实现：普通 fork 复制独立表但共享打开实例与偏移；CLONE_FILES 共享表；共享表上的 exec 先 unshare 得到私有表，再只清理执行方的 CLOEXEC 绑定，原共享表的对端仍持有普通 fd 与 CLOEXEC fd；注入 unshare 分配失败时返回 `ENOMEM`，原共享表、打开实例、偏移与 CLOEXEC 位全部保留。Native 启动信息携带可用 stdio、根目录和服务注册表端点，根目录可完成相对查找；动态 Native 启动栈也写入服务端点。Linux→Native exec 暂存表成功提交后文件和目录引用成为可查询 handle，失败回滚逐项释放暂存引用 |
| Native-only MCU 构建 | `tools/mk/targets-images.mk`、`kernel/security/security_mcu_stub.c` | 已修复：PIE 链接器回退到 elf32 支持的 ld；MCU 凭据快照改为共享静态对象；`tools/a20 build qemu-riscv32-mcu` 通过 |
| MCU 栈/池高水位与最坏分配/唤醒 | `kernel/arch/riscv32/mcu/bench.c`、`kernel/mcu/heap.c`、`kernel/proc/proc.c`、`MCU_BENCH=1`、`mcu-highwater-run{1,2,3}.log` | 已实现：3072 B 内核栈 `0xA5` 高水位；console/worker/wake 最大 1848/1724/1400 B；固定堆 arena 129792 B，peak 128976 B（99.4%），alloc/free/fail/backend=174/140/0/0；最坏分配 13 ticks、最坏唤醒 9 ticks（1 kHz）；峰值 SRAM 326864/327680 B，余量 816 B；handle 池 quota16×3 轮填满/耗尽/回收全部成功，FILE/CHANNEL/EVENTQ rights 为 0，已明确记录 MCU 裁剪排除 |

已验证命令：

~~~bash
bash tests/tools/host-tests/test-handle-table-state.sh
bash tests/tools/host-tests/test-handle-slot-host.sh
bash tests/tools/host-tests/test-fdtable-state-host.sh
bash tests/tools/host-tests/test-event-state-host.sh
bash tests/tools/host-tests/test-socket-accept-host.sh
python3 tests/tools/smoke.py smoke-native-handle
python3 tests/tools/smoke.py smoke-native-ipc
python3 tests/tools/smoke.py smoke-poll-edge
~~~

`smoke-native-handle` 的 `expect` 已把 `fdiso ok`、`acc ok`、`quota ok` 纳入门禁：`fdiso ok` 统计 Native 打开/写入/关闭前后的 `/proc/self/fd`；`acc ok` 验证 accept 不新增 fd；`quota ok` 用 `RLIMIT_NOFILE=0` 的子进程验证 Native 打开仍成功。`smoke-native-ipc` 以 `CONFIG_DUAL_ABI_WAIT_TEST=y` 启动，要求 `[CKPT-HANDLE] PASS`、`[DUAL-ABI-WAIT] PASS`、`[QUOTA-ISOLATION] PASS`、`[EMFILE-SIDEEFFECT] PASS`、`[OPEN-EXCL]`/`[OPEN-TRUNC]`/`[OPEN-RELDIR]`/`[OPEN-PATH]`/`[OPEN-FIFO-SIGNAL]`/`[OPEN-COPYOUT]`/`[OPEN-ROMOUNT]`/`[OPEN-LANDLOCK]`/`[OPEN-SIDEEFFECT] PASS`、`[WAIT-RACE-SAMPLE]`/`[WAIT-RACE-ATTACH]`/`[WAIT-RACE-PARK]`/`[WAIT-RACE] PASS`、`[WAIT-TIMEOUT]`/`[WAIT-DESTROY]`/`[WAIT-LIFETIME] PASS`、`[WAIT-CANCEL-RACE]`/`[WAIT-DESTROY-RACE]`/`[WAIT-MULTI]`/`[WAIT-NESTED] PASS`、`[FD-LOWEST]`/`[FD-SOFTLIMIT]`/`[FD-LIMIT] PASS`、`[SHARE-FORK]`/`[SHARE-CLONE-FILES]`/`[SHARE-CLOEXEC]`/`[SHARE-EXEC-FAIL]`/`[SHARE-EXEC-SPLIT]`/`[SHARE-COPY] PASS`、`[EXEC-HANDOFF-ROLLBACK]`/`[EXEC-HANDOFF-COMMIT]`/`[EXEC-FD-HANDOFF]`/`[EXEC-STDIO-RESTORE]`/`[ONE-ABI-STATE]`/`[NATIVE-STARTUP] PASS` 及 `[RES-FD]`/`[RES-HANDLE]`/`[RES-QUEUE]`/`[RES-REG]`/`[RES-ACCOUNT]`/`[RES-DOMAIN]`/`[RES-BATCH]`/`[RES-SHARE]`/`[RES-INFLIGHT]`/`[RES-EXEC-CLEAN]`/`[RES-EPOLL-CAP]`/`[RES-EPOLL-MEM] PASS`。`smoke-native-ipc-chunked`（`FDTABLE_CHUNKED=1`、2 vCPU）另要求 `[SERVER-CHUNK-HIGH]`/`[SERVER-CHUNK-DENSE]`/`[SERVER-CHUNK-MEM] PASS`，并同时要求 `[WAIT-CANCEL-RACE]`/`[WAIT-DESTROY-RACE]`/`[WAIT-MULTI]`/`[WAIT-NESTED] PASS`。`smoke-dual-abi-bench-100k`（`DUAL_ABI_BENCH_100K=1`、2 vCPU）要求 `[A100K-SETUP]`/`[A100K-LINUX-REG]`/`[A100K-NATIVE-REG]`/`[A100K-LINUX-WAIT]`/`[A100K-NATIVE-WAIT]`/`[A100K-MEM]`/`[A100K-RESIZE]`/`[A100K-DUAL]`/`[A100K-NATIVE-SINGLEQ-REG]`/`[A100K-NATIVE-SINGLEQ-WAIT]`/`[A100K-NATIVE-SINGLEQ-MEM]`/`[A100K-NATIVE-HANDLE-REG]`/`[A100K-NATIVE-HANDLE-HIGH]`/`[A100K-NATIVE-HANDLE-CLEAN]`/`[A100K-NATIVE-HANDLE-MEM]` 及 `[A100K-BENCH] PASS`；`smoke-desktop-3000-bench`（1 vCPU、`DESKTOP_TABLE_BENCH=1`）要求 `desktop_reload`/`desktop_lookup`/`desktop_cloexec_sparse`/`desktop_cloexec_all`/`desktop_fork_exec`/`desktop_cross_open`、`DESKTOP_BENCH: fd_boundary`/`mem`/`PASS` 及 `[DESKTOP-TABLE] bytes`/`lock_ns`/`PASS`；`smoke-server-table-bench`（`FDTABLE_CHUNKED=1`、2 vCPU）要求 `server_seq_open`/`server_mt_open`/`server_burst_accept`、`SERVER_BENCH: mt_fairness`/`sparse_dup`/`fallback` 及 `SERVER_BENCH: PASS`。覆盖同一 pipe 的 Linux epoll 与 Native EventQ 并行观察、独立取消、Native 能力配额耗尽后 Linux FD 仍可分配、`nofile=0` 时 `O_CREAT` 不产生文件、O_EXCL/O_TRUNC/目录引用相对路径/O_PATH 的返回码与磁盘结果、阻塞 FIFO 打开被信号打断后端点计数回退与 fd 预留归还、stale 绑定凭据的 copyout 回滚、只读挂载拒绝创建、Landlock 允许/拒绝与释放、首次采样后/挂接后/park 提交前的三处变更屏障、等待超时与目标析构后的弱登记摘除、cancel/队列析构与通知回调并发、同一 EventQ 的三等待者同时唤醒、嵌套 epoll 的两级交付与环拒绝、63/64 槽边界、最后合法编号、soft limit 下调后的高位 fd 访问，以及 fork/CLONE_FILES/CLOEXEC 的表复制与共享、共享表 exec 成功拆分的私有表和选择性 CLOEXEC 清理、unshare 失败时原表与绑定保留、Native 启动 info 的 stdio/根目录/服务端点与根目录相对查找、Linux→Native exec 暂存引用的提交与回滚释放、域内存耗尽与最终退费、成组预留失败不消耗预扣、复制/共享表与共享 VMO 的单次计费、在途传递跨发送者表销毁及接收失败后保留/重试、发送表销毁后接收端点关闭释放队列消息的最后一个引用、A20CKPT1 保存任务后由新进程恢复并保留固定 fd 编号/偏移/内容。等待竞争、生命周期、fd 限额、共享复制与打开回滚测试在 `init_kthread` 的私有 fd 表和任务上下文中运行。Native-only 构建以 `python3 tools/a20 build qemu-riscv32-mcu` 验证；`KEYRING_IMPL=rust` 的门限只对带 Linux syscall 面的非 MCU 配置生效，MCU Native-only 镜像不受影响。仍未自动化的目标项：服务器分块表只做了 5k 连续 fd/100k 与最后合法编号，不是长期高连接压力；设计引用的 `5317c5a6` 历史基线不在当前 checkout，故仅有当前工作树基线差分、未生成旧版本可恢复对比。`smoke-native-futex` 的 `NATIVE_SPAWN_ERROR: 02` 已定位为测试夹具仍把 version 3 当未知版本（内核实际接受 v1–v7），探针改为 version 8 后 `NATIVE_FILES`/`NATIVE_ATOMIC32`/`NATIVE_FUTEX` 全部 PASS；该项不再属于未修复缺口。

`[QUOTA-ISOLATION]` 仍保留为低层表独立性检查：把 Native handle quota 置零不会误伤同一内核测试任务里的 Linux `vfs_open`。它验证的是两张表的存储/账本没有共享计数，而不是要求真实进程长期同时持有两张表；运行时模型由 `[ONE-ABI-STATE]` 和 exec 转换约束。
