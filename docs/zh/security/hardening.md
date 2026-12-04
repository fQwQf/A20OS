# A20OS 安全加固状态

本文档定义 A20OS 安全加固规范与控制面契约。系统接口规范与验证测试详见 [安全候选验收](release-acceptance.md)。系统在 RISC-V 64 等架构上落地了 Landlock 访问控制子集、W^X 内存防护以及面向能力的资源隔离。

## 诚实性原则（fail-closed）

> 未实现的能力**必须报告「不存在」，绝不能伪造输出**。

这是 A20OS 对安全相关接口的第一原则。理由不是洁癖，而是失效模式的不对称：

一个**缺失**的能力，调用方会得到错误并走降级路径。一个**返回成功的桩**，调用方无从察觉，会带着错误信念继续执行；而且往往正是它最脆弱的地方在相信内核。

历史实现中对伪桩和未闭合项的集中修正如下：

| 接口 | 修复前的行为 | 现在 |
|---|---|---|
| `AF_ALG` sha256 | `0xa5^i` 异或折叠的伪摘要 | `bind()` 返回 `-ENOENT` |
| `AF_ALG` cbc(aes) | 明文原样返回（恒等函数） | 同上；无 provider 时不产生任何数据 |
| `setsockopt(SO_BINDTODEVICE)` | 返回 0，选项被丢弃 | 返回 `-EOPNOTSUPP` |
| `getsockopt(TCP_CONGESTION)` | 报 `cubic`，实际只有 lwIP Reno | 报 `reno` |
| `getsockopt(TCP_INFO)` | 写 1 字节状态、其余清零 | 返回 `-EOPNOTSUPP` |
| `fsync()` | 只到设备易失写缓存，断电可丢 | 走到设备 flush（见下「存储持久性」） |
| `/proc/<pid>/io` | `rchar` 打印 CPU ticks | 真实 I/O 计数 |
| `/proc/loadavg` | 常量 `0.00 0.00 0.00 1/64 1` | 真实 1/5/15 分钟 EMA |
| `/proc/pressure` | 算出 avg60/300 后打印 `0.00` | 三档均值均真实输出 |
| `reboot()` | 无任何权限检查 | 要求 `CAP_SYS_BOOT` |
| `prlimit64(pid, ...)` | 丢弃 `pid`，只能操作自己 | 支持跨进程，受权限约束 |
| `setrlimit(未实现项)` | 返回 0 | 返回 `-EINVAL` |

`make check-honesty-policy` 以否定断言锁定上述性质和安全子系统的关键 21 条不变量：凭证投影只能从受控出口写入（字段赋值、整体结构体赋值、`++/--` 与 `memcpy/memset` 批量写入都会被识别）、授权必须走 `proc_has_cap*()` 而不是裸 euid/uid（含 `0U`/`!cred.euid` 变体）、DAC 的 owner/group/other 选择只能由 `sec_dac_may()` 完成（裸 `mode >>`、`st_mode >>`、`>>=` 都会被拒绝）、审计读取与 envelope 管理必须检查 capability、快照链满后必须 fail closed（覆盖能力判定、Native channel 发送/`last_*` 元数据与 SysV/POSIX IPC 创建归属）、`SO_PEERCRED` 必须发布 effective id、authd 必须多路复用且 CLI 不得恢复本地 shadow 旁路。`check:` 同时依赖 `check-honesty-policy` 与 `check-security-host`；其中 `fixed-rust-c-fallbacks` 禁止已固定为 Rust 的 IPC 子系统重新长出 C 回退体或零体 `ifeq/else`。它检查这些反模式不会重新出现，而不只是检查某个标记字符串存在。`--self-test` 会逐条把回归注入临时副本并要求门禁非零退出，因此“门禁通过”不能由一个空检查器伪造。`make check-security-host` 则把 C 的 auth/DAC 与 Rust 的 cred_state/userns/landlock/seccomp/envelope/keyring 宿主单测收进同一入口。

一条推论适用于所有枚举型接口：未被显式处理的取值应各自返回 `-EOPNOTSUPP` 或 `-EINVAL`，禁止落入统一的 `return 0` 兜底。否则下一个新增的取值会自动被兜底吞掉，这正是 `SOL_SOCKET` 曾发生的事。

## 已落地


| 特性 | 实现 | 验证 |
|---|---|---|
| 用户指针校验 | `kernel/mm/mm.c` 的 `copy_from_user`/`copy_to_user` 统一入口：范围检查（`user_range_ok`，防回绕）+ 逐页 PTE_V/PTE_U/可写校验 + COW 折断；无 KERNEL_DS/set_fs 模式 | 全部 syscall 路径强制经过 |
| 监督模式访问防护 | x86_64 `x86_64_enable_smep_smap()`（CPUID leaf 7 门控 CR4.SMEP/SMAP，`trap_init` 每 CPU 调用）；aarch64 `aarch64_enable_pan()`（ID_AA64MMFR1_EL1.PAN 门控 SCTLR_EL1.PAN）；riscv64 用户 trap 入口显式 `csrc` 清除 SUM 位（保持 SUM=0，不只是"从未置位"）。内核不直接解引用用户 VA。Linux ABI 与 Native ABI 的用户指针访问统一经 `copy_from/to_user` 的直映射拷贝辅助（Native net 的 bind/connect/accept/getname 原先把裸用户指针交给核心层解引用，已改为内核缓冲暂存 + copy 进出），故无需 stac/clac 窗口 | `smoke-x86_64`/`smoke-aarch64`（默认 CPU 空操作路径）；`-cpu max` 完整引导到 shell 无 fault（防护实际生效路径）；`smoke-riscv64`/`smoke-abi-linux` 验证 riscv64 无隐藏直接解引用 |
| 用户态 W^X | `kernel/mm/wx.c` 单一策略 `mm_wx_filter_prot()`，mmap/mprotect/ELF 装载全路径过滤；默认 off；cmdline `a20.wx=deny` 拒绝 RWX（-EACCES），`strip` 剥离写权限 | RV64 MMU 使用 VMO 持有 RX 信号 restorer，权限上限 RX；deny 下 `smoke-wx-aslr` 的 workload、shell 返回与显式 poweroff 均 PASS，见当前验收表 |
| 内核自身 W^X（KXAN） | `kernel/arch/{riscv64,x86_64,aarch64}/mm/kwx.c`：`arch_kernel_wx_finalize()` 在 `mm_init()` 后把引导大页旁路重建为 text=ROX/rodata=RO/data=RW+NX、直映射 NX；drvmod 模块 text=RX（`arch_kwx_module_protect`）；aarch64 根据板级策略设置 SCTLR_EL1.WXN | 启动自检（`mm_query_leaf` 四点断言，失败 panic）+ `[KXAN]` 日志行；smoke-riscv64/abi-linux/x86_64/aarch64 + smoke-smp-bringup（2 核）全 PASS。边界见 `docs/zh/security/kernel-wx.md` |
| ASLR | `kernel/mm/aslr.c`：栈顶向下页对齐偏移（64 位 10 位熵，受 vdso_layout 约束）、mmap 基址 per-process 随机（64 位 20 位熵）、brk 起始随机偏移；PIE 基址原有 11 位熵。fork 继承布局（Linux 语义） | `wx_aslr_test`：两次 exec 栈/mmap 地址不同；`cat /proc/self/maps` 两次运行 `[stack]` 区间不同 |
| 内核栈 canary | `kernel/core/stack_protector.c`：`__stack_chk_guard`（熵池就绪后随机化）+ `__stack_chk_fail`；`-fstack-protector-strong` 默认开（`CONFIG_STACK_PROTECTOR`） | 全架构零警告构建；smoke 无 stack smashing |
| seccomp | `kernel/security/seccomp.c`：cBPF verifier + STRICT/FILTER 模式 + fork 继承，挂在 syscall 主路径。默认不施加；测试进程主动安装 | RV64 WX deny 下 `sandbox_test` 的 ERRNO、允许、fork/exec、过滤器栈、SIGSYS/TRAP、no_new_privs、setid、dumpable/ptrace 全部 PASS |
| capabilities | 41 个 Linux capability 编号（0..40）定义于 `kernel/include/proc/proc.h`；`proc_has_cap()` 以初始用户命名空间为作用域，`proc_has_cap_in_ns()` 供命名空间内资源使用；`userns_capable()` 是唯一的作用域判定 | Rust 单测 `userns_policy`、`cred_state`；`smoke-userns` |
| `/proc/<pid>/pagemap` 访问门 | 逐条 PFN 记录曾对任意 uid 可读（`procfs_fread` 中唯一漏掉 `proc_task_may_access` 的 per-pid 读取器），可击穿用户态 ASLR 并暴露内核直映射布局 | 已加归属检查，跨 uid 读返回 `-EACCES`；`/proc/<pid>/auxv` 同样受 `proc_task_may_access()` 保护 |
| 权限门：reboot/poweroff | `sys_reboot` 的每个出口都会终止机器，而 magic 是公开 ABI 常量而非密钥 | 只要求 `CAP_SYS_BOOT`（不再有 `euid==0` 兜底）；kexec、Native `system_reboot` 同规则 |
| 资源限制 | `RLIMIT_STACK/CORE/NOFILE/AS/NPROC/RTPRIO` 均保存软硬两份；抬高硬限制需要 `CAP_SYS_RESOURCE`，`getrlimit` 返回真实 `(soft, hard)`；AS/NPROC 在 mmap/fork 路径强制 | Rust 单测 `rlimit_policy` |
| IPC DAC | SysV SHM/MSG/SEM 与 POSIX MQ 均保存 creator uid/gid/mode；`shmat`、`msgsnd/msgrcv`、`semop/semctl`、`mq_open/unlink` 按属主/组/other 位判定，`IPC_RMID/IPC_SET` 要求属主或 `CAP_IPC_OWNER/CAP_SYS_ADMIN` | Rust 单测 `sysv_shm/sysv_msg/sysv_sem/posix_mq` |
| 网络控制面 | `SIOCSIFADDR/NETMASK/MTU/FLAGS` 要求初始命名空间 `CAP_NET_ADMIN`；`AF_PACKET`（含 `SOCK_DGRAM`）要求 `CAP_NET_RAW`；IPv6 绑定同样检查 `<1024` 特权端口；`SO_REUSEPORT` 要求同 euid；`NETLINK_KOBJECT_UEVENT` 发送要求 `CAP_NET_ADMIN`；路径型 `AF_UNIX` connect/sendto 走 VFS `W_OK` 检查 | 代码审查 + 内核构建 |
| 挂载安全标志 | `VFS_MOUNT_NOSUID/NODEV/NOEXEC` 进入 `mount_t::flags`，`mount(2)`/`fsmount(2)` 传入后在 exec、open、mount 创建路径强制；`mount(2)`/`umount2(2)`/`open_tree(2)` 要求 `CAP_SYS_ADMIN` | 内核构建 |
| exec 凭证边界 | `AT_SECURE` 由 id 变化或实际生效的 set-id 位计算；`AT_UID/EUID/GID/EGID` 发布执行后的真实值；`nosuid` 挂载、被 ptrace、目标 id 未映射三种情况抑制提权；无执行位的 `#!` 脚本不再可执行。exec 同时只读解析 revision-2 `security.capability`（permitted/inheritable + effective flag），由 `plan_exec_creds()` 统一计算 `pP'=(pI&fI)\|(fP&bounding)` 与 effective；不支持/越界值不授予能力 | Rust 单测 `elf_core`（`creds_*`、85 项）；`FILE_CAPS_HOST`；QEMU `FILE_CAP_PROBE` |
| MLS（Bell-LaPadula） | `kernel/include/security/mls_ceiling.h` + `ipc/mls.h`：8 级分类 + 16 位 category 集；handle 查找按 rights 判定 no-read-up / no-write-down，READ+WRITE 需分类相等；标签提升按 dominance 只增不减；每个 handle table 有创建时固定的 `clearance_ceiling`，`task_spawn` v5 只能收窄父 ceiling，`security_set_context` 越界返回 `A20_ERR_ACCESS`；spawn/clone/channel 传输保留分类。另由 `security/biba.h` 提供 4 级完整性，channel send 执行 no-write-up | `MLS_CEILING_HOST`；`BIBA_INTEGRITY_HOST`；`MLS_CEILING_PROBE`（ceiling 负向 + 低完整性→高完整性 channel 拒绝）；Rust 单测 `handle_slot`、`channel_send`、`mutate_state` |
| 用户与认证 | `/etc/passwd`/`group`/`shadow` + `/etc/login.defs` + `/etc/a20/auth.conf`；`user/lib/a20auth/` 提供 SHA-512 crypt、常量时间校验、密码老化、失败限流、原子数据库写入；密码校验只经 `a20-authd`；`a20-login` 为 0700（init 启动）、`a20-su` 为 0755 的非 setuid broker 客户端、`a20-passwd`/`a20-authd` 为 0755，`a20-useradd/userdel/groupadd/usermod` 仅 root。`/bin` 中 04755 数量为 0。RAMFS 与 server world 共用 `a20-auth` 包和同一 daemon；单一 Rust svcmgr 通过 `/etc/a20/services.conf` 的 Linux-daemon 服务类托管 authd。Native session broker 用 `task_spawn` v6 创建已降权会话，并应用 auth.conf 编译出的 cap_bounding/rlimit/Landlock/MLS ceiling 基线。Dropbear 密码 SSH 经 LD_PRELOAD shim 调用 authd，不读真实 shadow | `AUTH_HOST_TESTS`（含 policy compile）；`SERVER_LOGIN_PROBE: PASS`（firstboot、单路径、login/broker 的 `CapBnd=0`/NOFILE 512/AS 512MiB、root↔user su、错误密码拒绝、无 04755、错误/正确密码 SSH + authd 审计、svcmgr crash/restart）；`RAMFS_CONSOLE_PROBE: PASS`（含 su 与无 04755）；见 [user-model.md](user-model.md) |
| 会话策略编译器 | `/etc/a20/auth.conf` 的 `session_cap_bounding`/`session_rlimit_*`/`session_landlock_*`/`session_mls_ceiling` 由 `a20_auth_session_policy_compile()` 编译为 `a20_session_policy_t`；authd 协议 v5 的 `VERIFY` 和 `SESSION_POLICY` 将账户身份与编译结果一起返回；login 用 `setrlimit`+`PR_CAPBSET_DROP`+Landlock syscalls+`A20_SESSION_PR_MLS_CEILING`，broker 用 spawn v6 原子应用 | 普通账号默认 cap_bounding 0、NOFILE 1024/NPROC 256/AS 1GiB/CORE 0/STACK 8MiB、MLS ceiling level 2、Landlock 示例 WRITE_FILE；root 豁免；QEMU 断言 login 与 su 两条路径的 allow/deny 与 `MlsCeil=00000002` |
| 会话凭证转换 | login 执行 `setgroups` + `setresgid` + `setresuid`；su 由 broker 的 `task_spawn` v6 在内核设置目标 uid/gid、空 capability 和空附加组，再由 session-exec 构造环境并 exec；两者都拒绝禁用 shell 越权覆盖以及 setuid/setgid/group-world-writable shell | QEMU `a20-su -c id`（root→user→root）、`a20-login --stdin`；audit 日志 |
| 审计 loginuid | `task_t::loginuid` 跨 fork/exec 继承；`/proc/<pid>/loginuid` 可读写；仅初始 user namespace 可写，已设置值或他人任务需 `CAP_AUDIT_CONTROL` | dev shell `echo 0 > /proc/self/loginuid`；认证控制台登录后 `cat /proc/self/loginuid` |
| 服务总线认证 | `channel_peer_creds` 返回**每条消息**的发送者 pid/uid/euid/gid/egid（内核在 send 时捕获，recv 时发布）；registry 使用私有 reply 端点，查询按受保护清单中的 `allow_uid`/`allow_gid`/`allow_caps` 过滤；`A20_REG_OP_MINT_DIRECT` 在同样准入后返回收窄 `A20_RIGHT_*` 且带 op/TTL 预算的端点句柄；svcmgr 以清单声明的独立 uid + 最小 capability 集启动 rtcd/echod/ufsd，`/etc/a20/services.conf` 在加载期校验 root:root、0644、组/其他不可写 | svcmgr host 单测 20 项（含 manifest argv）；`SVCMGR_MANIFEST_HOST: PASS`；QEMU `NATIVE_REGISTRY: PASS`（含 mint rights/budget 与 minted-handle spawn；Rust supervisor） |
| Landlock 目录变更 | `unlink`/`rmdir`/`rename`/`link` 经 `VfsMutateOps.landlock_parent` 或 VFS 入口检查 REMOVE_FILE/REMOVE_DIR/REFER；与 open/mkdir/mknod/symlink/truncate 共用规则集 | Rust 单测 `mutate_state` |
| 安全不变量门禁 | `make check-honesty-policy`：否定断言锁定诚实性反模式与凭证/能力/审计/authd 不变量；`--self-test` 逐条注入回归 | `make check-honesty-policy` 的 self-test 通过；改回旧行为会非零退出 |
| 安全宿主单测入口 | `make check-security-host`：C 的 auth/DAC 与 Rust 的 cred_state/userns/landlock/seccomp/envelope/keyring 单测 | 该目标在 `make check` 中运行；见 [user-model.md](user-model.md#8-验证) |
| IOMMU/DMA 隔离 | RISC-V IOMMU per-device domain 动态 claim/map/unmap + fault queue 按 devid 归属（fail-closed），每 domain 唯一 PSCID 防止 IOTLB 跨设备别名，`/proc/a20/iommu` 计数器 | `smoke-iommu-udriver-isolation`（授权内成功/窗口外 fault 被消费并阻断）、`smoke-iommu-multidevice`（两设备各自域，一个 fault 不影响另一个） |
| UBSan | 开发 profile 默认 `-fsanitize=undefined`（bringup/benchmark 关闭） | 全部 smoke |

## 存储持久性

`fsync()` 此前只保证「数据到达设备」，而设备的易失写缓存仍会在断电时丢失内容：即向调用方承诺了它无法兑现的持久性。对服务器上的数据库而言这是第一红线：被告知已提交的事务可能在断电后消失。

现状：

- `block_dev_t` 新增可选 `flush` 原语（`kernel/include/drivers/block/block_dev.h`）。指针为 NULL 明确表示「无持久性保证」，而非「尚未实现」。
- `bcache_sync_common()` 在写完数据之后、且在缓存锁之外调用它。
- 实现：virtio-blk 的 `VIRTIO_BLK_T_FLUSH`（按 virtio-blk 1.1 5.2.6 只挂 header + status，不带数据描述符）、loop 转发到 backing file 的 fsync、 AHCI 的 `FLUSH CACHE EXT`（0xE7，LBA=0xFFFFFFFF + count=0 表示全盘刷新）。
- **易复发点**：`fs/mount_setup.c` 的 `partition_block_dev` 与`class_block_dev` 两层包装原先只转发 read/write 而不转发 `flush`。由于所有挂载都位于分区之上，这会静默剥离整个文件树的持久性能力。现已修复；新增包装层时必须转发全部能力。

验证入口：`make smoke-fsync-durability`（virtio-blk）与 `make smoke-ahci-ich9`（x86_64 QEMU q35 挂 `-device ich9-ahci` + `ide-hd`，ext4 落在该控制器上）。两者都断言 `block_flushes` 计数器确实增长，而非仅检查 `fsync()` 返回 0。后者在修复前同样返回 0，所以只检查返回值等于什么都没验证。

未覆盖：AHCI 中断路径的运行验证**已在 QEMU 上拿到**——`make smoke-ahci-ich9` 实跑 PASS（日志 `build/smoke/ahci-ich9-x86_64.log`，`FSYNC_TEST: PASS` 且 `ahci_irq_completions > 0`）。**真实 SATA PHY 上的中断送达仍无任何证据**，AHCI 也仍只走 INTx、没有 MSI-X 路径（详见 server-readiness.md 第一节「仍缺」）。ext4 已有可写 JBD2 ordered journal 并通过 `make smoke-ext4-journal` 的崩溃注入门禁；仍未覆盖的是文件数据块本身的校验和（`crc32c` 只覆盖 JBD2 日志与 ext4 元数据），见 server-readiness.md。

## 已评估、暂缓或进行中的项

### KASLR（暂缓，前置重构成本大）

内核链接地址固定（如 riscv64 `VIRT_BASE = 0xFFFFFFC080200000`）。真 KASLR 的障碍不是代码重定位（`-mcmodel=medany` 的文本基本可搬），而是直映射偏移 `PAGE_OFFSET` 是编译期常量并在全内核内联使用（所有 `pa + PAGE_OFFSET` 形式的直映射访问、外设 MMIO 基址、页表遍历宏）。可行路线：先把 PAGE_OFFSET 变成 per-boot 运行时变量（所有引用点收编为 `phys_to_virt()` 类访问器），再在入口汇编按熵源随机选取偏移并重建引导页表。这是一次横跨 arch/mm/drivers 的大型重构，收益主要在远程内核信息泄漏威胁模型下；当前威胁模型（研究型 OS、无远程攻击面压力）下暂缓，先完成直映射访问器化作为前置。

### 内核栈 guard page（未做，替代缓解已部分就位）

内核栈是 kmalloc 对象（`kernel/proc/fork.c`），相邻对象间无隔离页。在 slab 体系下加 guard page 需要分配器支持（对齐翻倍分配 + 底部页取消映射），成本中等。已有的替代缓解：栈 canary（已落地）、slab 大块尾部哨兵（`kernel/mm/slab.c`）、trap 入口 sp 双界校验（取证硬化的一部分）。guard page 仍是深度防御缺口，待内存损坏根因收口后评估。

### loongarch64 / ppc64le（已退休）的监督模式访问防护（硬件机制缺口）

LoongArch 无 SUM/PAN 等价 CSR 机制；历史 `ppc64le` 移植（已从源码树移除）的 KUAP（AMR/IAMR）需要 key 管理体系，均未实现。LoongArch64 当前依赖直映射拷贝集中化 + 软件权限校验，与 SMAP 前的 x86 形态相同。

### user namespace（已实现，nsproxy 已收口）

`kernel/security/userns.c` 提供完整的 user namespace：`unshare(CLONE_NEWUSER)`与 `clone(CLONE_NEWUSER)` 创建命名空间，`/proc/<pid>/{uid,gid}_map` 与`setgroups` 由父命名空间写入，`setns(2)` / `listns(2)` 支持 user 类型，`/proc/<pid>/ns/user` 已实现。门禁 `smoke-userns`。

`task_t::cred` 存**全局**（宿主）id，在 syscall 与 procfs 边界翻译，与 Linux 的 `kuid_t`/`kgid_t` 同构；未映射的全局 id 呈现为`USERNS_OVERFLOW_UID/GID`（65534），文件属主判定另用`userns_kuid_mapped()` 区分"无表示"与"恰好是 65534"。

能力作用域集中在 `userns_capable()` 一处：自 `@ns` 沿 parent 链上溯，只有正好落到调用者自己的命名空间时才按其 `cap_effective` 判定；越过自己的层级即为拒绝。**没有**"创建者对父命名空间保有权限"这一条——加上它就等于任何用户都能靠 `unshare -U` 拿到宿主 root。`proc_has_cap()` 现在以初始命名空间为作用域，因此 `unshare(CLONE_NEWUSER)` 得到的满能力位不会投影到任何宿主资源上；凭证变更（setuid/setgid）使用调用者自己的命名空间，容器 root 仍可在其映射范围内切换 id。

无特权的例外只有一条，且必须由写入者本人发起：恰好一段、长度为一、映射自己的 id（`unshare -U; echo $USER > /proc/self/uid_map`）。此外：

- `a20_userns_validate_extents()` 校验父映射是否覆盖**整个** `[plower, plower+count)` 区间，而不只是起点；
- 每个 `uid_map`/`gid_map` 只允许写入一次（第二次返回 `-EPERM`），杜绝已授权 map 的后续追加；
- `/proc/<pid>/{uid,gid}_map` 的属主按目标进程 euid/egid 动态呈现，写入路径额外要求 `proc_task_may_access()`。

capabilities 本身实现了传统 41 个编号（`CAP_CHOWN`..`CAP_CHECKPOINT_RESTORE`）。`nsproxy` 已作为任务私有、引用计数的 mnt/pid-for-children/user 三元组落地：Linux `setns()` 仍受 ABI 限制一次只接收一个 fd，但每次 join 只改代理内的对应成员；Native `A20_NS_PROXY` 和 `ns_apply` 用一次调用原子安装整个三元组。安装前先取得 source 与全部成员引用，失败只可能发生在触碰任务字段之前，因此不会出现“mnt 已切、user 未切”的半隔离状态。

### user namespace 的引用模型

每个命名空间持有 parent 的一份引用（在 `g_userns_lock` 下取得），`task_t::user_ns` 持一份，字段为 NULL 表示初始命名空间（静态钉住）。释放只发生在真正的 task teardown：新拆出的 `fdtable_release_files()`把"交出描述符表"和"task 消失"分开，因为 `fdtable_share()`（线程共享表）原先走 `fdtable_close_all()`，会在一个活着的 task 上清空 mntns / pidns / userns 指针。

## 仍未闭合与已知边界

以下为当前实现边界与尚未闭合的缺口（详细认证/会话缺口见 [user-model.md](user-model.md#9-明确未覆盖)）：

- **认证与会话**：
  - 认证只读本地 `/etc/passwd`/`/etc/shadow`（无 PAM/NSS/LDAP、`/etc/gshadow` 与密码历史），账户管理工具仍以 root 直接写账户文件；`/etc/a20/auth.conf` 的 `session_*` 仅支持全局键，未按用户/组/服务覆盖（root 豁免）。
  - `a20-su` 通过 Native broker 使用 `task_spawn` v6（v7 另加 Biba 完整性），不携带 `/etc/group` supplementary groups；broker 子进程不在调用者前台进程组，交互式 `su` 的 tty job control 仍缺 QEMU 门禁。
  - Dropbear 密码 SSH 依赖 `user/svc/dropbear_authshim.c` 的 `LD_PRELOAD` ABI 拦截（仓库内无 Dropbear 源码），缺失 `riscv64-linux-gnu-gcc` 时跳过构建并禁用 SSH；长期应改为源码级 hook 并移除 shim。
- **服务清单与能力**：
  - `/etc/a20/services.conf` 只有一份全局受保护清单，未按 world/租户拆分；Rust `svcmgr` 已具备 `mint` 收窄 `A20_RIGHT_*` + op/TTL 预算并经 `task_spawn` 直投的能力，但会话策略尚未声明具体直投授权列表。
- **命名空间与网络**：
  - Native `ns_apply` 的 `A20_NS_PROXY` 当前仅聚合 `mnt`/`pid-for-children`/`user` 三元组，独立 `NETWORK`/`PID`/`DEVICE` 仍返回 `A20_ERR_NOT_SUPPORTED`；Linux `setns()` 受单 fd ABI 限制一次只切一个成员。
  - Linux `CLONE_NEWNET` 已具备每命名空间接口与 IPv4 FIB 骨架（见 [resource-namespaces.md](../kernel/resource-namespaces.md)），尚无 per-netns lwIP/BSD 协议栈实例，veth 不转发数据帧。
- **强制访问控制与文件能力**：
  - Landlock 每层最多 64 条规则、锚定 `(generation, mnt_id, ino)` 并沿规范祖先链逐级校验，Linux 创建 ABI 仅开放 `READ_FILE`/`WRITE_FILE`/`MAKE_FIFO` 子集，规则不持有 vnode 引用且不覆盖 `mount`。
  - BLP 为进程/端点级 MLS；Biba 提供 4 级完整性并在 `channel_send`/`channel_call` 执行 no-write-up，尚无完整性 ceiling/降级审计与文件系统标签继承策略。
  - 文件能力仅支持 revision-2 `security.capability` 只读解析，不支持 revision-3 rootid、无内核 setcap 写路径与用户态 `setcap`，root 有效 exec 仍按 bounding 处理且镜像中暂未预置 fcaps 工具。
- **凭证与审计**：
  - `task_t::cred` 仍是可写字段投影，授权读取不可变 `sec_cred_t` 快照（取消将所有报告热路径改用同一对象的扩展）；单任务 retired 快照链上限 256 个，耗尽后该任务在能力判定、Native channel 发送与 SysV/POSIX IPC 创建上 fail closed。
  - `kernel/security/audit.c` 为本机有界内存 ring，不防内核内篡改；`user/svc/auditd.c` 与 `a20_auth_audit()` 合流追加 `/var/log/a20-audit.log`（0600），尚无远端汇聚、签名或轮转。

## 加固演进索引

按阶段归纳已并入上表契约的核心演进记录（详细接口以当前源码与前表为准）：

- **基础权限与子系统边界收口**：补齐能力作用域（`proc_has_cap` / `proc_has_cap_in_ns`）、`exec`（`AT_SECURE` / `nosuid` / `noexec` / `#!` `+x`）、VFS/xattr/truncation/chown、网络特权端口与 `AF_PACKET`/RTNETLINK、IPC DAC（creator/mode 与 `shmat(SHM_RDONLY)` 只读上限 `max_prot`）、devfs/cgroupfs/procfs 访问控制、硬软 `rlimit`、Native 设备/MMIO/DMA/hypervisor 权限门与 `kernel/security/dac.c` 统一 DAC 代数。
- **2026-11-29｜凭证快照、认证单路径与无 setuid broker**：落地 `sec_cred_t` 不可变快照与 ambient capability 状态机、`user/lib/a20auth/` 与 `a20-authd` 权限分离（移除 CLI 本地 shadow 旁路，Dropbear 经 `LD_PRELOAD` shim 接入 authd）、`sessiond`/`session_worker`/`session_exec` 消除 `a20-su` setuid，并建立 `make check-honesty-policy` 与 `make check-security-host`。
- **2026-11-30｜MAC、审计合流、单实现收敛与容器化**：安全策略统一收口至 `kernel/security/`（MCU 保留最小无锁桩）；落地 BLP `clearance_ceiling`（spawn v5）、会话策略编译器 + Landlock/MLS（spawn v6）、Biba 完整性（spawn v7）、vnode 锚定与可叠加 Landlock 层、只读 file caps、扩展审计事件 13..20 与 `/var/log/a20-audit.log` 合流、`svcmgr` Rust 单一主实现与受保护清单/capability minting、清除固定 Rust 子系统 C 回退体、落地 `nsproxy`（`A20_NS_PROXY`）与 per-netns 接口/IPv4 FIB 控制面。
- **2026-12-01｜`sec_cred` 缺失 fail-closed 与宿主验证补强**：修复 Native channel 与 SysV/POSIX IPC 在 `t->sec_cred == NULL` 时回退 root 身份的漏洞并纳入第 21 条 honesty 不变量；补齐 `session_worker` 禁用 shell 越权检查、`sessiond` pre-spawn 配额与 `sys_a20_task_spawn` 错误清理；同步 `socket_netlink.rs` `_ns` 单测及 `aarch64` 宿主构建/编译告警。

## C/Rust 双实现边界（明确取消去重）

- **keyring**：C 参考实现已删除，`KEYRING_IMPL` 默认且只允许 `rust`；`keyring_rust_bridge.c` 仅保留任务/锁/slab/fork-exit 的机械桥接。此项完成单一实现。
- **svcmgr**：已收敛为单一 Rust 实现。C `svcmgr.c` 及其构建规则删除，`svcmgr-<tag>` 直接由 `svcmgr.rs` 链接；共享的 `a20_services.idl`、`svcmgr_rust_abi.h`、`svcmgr_manifest_parse.c` 与能力铸造 C 机制仍由 Rust 调用。riscv64/riscv32/aarch64/x86_64 默认 `NATIVE_RUST_SVCMGR=1`；没有 Rust user target 的架构不再产出 supervisor，而不是保留第二份 C 实现。`svcmgr-single-implementation` 门禁检查 C 源不再出现、构建文件不再引用它、host 安全测试只编译 Rust。
- **SysV/POSIX IPC**：`SYSV_SEM_IMPL`/`POSIX_MQ_IMPL`/`SYSV_MSG_IMPL`/`SYSV_SHM_IMPL` 固定为 rust；C 回退体和宏已删除，`fixed-rust-c-fallbacks` 门禁阻止它们回来。
- **凭证对象**：中期设计中的“单一不可变 `cred_t`”被限定为授权判定快照 `sec_cred_t`；把 `task_t::cred` 的 ABI/报告投影也替换成同一对象需要改动 procfs、auxv、审计与大量热路径读取，本项目明确取消该扩展，保留“不可变快照 + 可写投影”的两层结构并记录其边界。

## 熵源说明

`kernel/core/random.c`（xoshiro128+）每 64 次提取混合一次熵源： timer 节拍、内核地址、空闲帧计数、当前任务指针；x86_64 另有 RDRAND/RDSEED（`arch_hw_entropy_sample()`）。riscv64/aarch64 启动早期熵质量有限，ASLR/guard 的不可预测性在真实硬件上依赖时钟噪声，属常见启动期熵不足问题，暂无 virtio-rng 接入。
