# A20OS 安全加固状态

本文档定义 A20OS 安全加固规范与控制面契约。系统接口规范与验证测试详见 [安全候选验收](release-acceptance.md)。系统在 RISC-V 64 等架构上全面落地了 Landlock 访问控制、W^X 内存防护以及面向能力的资源隔离。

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

`make check-honesty-policy` 以否定断言锁定上述性质和安全子系统的关键不变量：凭证投影只能从受控出口写入（字段赋值、整体结构体赋值、`++/--` 与 `memcpy/memset` 批量写入都会被识别）、授权必须走 `proc_has_cap*()` 而不是裸 euid/uid（含 `0U`/`!cred.euid` 变体）、DAC 的 owner/group/other 选择只能由 `sec_dac_may()` 完成（裸 `mode >>`、`st_mode >>`、`>>=` 都会被拒绝）、审计读取与 envelope 管理必须检查 capability、快照链满后必须 fail closed、`SO_PEERCRED` 必须发布 effective id、authd 必须多路复用且 CLI 不得恢复本地 shadow 旁路。`check:` 同时依赖 `check-honesty-policy` 与 `check-security-host`；其中 `fixed-rust-c-fallbacks` 禁止已固定为 Rust 的 IPC 子系统重新长出 C 回退体或零体 `ifeq/else`。它检查这些反模式不会重新出现，而不只是检查某个标记字符串存在。`--self-test` 会逐条把回归注入临时副本并要求门禁非零退出，因此“门禁通过”不能由一个空检查器伪造。`make check-security-host` 则把 C 的 auth/DAC 与 Rust 的 cred_state/userns/landlock/seccomp/envelope/keyring 宿主单测收进同一入口。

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
| 用户与认证 | `/etc/passwd`/`group`/`shadow` + `/etc/login.defs` + `/etc/a20/auth.conf`；`user/lib/a20auth/` 提供 SHA-512 crypt、常量时间校验、密码老化、失败限流、原子数据库写入；密码校验只经 `a20-authd`；`a20-login` 为 0700（init 启动）、`a20-su` 为 0755 的非 setuid broker 客户端、`a20-passwd`/`a20-authd` 为 0755，`a20-useradd/userdel/groupadd/usermod` 仅 root。`/bin` 中 04755 数量为 0。RAMFS 与 server world 共用 `a20-auth` 包和同一 daemon；单一 Rust svcmgr 通过 `/etc/a20/services.conf` 的 Linux-daemon 服务类托管 authd。Native session broker 用 `task_spawn` v4 创建已降权会话，并应用 auth.conf 编译出的 cap_bounding/rlimit 基线。Dropbear 密码 SSH 经 LD_PRELOAD shim 调用 authd，不读真实 shadow | `AUTH_HOST_TESTS`（含 policy compile）；`SERVER_LOGIN_PROBE: PASS`（firstboot、单路径、login/broker 的 `CapBnd=0`/NOFILE 512/AS 512MiB、root↔user su、错误密码拒绝、无 04755、错误/正确密码 SSH + authd 审计、svcmgr crash/restart）；`RAMFS_CONSOLE_PROBE: PASS`（含 su 与无 04755）；见 [user-model.md](user-model.md) |
| 会话策略编译器 | `/etc/a20/auth.conf` 的 `session_cap_bounding`/`session_rlimit_*`/`session_landlock_*`/`session_mls_ceiling` 由 `a20_auth_session_policy_compile()` 编译为 `a20_session_policy_t`；authd 协议 v4 `SESSION_POLICY` 返回同一结果；login 用 `setrlimit`+`PR_CAPBSET_DROP`+Landlock syscalls+`A20_SESSION_PR_MLS_CEILING`，broker 用 spawn v6 原子应用 | 普通账号默认 cap_bounding 0、NOFILE 1024/NPROC 256/AS 1GiB/CORE 0/STACK 8MiB、MLS ceiling level 2、Landlock 示例 WRITE_FILE；root 豁免；QEMU 断言 login 与 su 两条路径的 allow/deny 与 `MlsCeil=00000002` |
| 会话凭证转换 | login 执行 `setgroups` + `setresgid` + `setresuid`；su 由 broker 的 `task_spawn` v3 在内核设置目标 uid/gid、空 capability 和空附加组，再由 session-exec 构造环境并 exec；两者都拒绝 setuid/setgid/group-world-writable shell | QEMU `a20-su -c id`（root→user→root）、`a20-login --stdin`；audit 日志 |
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

未覆盖：AHCI 中断路径的运行验证**已在 QEMU 上拿到**——`make smoke-ahci-ich9`实跑 PASS（日志 `.kernel-build/smoke/ahci-ich9-x86_64.log`，`FSYNC_TEST: PASS`且 `ahci_irq_completions > 0`）。**真实 SATA PHY 上的中断送达仍无任何证据**， AHCI 也仍只走 INTx、没有 MSI-X 路径（详见server-readiness.md 第一节「仍缺」）。ext4 已有可写 JBD2 ordered journal 并通过 `make smoke-ext4-journal` 的崩溃注入门禁；仍未覆盖的是文件数据块本身的校验和（`crc32c` 只覆盖 JBD2 日志与 ext4 元数据），见server-readiness.md。

## 已评估、暂缓或进行中的项

### KASLR（暂缓，前置重构成本大）

内核链接地址固定（如 riscv64 `VIRT_BASE = 0xFFFFFFC080200000`）。真 KASLR 的障碍不是代码重定位（`-mcmodel=medany` 的文本基本可搬），而是直映射偏移 `PAGE_OFFSET` 是编译期常量并在全内核内联使用（所有 `pa + PAGE_OFFSET` 形式的直映射访问、外设 MMIO 基址、页表遍历宏）。可行路线：先把 PAGE_OFFSET 变成 per-boot 运行时变量（所有引用点收编为 `phys_to_virt()` 类访问器），再在入口汇编按熵源随机选取偏移并重建引导页表。这是一次横跨 arch/mm/drivers 的大型重构，收益主要在远程内核信息泄漏威胁模型下；当前威胁模型（研究型 OS、无远程攻击面压力）下暂缓，先完成直映射访问器化作为前置。

### 内核栈 guard page（未做，替代缓解已部分就位）

内核栈是 kmalloc 对象（`kernel/proc/fork.c`），相邻对象间无隔离页。在 slab 体系下加 guard page 需要分配器支持（对齐翻倍分配 + 底部页取消映射），成本中等。已有的替代缓解：栈 canary（已落地）、slab 大块尾部哨兵（`kernel/mm/slab.c`）、trap 入口 sp 双界校验（取证硬化的一部分）。guard page 仍是深度防御缺口，待内存损坏根因收口后评估。

### loongarch64 / ppc64le 的监督模式访问防护（硬件机制缺口）

LoongArch 无 SUM/PAN 等价 CSR 机制；ppc64le 的 KUAP（AMR/IAMR）需要 key 管理体系，均未实现。两架构当前依赖直映射拷贝集中化 +软件权限校验，与 SMAP 前的 x86 形态相同。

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

## 本轮加固（权限边界收口）

以下改动把此前散布在子系统里的"没有检查"变成了一条可审计的默认拒绝链：

1. **能力作用域**：`proc_has_cap()` 只回答"在初始用户命名空间里是否持有该能力"，宿主全局资源（mount、module、reboot、raw socket、ptrace、syslog、设备节点）全部走这里；命名空间内资源（凭证变更）走 `proc_has_cap_in_ns()`。`quota.c` 的 `16 /*CAP_SYS_ADMIN*/` 编号错误已修正。
2. **exec**：`AT_SECURE` 与 `AT_UID/EUID/GID/EGID` 由真实执行后凭证计划生成；`nosuid`、ptrace、未映射 id 抑制 set-id；`noexec` 挂载拒绝执行；无 `+x` 的 `#!` 文件不再可执行，`faccessat2` 也不再伪造 `X_OK`。
3. **VFS**：`symlink`/`mkdir`/`mknod` 补齐只读、父目录 `W_OK|X_OK` 与 Landlock；`truncate`/`ftruncate` 补齐 `W_OK` 与 `EROFS`；`chown` 要求调用者是文件属主；`xattr` 的 `user.*` 要文件读写权限、`system.*/trusted.*/security.*` 要 `CAP_SYS_ADMIN`；`F_ADD_SEALS` 要求可写 memfd，`F_SETOWN*` 按 kill 权限校验目标。
4. **网络**：接口 `ioctl(SIOCS*)`、`AF_PACKET`、IPv6 特权端口、`SO_REUSEPORT` 同 uid、`NETLINK_KOBJECT_UEVENT`、路径型 `AF_UNIX` 全部补上门禁。
5. **IPC**：SysV SHM/MSG/SEM、POSIX MQ 增加 creator/mode DAC 与 `IPC_RMID/IPC_SET` 属主检查；SysV SHM 的 `IPC_STAT` 不再返回伪造的 `uid=0, mode=0666`。
6. **伪文件系统**：devfs 静态节点从全局 `0666` 改为按设备语义分级（`null/zero/full/random/tty/ptmx` 可公开，其余 0600）；cgroupfs 的 mkdir/rmdir 与所有可写控制文件要求 `CAP_SYS_ADMIN`；`/proc/auxv` 要求 ptrace 访问。
7. **资源限制**：软硬限制分离存储并分别强制，抬高硬限制需要 `CAP_SYS_RESOURCE`。
8. **Native ABI**：`fs_serve`、registry claim、MMIO/DMA/IRQ、hypervisor VM 创建补 `CAP_SYS_ADMIN`/`CAP_SYS_RAWIO`。
9. **MLS**：Native handle 表从 3 级标签升级为 8 级分类 + 16 位类别集；`handle_lookup` 在 rights 检查之外执行 BLP dominance（READ 要求主体支配客体，WRITE 要求客体支配主体，READ|WRITE 要求相等），分类提升只增不减，spawn/clone/通道传输保留分类。
10. **服务总线认证**：Native 通道消息携带内核在 send 时捕获的发送者凭证，`channel_peer_creds(2)` 在 recv 后返回该快照；registry 改为每请求私有 reply 端点，不再在共享端点广播服务句柄；svcmgr 按服务的 `allowed_uid` 做准入，并以独立 uid（2/3/4）和最小 capability 集启动 rtcd/echod/ufsd。
11. **Landlock 目录变更**：`unlink`/`rmdir`/`rename`/`link` 通过 `VfsMutateOps.landlock_parent` 检查 `REMOVE_FILE`/`REMOVE_DIR`/`REFER`，与 open/mkdir/mknod/symlink/truncate 使用同一规则集。
12. **用户认证**：新增本地账户/组/shadow 数据库、SHA-512 crypt、密码质量与老化、失败限流、原子账户文件更新；`a20-login`（0700，init 启动）、`a20-su`（0755，session broker 客户端）、`a20-passwd`（0755）与 useradd/userdel/groupadd/usermod 账户管理工具；`/proc/<pid>/loginuid` 记录会话身份；控制台默认启动认证 login，只有显式 `RAMFS_CONSOLE_AUTH=0` 的开发镜像保留无认证 shell。
13. **残留审计修复（2026-11-29）**：`shmat(SHM_RDONLY)` 只读映射与 `IPC_SET`；非 root exec 不再把 permitted 重新激活为 effective、setgid 要求 `S_IXGRP`、exec 的 `X_OK` 检查已打开 inode 并补 Landlock EXECUTE；`kill(0,0)` 与进程组信号检查凭证；login 的过期密码分支执行 securetty；POSIX MQ 按描述符打开方式限制 send/receive；SysV/POSIX IPC 与 `access()` 检查补充组；Landlock 规则集可叠加；`a20_ns_apply` 同步 root `(mount, vnode)` 与 cwd；server init 在 login 缺失时 fail closed；svcmgr 只按 euid 准入。
14. **统一 DAC 与映射保护上限（2026-11-29）**：`kernel/security/dac.c` 提供全内核唯一的 POSIX mode 代数，SysV SHM/MSG/SEM、POSIX MQ、VFS DAC 与无 `AT_EACCESS` 的 `access()` 共用 owner/group/other + 补充组判定；`mm_seg_t::max_prot` 从 Native 专用上限泛化为所有 VMA 的保护天花板，`mprotect`/`mremap` 一律拒绝超出创建时 backing grant 的位，`shmat(SHM_RDONLY)` 与只读 fd 的 `MAP_SHARED` 不能再被 `mprotect(PROT_WRITE)` 升级。
15. **中期重构：安全模块与认证库收拢（2026-11-29）**：landlock/seccomp/keyring/envelope/audit 与 `dac.c` 统一在 `kernel/security/`，对应头文件在 `kernel/include/security/`；认证策略库从 `user/cmds/core/auth/` 迁到 `user/lib/a20auth/`，CLI 只做终端和会话入口。
16. **不可变授权快照与 ambient（2026-11-29）**：`sec_cred_t` 以引用计数、发布后不可变的方式承载安全判定读取的凭证副本，所有 `set*id`/`capset`/`setgroups`/`exec` 原子发布；`PR_CAP_AMBIENT` 全状态机、`capset` 的 ambient 不变式和 exec 的 ambient 通道已实现。
17. **审计闭环（2026-11-29）**：`kernel/security/audit.c` 的有界 ring 记录凭证转换、exec、setgroups 与 Landlock 拒绝；Native `security_audit_read` 和 Linux `SYS_a20_audit_read` 以 `CAP_AUDIT_READ`/`CAP_SYS_ADMIN` 控制读取并返回 `lost` 计数；事件身份与 capability 取自不可变快照。
18. **服务总线 ACL 与 a20-authd（2026-11-29）**：通道发送者凭证扩展为主/补充组 + effective/permitted/ambient caps，svcmgr 支持 uid/组/能力三路静态路由；`a20-authd` 独占 shadow 与限流状态，通过 `SO_PEERCRED` 服务 login/su/passwd，`a20-passwd` 改为非 setuid。
19. **认证/审计复核修复（2026-11-29）**：`SO_PEERCRED` 改为返回连接/`socketpair` 时的 effective uid/gid（`SCM_CREDENTIALS` 仍用 real id），修复 authd 把 real uid 0 当作 root 的提权面以及 setuid 工具被误拒；authd 的 `VERIFY` 对非 root 仅允许本人，accept 循环改为 `poll` 多路复用 + 5 秒请求期限 + 每 euid 连接配额，并在 `listen()` 后发布 ready 标记；login/su 在 authd 模式下也先读限流状态，锁定账号不再进入密码提示；审计读取改查 `CAP_AUDIT_READ`/`CAP_SYS_ADMIN`，事件身份改读凭证快照；凭证快照 retired 链满 256 后不再逐次分配并丢弃，而是清空 live 快照 fail closed，并把仅剩的一个旧快照挂到任务 teardown 释放。server-world 回归：`SCM_STRESS: effective-peercred PASS`、`AUTHD_CRED_PROBE: PASS`（foreign-euid 拒绝 / setuid-tool 允许 / self-only 拒绝 / 两条空闲连接不阻塞 root 校验）、`AUDIT_READ_TEST: PASS`（ambient 非 root 可读，清空后 `EACCES`）、`CRED_STATE_TEST: snapshot-bound PASS`。
20. **认证单路径与安全不变量门禁（2026-11-29）**：`a20-login` 改为 0700（只由 init/`a20-console` 以 root 启动），`a20-su` 当时保留 04755、后续由第 23 条改为 0755；删除 login/su 中 authd 不可达时的本地 shadow 校验/改密旁路，CLI 不再自行更新失败计数，daemon 不可用即 fail closed。authd 协议升到 v2 并增加 `LOOKUP`，login/su 的账户元数据也不再直接解析 passwd/shadow，密码哈希不跨越 socket。新增 `make check-honesty-policy`（20 条否定不变量，`--self-test` 逐条注入回归）与 `make check-security-host`（C auth/DAC + Rust cred_state/userns/landlock/seccomp/envelope/keyring），并接入 `make check`。门禁发现并修复 `kernel/cluster/ssi.c`、`kernel/proc/ckpt_restore.c` 与 `loginuid` 自登记路径的裸 euid 授权，改用 `CAP_SYS_ADMIN`。
21. **authd 服务化与 server world 单认证路径（2026-11-29）**：authd 入口迁入 `user/svc/authd`，新增 `a20-auth` 包并加入 `server.world`；svcmgr 增加 Linux-daemon 服务类（`task_clone` + `execve`，EXITED 事件驱动重启），`--authd-only` 让 server stage-2 只托管 authd。server init 删除 Alpine login/passwd applet、用 a20-login 循环。`SERVER_LOGIN_PROBE: PASS` 额外断言 `A20_SINGLE_PATH_OK`、`SVC_MGR: crash detected name=authd` 与 kill 后 ready 标记重新出现。该实现后来由 Rust svcmgr 承接，C 版退出构建（第 35 条）。
22. **Dropbear 密码 SSH 接入 authd（2026-11-29）**：新增 `user/svc/dropbear_authshim.c`，以 LD_PRELOAD 覆盖 `getspnam()`/`crypt()`：`getspnam` 返回合成 verifier 而非真实 shadow 散列，`crypt` 将密码作为 authd `VERIFY` 发往 `/run/a20-authd.sock`，仅 `A20_AUTH_OK` 才让 Dropbear 比较成功；错误密码/锁定/限流/过期/daemon 不可达均 fail closed。`a20-auth` 安装 `/usr/lib/liba20authshim.so`，server init 恢复 `dropbear -p 22` 并去掉 `-s`；shim 缺失时 SSH 不启动。门禁新增 `server-ssh-authd`，server probe 新增错误/正确密码 SSH 与 `/var/log/a20-audit.log` authd verify 记录断言。
23. **零 setuid su 与 Native session broker（2026-11-29）**：新增 Native `sessiond`/`session-worker`/`session-exec` 与 `/run/a20-session.sock` 协议；`a20-su` 改为 0755 broker 客户端，通过 SCM_RIGHTS 传递 stdio。worker 用 `net_peer_creds` 取内核 attest 的 peer euid，authd LOOKUP/VERIFY 后以 `task_spawn` v4 创建目标 uid/gid、空 capability、空附加组并应用会话基线的会话；`spawn_apply_credentials` 清空组集，shell 校验拒绝 setuid/setgid/group-world-writable。Native recvmsg 支持 SCM_RIGHTS→句柄，新增 `fs_umask` 使 broker socket 为 0777；worker 对半包请求设 5 秒接收期限，sessiond 最多 32 个并发 worker，普通 euid 同时 2 个并预留 8 个 root 槽位。RAMFS 与 server world 都安装 broker，`/bin` 中 04755 数量为 0；server probe 覆盖 root→user、user→root（正确/错误密码）与无 setuid，RAMFS probe 覆盖 su 与无 setuid。门禁新增 `su-session-broker`。
24. **会话策略编译器（2026-11-29）**：`a20_auth_policy` 增加 `session_cap_bounding`/`session_rlimit_{nofile,nproc,as,core,stack}`；`a20_auth_session_policy_compile()` 为普通账号补默认基线并豁免 root。authd 协议 v3 增加 `SESSION_POLICY`；login 用 authd 的编译结果执行 `setrlimit` 和逐位 `PR_CAPBSET_DROP`（CAP_SETPCAP 最后），broker 把同一结果填入 `task_spawn` v4，内核在子进程 runnable 前应用。`CAP_BOUNDING_VALID` 把 bounding 集限制在 0..40，修复 `CapBnd` 高位伪置。QEMU 断言 login 与 su 两条路径的 `CapBnd=0`、NOFILE 512、AS 512 MiB。
25. **受保护动态服务清单（2026-11-29）**：删除 supervisor 的编译期服务数组，统一从 `/etc/a20/services.conf` 加载。加载器用 `handle_stat` 校验 root:root、常规文件、组/其他不可写；解析器是纯 C 的 `svcmgr_manifest_parse.c`（无 SDK/libc，host 单测直接喂字节），支持 `[service NAME]`、`path`/`%ARCH%`、`endpoint_slot`（`rtcd`/`service`/数字）、`ping`（`time`/`echo`/`none`）、`uid`、`gid`/`allow_gid` 组名（按 `/etc/group` 的 `name:password:gid:members` 第三字段解析）、`caps`/`allow_caps` 名称列表，以及 `%A20_UFSD_BLK%` 展开；未知键、未知组、重复节/键、越界 capability、Linux-ABI 声明非 root 主体均 fail closed。Rust 侧同时补齐 `a20_svcmgr_spawn_linux` 和 `--authd-only` 过滤。QEMU 验证 supervisor 输出 `manifest services=4`/`ready services=4` 并通过 `NATIVE_REGISTRY: PASS`；server world 的 `SERVER_LOGIN_PROBE: PASS` 证明 `--authd-only` 清单仍能托管 authd。
26. **最小只读文件能力（2026-11-29）**：`kernel/security/file_caps_parse.c` 只解析 revision-2 `security.capability` 的 64 位 permitted/inheritable 掩码与 `VFS_CAP_FLAGS_EFFECTIVE`，拒绝 revision 1/3、未知 flag、错误长度和超出 0..40 的位；`file_caps.c` 经 `xattr_get_vnode()` 读取，缺失/不支持/畸形都得到 `valid=0`，读路径本身不可能授予能力。`proc_exec` 在同一 opened inode 上读取 xattr 并填入 `a20_elf_cred_input_t`；Rust `plan_exec_creds()` 统一计算 `pP'=(pI&fI)|(fP&bounding)`、`pE'=effective?pP':0`、`pA'=0`，并把 `cap_inheritable` 纳入 CredPlan 后由 `proc_apply_exec_creds()` 发布。`nosuid`、traced、unmapped owner、`no_new_privs` 与 honoured set-id 均抑制文件能力；root 的有效 exec 仍按 bounding 处理。host 新增 `FILE_CAPS_HOST` 与 4 个 `creds_file_caps_*` 单测；QEMU `FILE_CAP_PROBE` 用 root 给 `/bin/file_cap_test` 设置 xattr，uid 1000 子进程得到 `CAP_NET_BIND_SERVICE`，移除后控制子进程不再得到该位。
27. **MLS clearance ceiling（2026-11-30）**：handle table 增加创建时固定的 `security_ceiling`（默认 `(7,0xFFFF)`，保持 v1-v4 行为）；`task_spawn` v5 追加 `clearance_ceiling`/`clearance_flags`，父进程只能收窄自己的 ceiling，且新 ceiling 必须支配子进程继承的父 clearance；`task_clone` 继承父 ceiling。`a20_ht_set_clearance()` 现在是 raise-only + ceiling-bounded，`security_set_context` 在越界时返回 `A20_ERR_ACCESS`，不再静默忽略；`clearance_ceiling` 没有运行期修改 syscall。新增纯策略头 `security/mls_ceiling.h`、`MLS_CEILING_HOST` 和 Native QEMU 夹具 `native-mls-ceiling-rv`/`MLS_CEILING_PROBE`：子进程 ceiling=2 时 level 2 成功、level 3/额外 category/降低被拒，且不能通过再 spawn 把 ceiling 放宽到 3；父进程提高 clearance 后，请求 ceiling=2 的 spawn 被拒绝。
28. **Landlock + MLS 进入会话策略编译器（2026-11-30）**：`a20_session_policy_t` 增加 `landlock_handled`/最多 8 条 `landlock_rules` 与 `mls_ceiling`；auth.conf 支持 `session_landlock_handled`、重复 `session_landlock_rule = <dir>:<mask>`、`session_mls_ceiling`，非法规则被丢弃（更严格），普通账号默认 ceiling level 2、root 豁免。authd 协议 v4 的 `SESSION_POLICY` 返回新字段；login 在 drop 前调用 Linux Landlock syscalls 和 `A20_SESSION_PR_MLS_CEILING`（只允许 CAP_SYS_ADMIN 下单向收窄，写入 task policy），broker 使用 `task_spawn` v6，内核在 child runnable 前用**子进程 root** 将目录规则规范化为全局路径并安装 Landlock 层，同时设置 task policy ceiling。`/proc/<pid>/status` 增加 `MlsClr`/`MlsCeil`；server probe 断言 login/su 均可写 `/tmp`、拒绝 DAC 允许但 Landlock 未覆盖的 `/srv/lltest`，且 `MlsCeil=00000002`；AUTH_HOST_TESTS 校验规则过滤与 ceiling 编译。
29. **svcmgr capability minting（2026-11-30）**：registry 新增 `A20_REG_OP_MINT_DIRECT`；svcmgr 先复用服务查询的 uid/组/能力准入，再通过 `svcmgr_mint_handle` 复制服务端点、按 `requested_rights & endpoint_rights` 收窄，并用 handle temporal budget 附加 op 数与 TTL。接收方通过 `a20_channel_send_rights` 的显式 receiver-rights 掩码获得最终权利；服务端点本身保留完整权利。为让 channel endpoint 可加预算，`SET_TEMPORAL`/`GET_TEMPORAL` 的句柄权限要求从 `CONTROL` 放宽为 `DUP`（时间约束只能收紧，安全等价）。`a20_registry_mint()` 返回的句柄可直接放进 `task_spawn` handle manifest 的固定槽位，子进程无需运行期再查注册表。QEMU `NATIVE_REGISTRY` 新增 `mint rights/budget=PASS` 与 `minted spawn=PASS`，由单一 Rust svcmgr 通过。
30. **Biba 完整性标签（2026-11-30）**：新增纯策略头 `kernel/include/security/biba.h`，4 级完整性（0 untrusted、1 ordinary、2 trusted service、3 critical）。handle table 增加 task integrity，channel endpoint 记录自身 integrity；endpoint 被安装进更高完整性任务时只升不降。`channel_send`/`channel_call` 在 BLP clearance 检查之后、拷贝数据之前执行 Biba no-write-up：发送任务 integrity 小于 peer endpoint integrity 时返回 `A20_ERR_ACCESS`。`task_spawn` v7 追加 `integrity`/`integrity_flags`（参数块 248 字节），只有持 `CAP_SYS_ADMIN` 的监督者能显式设定，未设置时子任务继承父任务；clone 与 flat spawn 同样传播。`BIBA_INTEGRITY_HOST` 覆盖 4×4 写矩阵；QEMU `MLS_CEILING_PROBE` 新增低完整性父进程向高完整性子进程 channel 写入必须被 `A20_ERR_ACCESS` 拒绝，并输出 `MLS_INTEGRITY: PASS`。
31. **Landlock vnode 锚定（2026-11-30）**：vnode 增加单调 `generation`；Landlock 规则从路径字符串改为 `(generation, mnt_id, ino)` 锚点，规则集不再保存路径。执行侧 `landlock_check_object`/`landlock_check_parent` 从解析后的 vnode 沿 `parent` 逐级向上（跨 mount 经 `mnt_mp`）收集祖先链，Rust 策略在单层内 union 锚点、跨层 intersect；文件目标按 canonical path 的实际父目录判定，因此 hardlink 别名不会借用文件 vnode 记住的父目录。rename 锚点后规则随 vnode 生效，旧路径上新建的 inode 不会继承规则；`generation` 防止 inode 号重用误匹配。VFS open/exec/mkdir/mknod/symlink/link/truncate 与 `landlock_parent` 的 unlink/rmdir/rename 全部改用 vnode 检查。Rust 宿主单测覆盖 rename、decoy、generation/mount 不匹配、嵌套 union 与多层 intersect；QEMU 夹具 `native-landlock-vnode-rv` 断言锚点重命名后仍可读、旧路径 decoy 被拒、未覆盖父目录的 hardlink 被拒。
32. **敏感动作审计与最小 auditd（2026-11-30）**：`kernel/include/security/audit.h` 新增事件类 13..20：mount、umount、module load/unload、kexec、ptrace、userns map、netfilter。Linux `mount/umount2`、`init_module/finit_module/delete_module`、`kexec_load/kexec_file_load`、`reboot(KEXEC)`、敏感 ptrace 请求，Native `fs_mount/fs_umount`，procfs uid_map/gid_map/setgroups 写入，以及 netfilter 规则/NAT/conntrack 变更都在成功或拒绝后记录一条事件；netfilter arg0 定义稳定的操作码。新增 `user/svc/auditd.c`：由 `services.conf` 以 `caps = CAP_AUDIT_READ` 托管，只读消费 `security_audit_read`，按 `seq/timestamp/type/result/pid/uid/euid/loginuid/caps/a0/a1` 追加到 `/var/log/a20-audit.log`（0600，O_APPEND），打不开时回退到继承的串口句柄。`--drain` 一次性模式供门禁使用。QEMU 夹具 `native-audit-rv`/`AUDIT_TRAIL_PROBE` 先触发 module load/unload、kexec、ptrace、userns map、失败的 mount 与 netfilter flush，再由仅持 `CAP_AUDIT_READ` 的 auditd 落盘，要求 13..20 全部出现；caps=0 子进程读取被拒，仅 `CAP_AUDIT_READ` 子进程可读。
33. **认证事件与内核审计合流（2026-11-30）**：`user/lib/a20auth/auth_cli.c` 的 `a20_auth_audit()` 不再写 `/var/log/auth.log`，而是以 0600 + O_APPEND + O_NOFOLLOW 追加到 `A20_AUTH_AUDIT_LOG`（`/var/log/a20-audit.log`），与 auditd 写出的内核 ring 记录共享同一受保护文件；authd 的 verify/deny/lookup/session-policy/password-change/firstboot 事件与 login/su 的认证文本因此和 cred/exec/landlock/mount/module/kexec/ptrace/userns/netfilter 事件形成单一时间线。syslog 仍并行输出，便于旧消费端兼容。server probe 改为清空并检查 `authd-verify-ok` 出现在统一日志中。
34. **安全不变量静态门禁强化（2026-11-30）**：`tools/security/check_honesty_policy.py` 的 `cred-projection-write` 规则除字段赋值外，还拒绝整体 `t->cred = ...`、`++/--` 以及 `memcpy/memset/copy_*` 对 `task_t::cred` 的批量写入；`raw-root-authorization` 覆盖 `cred.euid == 0`、`0U/0UL` 与 `!t->cred.uid` 等变体；`dac-mode-shift` 覆盖裸 `mode >>`、`st_mode >>` 与 `>>=`，只允许 `kernel/security/dac.c`。`--self-test` 对这三条规则分别注入 4/3/3 种回归并要求全部被拒绝。`gate-wiring` 进一步要求 `check:` 同时包含 `check-honesty-policy` 与 `check-security-host`，且 honesty 目标必须运行 `--self-test`。
35. **svcmgr 单一主实现（2026-11-30）**：保留 Rust `user/svc/svcmgr.rs` 作为唯一 supervisor，删除 C `user/svc/svcmgr.c` 及其 `targets-native-services.mk` 构建规则；`RUST_USER_SVCMGR_BIN` 直接指向规范路径 `svcmgr-<tag>`，`stamps.py` 删除 C/Rust selector 与 `svcmgr-c-<tag>` 参考产物。共享的 `svcmgr_manifest.c`/`_parse.c`/`svcmgr_mint.c` 继续作为 C 机制由 Rust 调用，因此不是把策略实现搬回 C。`NATIVE_RUST_SVCMGR` 在 riscv64/riscv32/aarch64/x86_64 默认 1；无 Rust user target 的架构不再产出 svcmgr。宿主门禁只编译 Rust supervisor；新增 `svcmgr-single-implementation` 规则检查 C 源不存在、构建文件不再引用 C 源、Rust 产物占据规范路径、host gate 仍编译 `svcmgr.rs`。QEMU `NATIVE_REGISTRY` 在默认构建下 PASS。
36. **Makefile 与固定 Rust 回退清理（2026-11-30）**：删除 Makefile 两处零体 `ifeq ($(PROFILE),mcu) / else`（NET_STACK=none 校验与 security 源过滤），改成等价的 `ifneq ($(PROFILE),mcu)`；keyring 已是 Rust-only，移除对已删除 `keyring.c` 的 filter-out，bridge 改为无条件链接。审计 `#ifndef CONFIG_*_RUST` 后，删除 `sysv_sem.c`、`sysv_msg.c`、`sysv_shm.c`、`posix_mq.c` 中不可达的 C 回退体（约 1000 行）及对应四个无条件 `CFLAGS += -DCONFIG_*_RUST`；这些子系统在 Makefile 校验中已固定 rust。仍有 C 回退的 `ALARM_TIMER_RUST`（MCU）、`PROCESS_VM`、`HANDLE_SLOT_TRANSITIONS`、`LINUX_SCM/MMSG`、`NET_SOCKET_QUEUE`、`VIRTIO_BLK_CORE`、ext4/eventpoll 等保留，因为 selector 仍允许 c 或 MCU 需要该实现。新增 `fixed-rust-c-fallbacks` 不变量：固定 Rust 文件不得再出现对应 `#ifdef/#ifndef`，Makefile 不得恢复零体分支、`keyring.c` 过滤或四个 IPC config 宏。
37. **`kernel/security/` 凭证与 user namespace 收口（2026-11-30）**：`cred.c`、`cred_state.h/.rs`、`userns.c`、`userns_policy.rs` 从 `kernel/proc/` 迁入 `kernel/security/`；`rust-kernel.mk` 的 cred_state/userns_policy 源路径、Rust 依赖头、Makefile 的 Rust 对象链接条件、honesty gate 的 CRED_WRITE_ALLOW/快照规则和宿主测试入口同步更新。富内核仍编译完整 `security/userns.c` 并链接 `userns_policy.o`；MCU trim 不再编译 userns.c，改由 `kernel/security/security_mcu_stub.c` 提供 identity 映射、init namespace 和 capability 转发的无锁桩，保留 scheduler/task 的链接面而不拉入 namespace registry、map writer 和 sec_cred 快照。该桩在普通内核中被 Makefile filter-out，避免与真实实现重复定义；MCU 的 keyring Rust 构建/ABI 校验也按 PROFILE=mcu 跳过（MCU 无 keyring）。

38. **nsproxy 与原子多命名空间切换（2026-11-30）**：新增 `kernel/proc/nsproxy.c` / `kernel/include/proc/nsproxy.h`。每个任务持有私有 `nsproxy_t`（引用计数），聚合 `mnt_ns`、`pid_ns_for_children`、`user_ns`；任务自身 `pid_ns`/`ns_pid[]` 仍独立，因为 `setns(CLONE_NEWPID)` 只影响子进程。`nsproxy_apply()` 先 pin source 与全部成员，再在 `nsproxy_lock` 下一次性替换三个成员并释放旧引用，失败只可能发生在任务字段改变之前。`task_t` 的 mnt/user/pid-for-children 字段与 mntns/pidns/userns 的 fork/unshare/join/release 路径全部改为经代理；`fdtable` teardown 最后释放代理。Native ABI 新增 `A20_NS_PROXY`（类型 4）与 `A20_NS_PROXY_NEW_{MNT,PID,USER}`：`ns_create` 可快照当前三元组并按位创建新命名空间，`ns_apply` 要求 `CAP_SYS_ADMIN` 后一次安装整个 bundle。procfs 补齐命名空间 magic-link 的 `readlink`，返回真实 `mnt/pid/user/...:[ino]`。宿主单测 `NSPROXY_HOST` 覆盖引用平衡、capture 独立性、三成员原子替换与非法请求 no-op；QEMU `native-nsproxy-rv`/`NSPROXY_PROBE` 要求 caps=0 子进程被 `A20_ERR_ACCESS` 拒绝且三个 inode 均不变，随后父进程一次 `ns_apply` 后三个 inode 全部改变。

39. **per-netns 接口/路由骨架（2026-11-30）**：新增 `kernel/net/core/netns.c` / `kernel/include/net/netns.h`。非初始网络命名空间持有独立状态：down 的 loopback（127.0.0.1/8）、最多 8 个接口和 32 条 IPv4 路由；`resource_namespace_t::netns` 在资源命名空间析构时注销并释放，跨域 veth 对端在另一域销毁时自动 detach。rtnetlink 控制面接入 `RTM_NEWLINK`（`dummy`/`veth`，解析 `IFLA_LINKINFO`/`VETH_INFO_PEER`）、`RTM_SETLINK`（`IFLA_NET_NS_FD`/`IFLA_NET_NS_PID` 移动端点）和 `RTM_DELLINK`；MTU、flags、IPv4 地址和路由按当前网络命名空间分派，非初始 ifindex 不能再改写初始后端的接口。`route.rs` 的导出 FIB 在非初始域委派给 C 状态，地址/路由转储只读本域；IPv6 地址变更在非初始域明确返回 `EOPNOTSUPP`。顺带修正 procfs `resource_kind` 的 Rust 常量与 C `PROCNS_*` 槽号不一致（1..4 vs 3/5/6/7）：该错误使 `/proc/<pid>/ns/{uts,ipc,net,cgroup}` 的 `ns_ref` 为 NULL，Linux `setns()` 返回 `EINVAL`。宿主 `NETNS_HOST` 覆盖创建/移动/拆除/路由；QEMU `netns_route_probe.py` 运行 `/bin/netns_route_test`，断言 veth+路由在 N1、移动后 veth1 在 N2、初始域三处互不可见。边界：尚无 per-netns lwIP/BSD 协议实例，veth 不转发帧，非初始 socket 仍仅 loopback；AF_PACKET/TUN 继续拒绝非初始域，旧式 `/proc/net/{dev,route,status}` 在非初始域返回空以免泄漏初始后端。

仍未闭合（明确记录，避免误报为已完成）：server world 已删除 Alpine login/passwd 并改用 a20-authd/a20-login，密码 SSH 也已通过 authd；但 Dropbear 接入方式是 LD_PRELOAD ABI 拦截，仓库内没有其源码，长期应在构建时改为源码级 authd hook 并删除 shim；shim 需要 `riscv64-linux-gnu-gcc`，缺失时构建跳过并让 server init 禁用 SSH。Rust svcmgr 是唯一 supervisor，已支持 Linux-daemon 服务类并同共享 C 清单解析器，但清单仍是全局文件，未按 world/租户拆分；capability minting 已提供通用的窄化/预算端点句柄和 spawn 直投机制，但 auth.conf/session worker 尚未声明具体的服务授权列表。`a20-su` 已去 setuid 并由 session broker 用 spawn v4 降权，但 spawn v4 不携带 supplementary groups，su 会话的附加组为空；按 `/etc/group` 注入附加组仍需后续 ABI 或会话启动器。会话策略目前只有全局键，未支持按用户/组/服务覆盖；Landlock 已进入编译器且规则已按 `(generation, mnt_id, ino)` vnode 锚定、在解析后的祖先链上逐级校验，但内核仍只强制 READ_FILE/WRITE_FILE/MAKE_FIFO 子集；MLS ceiling 默认 level 2 且 login/broker 均应用，但按用户/组覆盖仍需声明式表。broker 创建的子进程不在调用者前台进程组，交互式 su 的 tty job control 尚未由 QEMU 门禁覆盖。login/su 的账户元数据已改由 authd `LOOKUP` 提供，但账户管理工具仍以 root 直接写账户数据库。认证是本地 `/etc/shadow` 模型，没有 PAM/NSS/LDAP、`/etc/gshadow` 和密码历史；服务总线 ACL 的 uid/组/能力三路路由来自受保护清单，`allow_gid` 在加载期从 `/etc/group` 解析，但还没有把收窄 `A20_RIGHT_*` 的端点句柄在会话创建时直投；BLP 是进程级 MLS；Biba 已提供 4 级完整性并在 channel send 执行 no-write-up，但还没有完整性 ceiling/降级审计；分类只通过 `security_set_context`/`handle_control` 手动设置，尚无文件系统标签继承策略；文件能力只支持 revision-2 只读解析，没有 revision 3/rootid、没有内核 setcap API 和用户态 `setcap`，root 的有效 exec 仍按 bounding 处理，镜像中还没有实际预置 fcaps 的工具；Native `ns_apply` 的 PROXY 路径目前只覆盖 mnt/pid-for-children/user 三元组，网络/设备/cgroup/uts/ipc/time 还没有可组合的 namespace 对象，Linux `setns()` 也仍受单 fd ABI 限制；Linux `CLONE_NEWNET` 已有独立的接口/路由控制面，但还没有 per-netns 协议实例或 veth 数据面；`task_t::cred` 仍是可写投影，快照链按任务保留且单任务上限 256 个，达到上限后该任务 fail closed（能力判定全部拒绝），旧快照在任务退出时回收；审计 ring 仍是本机有界内存；auditd 只把事件追加到 0600 的 `/var/log/a20-audit.log`，authd/login 的认证记录也写入同一文件，但没有远端汇聚、签名、轮转和内核内防篡改证明。

## C/Rust 双实现边界（明确取消去重）

- **keyring**：C 参考实现已删除，`KEYRING_IMPL` 默认且只允许 `rust`；`keyring_rust_bridge.c` 仅保留任务/锁/slab/fork-exit 的机械桥接。此项完成单一实现。
- **svcmgr**：已收敛为单一 Rust 实现。C `svcmgr.c` 及其构建规则删除，`svcmgr-<tag>` 直接由 `svcmgr.rs` 链接；共享的 `a20_services.idl`、`svcmgr_rust_abi.h`、`svcmgr_manifest_parse.c` 与能力铸造 C 机制仍由 Rust 调用。riscv64/riscv32/aarch64/x86_64 默认 `NATIVE_RUST_SVCMGR=1`；没有 Rust user target 的架构不再产出 supervisor，而不是保留第二份 C 实现。`svcmgr-single-implementation` 门禁检查 C 源不再出现、构建文件不再引用它、host 安全测试只编译 Rust。
- **SysV/POSIX IPC**：`SYSV_SEM_IMPL`/`POSIX_MQ_IMPL`/`SYSV_MSG_IMPL`/`SYSV_SHM_IMPL` 固定为 rust；C 回退体和宏已删除，`fixed-rust-c-fallbacks` 门禁阻止它们回来。
- **凭证对象**：中期设计中的“单一不可变 `cred_t`”被限定为授权判定快照 `sec_cred_t`；把 `task_t::cred` 的 ABI/报告投影也替换成同一对象需要改动 procfs、auxv、审计与大量热路径读取，本项目明确取消该扩展，保留“不可变快照 + 可写投影”的两层结构并记录其边界。

## 熵源说明

`kernel/core/random.c`（xoshiro128+）每 64 次提取混合一次熵源： timer 节拍、内核地址、空闲帧计数、当前任务指针；x86_64 另有 RDRAND/RDSEED（`arch_hw_entropy_sample()`）。riscv64/aarch64 启动早期熵质量有限，ASLR/guard 的不可预测性在真实硬件上依赖时钟噪声，属常见启动期熵不足问题，暂无 virtio-rng 接入。
