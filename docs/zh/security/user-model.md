# A20OS 用户、认证与权限验证模型

本文描述 A20OS 用户态的身份来源、认证流程、会话建立顺序，以及认证结果如何与内核的 DAC、capability、user namespace、Landlock、MLS 和服务总线权限组合。实现与验收证据分开记录，避免把“有接口”误报成“已强制”。

## 1. 设计目标

1. **默认拒绝**：没有 `/etc/passwd`/`/etc/shadow` 条目、没有可用 shell、没有通过认证的进程不得进入会话。
2. **认证是一个可审计的转换**：从“root 运行登录程序”变为“目标 uid 的会话”，必须一次性改写 real/effective/saved uid/gid 和 supplementary groups，之后不能恢复旧身份。
3. **单一策略源**：所有工具（login/su/passwd/useradd/userdel/groupadd/usermod）共用`user/lib/a20auth/auth.c` 的解析、哈希、质量检查和原子写；不允许某个工具自己解释`/etc/shadow`。
4. **接口不装载秘密**：密码只通过终端或显式 `--stdin`（仅 real root）输入；不接受命令行参数、环境变量或日志中的明文/散列。
5. **认证失败不成为 oracle**：未知账号和锁定账号仍执行一次 crypt，错误信息统一；失败计数和锁定状态在 `/run` 下按账号记录。

## 2. 数据库

| 文件 | 内容 | 权限/检查 |
|---|---|---|
| `/etc/passwd` | `name:x:uid:gid:gecos:home:shell` | 0644，root 所有，不得 group/world 可写 |
| `/etc/group` | `name:x:gid:members` | 0644，root 所有，不得 group/world 可写 |
| `/etc/shadow` | `name:hash:lastchg:min:max:warn:inactive:expire:` | **0600**，root 所有；group 或 other 的任一权限位都会使读取失败 |
| `/etc/login.defs` | UID/GID 范围、UMASK、HOME_MODE、SHA_CRYPT_MIN_ROUNDS | 0644 |
| `/etc/a20/auth.conf` | 密码长度、失败次数、锁定时长、哈希轮数；普通会话 `session_cap_bounding` / `session_rlimit_*` / `session_landlock_*` / `session_mls_ceiling` 基线 | 0644 |
| `/etc/securetty` | 允许 root 登录的终端名（可选） | 0644；不存在时不限制终端 |
| `/etc/a20/firstboot` | 首次启动 root 密码登记标记 | rootfs 内 root 所有；首次成功后由 authd 删除 |
| `/etc/a20/console-dev` | **仅供开发镜像**的无认证控制台标记 | 缺失时 `a20-console` 启动认证登录 |

`read_db()` 统一执行：`O_NOFOLLOW`、regular file、owner root（测试根允许调用者持有文件）、大小上限 1 MiB、拒绝 group/world 可写；`/etc/shadow` 额外拒绝任何 group/other 权限位。数据库写入使用同目录临时文件 + `fsync` + `rename` + 目录 `fsync`，`/etc/shadow` 强制 0600、root 所有。authd 与账户管理命令在读取和改写账户记录期间持有同一把 `/run/a20-auth/accounts.lock` 文件锁，避免并发改密和增删账户覆盖彼此的更新。

## 3. 密码与认证

- 新密码使用 SHA-512 crypt：`$6$rounds=10000$<16 字符随机盐>$...`。随机盐来自`getrandom(2)`，失败时回退 `/dev/urandom`。
- 校验使用 `crypt_r(3)`，结果做常量时间比较；未知账号、锁定账号仍调用一次 crypt。
- `/etc/passwd` 中的非 `x` 密码字段按遗留内联散列读取；修改密码时迁移到 `/etc/shadow`并把 passwd 字段改为 `x`。
- 密码质量：默认至少 10 字符，拒绝包含账号名、常见弱口令、单一重复字符、控制字符；少于 16 字符时要求至少三类字符。策略可由 `/etc/a20/auth.conf` 调整。
- 账号状态：`!`/`*` 前缀为锁定；`lastchg/max/inactive/expire` 按天执行。`lastchg=0` 或密码超过最大使用天数时，控制台登录要求改密，`su` 拒绝普通用户建立会话。超过 inactive 窗口或账号有效期后拒绝认证。普通用户主动改密还须满足 `min` 天数。
- 失败限制：默认 5 次/15 分钟窗口，锁 300 秒并指数增长；root 默认不永久锁定（避免把控制台锁死），仍受重试延迟约束。成功认证清除失败记录。

### 3.1 会话基线编译器

`a20_auth_policy_load()` 解析 `/etc/a20/auth.conf` 中的会话键，`a20_auth_session_policy_compile()` 将其与按账号的默认值编译成同一个 `a20_session_policy_t`：

| 键 | 含义 |
|---|---|
| `session_cap_bounding` | `all`、`none` 或十六进制 capability 掩码（普通账号） |
| `session_rlimit_nofile` | `RLIMIT_NOFILE`，soft = hard |
| `session_rlimit_nproc` | `RLIMIT_NPROC` |
| `session_rlimit_as` | `RLIMIT_AS`（字节） |
| `session_rlimit_core` | `RLIMIT_CORE`，默认 0 |
| `session_rlimit_stack` | `RLIMIT_STACK`，上限 `USER_STACK_MAX_SIZE` |
| `session_landlock_handled` | Landlock handled access 掩码；内核当前只强制 `READ_FILE`/`WRITE_FILE`/`MAKE_FIFO` 子集，示例使用 `0x2`（`WRITE_FILE`） |
| `session_landlock_rule` | `<absolute-dir>:<access-mask>`，可重复；规则 access 必须是 handled 子集，非法规则被丢弃（更严格） |
| `session_mls_ceiling` | `top`、`none` 或 `level[,categories]`；普通账号默认 level 2，root 豁免 |

普通账号未配置 cap_bounding 时默认 0，未配置 rlimit 时取保守默认（NOFILE 1024、NPROC 256、AS 1 GiB、CORE 0、STACK 8 MiB）。root 会话刻意豁免：cap_bounding 为全部有效位，rlimit/Landlock/MLS ceiling 不设普通用户基线，避免救援/管理 shell 被限制。登录路径在 root 身份下、drop 前用 `landlock_restrict_self` 和 `A20_SESSION_PR_MLS_CEILING` 装配；broker 把同一编译结果放入 `task_spawn` v6，内核在 child runnable 前应用 Landlock 层和 ceiling。Landlock 规则在 `task_spawn` 中按**子进程 root** 解析为全局路径，避免 chroot 下 `/tmp` 与 `/extra/tmp` 规则错配。

authd 协议 v5 在密码验证成功时一起返回已验证的账户身份和编译后的策略。免密会话从 `SESSION_POLICY` 取得同样的字段；a20-login 用它调用 `setrlimit` + `PR_CAPBSET_DROP`、Landlock 系统调用和 `A20_SESSION_PR_MLS_CEILING`，session broker 用它填充 `task_spawn` v6 的 `cap_bounding`/`rlimit_*` 与 Landlock/MLS ceiling（v7 另含 Biba 完整性字段），由内核在子进程 runnable 前一次性装配。权限判定仍按 peer euid：非 root 只能查询自身策略。

## 4. 谁可以认证谁

| 场景 | 规则 |
|---|---|
| `a20-login [user]` | 从控制台读取用户名；校验目标密码；root 账号还受 `/etc/securetty` 限制 |
| `a20-su [user]` | 非 setuid 客户端；session broker 用内核 peer euid 判断 root/本人免密，其他调用者必须提供目标账号密码 |
| `a20-passwd [user]` | 本人修改需旧密码；real uid 0 可改任意账号、`-l/-u` 锁定/解锁 |
| `a20-useradd/userdel/groupadd/usermod` | 仅 real uid 0；拒绝删除 root/当前账号；`userdel -r` 只删除 `/home/` 下且属主匹配的目录 |
| `a20-login --stdin`、`a20-passwd --stdin` | 仅 real uid 0（脚本/自动化） |
| `a20-su --stdin` | 任何调用者：只读取自己的目标密码，broker 仍按 peer euid/密码决定是否切换 |

`a20-login` 由 init/`a20-console` 以 root 启动，安装为 0700，不需要 setuid。`a20-su` 安装为 0755，是一个非特权 broker 客户端：它把请求和 stdin/stdout/stderr 通过 SCM_RIGHTS 发给 `/run/a20-session.sock`，由 Native `sessiond`/worker 通过 authd 认证并用 `task_spawn` v6 创建已降权、带 Landlock 基线与 MLS ceiling 的会话。`/bin` 中没有任何 04755 二进制。`a20-login` 仍直接用 authd；`a20-su` 的 authd VERIFY 由 broker 以 root 身份执行。两者都不再解析 shadow；`a20-passwd` 与 `a20-authd` 是 0755。密码校验、失败计数和原子改密都收拢到 `a20-authd`。账户管理工具只以 root 运行。

### 4.1 a20-authd 权限分离

`a20-authd` 是常驻的本地认证服务（入口 `user/svc/authd/authd.c`，实现 `user/lib/a20auth/authd_server.c`），独占 `/etc/shadow` 和 `/run/a20-auth` 限流状态。它监听 `/run/a20-authd.sock`，用内核的 `SO_PEERCRED` 取得调用者 euid；`SO_PEERCRED` 暴露的是连接/`socketpair` 时的 effective uid/gid（与 Linux `cred_to_ucred()` 一致），不是 real id，因此 setuid-root 工具仍以 euid 0 被识别，而 real uid 0、euid 非 0 的进程不能冒充 root。请求本身不能声明身份。协议支持 `VERIFY`、`CHANGE`、`LOCK`、`ENROLL`、`LOOKUP`、`SESSION_POLICY`：非 root 的 `VERIFY`/`LOOKUP`/`SESSION_POLICY` 只允许自身账号，普通用户只能修改自身账号，root 可以管理任意账号，首次登记要求 euid 0、受保护的常规标记文件和空散列或仅含 `!` 的 root shadow 记录；`LOOKUP` 不返回密码哈希，`SESSION_POLICY` 返回编译后的 cap_bounding/rlimit 基线。daemon 内部统一执行 rate-limit、成功/失败记录、密码质量和审计，因此调用者即使伪造请求也绕不过限流。accept 循环用 `poll` 多路复用，单连接只允许 5 秒内提交一个定长请求，每个非 root euid 同时最多 2 个连接（root 8 个、全局 32 个），挂在半包上的本地客户端无法阻塞其他人的登录。daemon 在 `listen()` 之后创建 `/run/a20-authd.ready`，rcS/init 等待该标记后才启动控制台。`a20-login` 安装为 0700 并由 init 启动；`a20-su` 是 0755 的非特权 broker 客户端，不直接调用 authd。login 的认证输入和账户元数据只经 authd，`a20_authd_available()` 为假时直接失败，不存在“daemon 不在就自己打开 `/etc/shadow`”的旧旁路。`a20-passwd` 同样拒绝回退。单一 Rust svcmgr 的 Linux-daemon 服务类通过 `task_clone` + `execve` 启动 `/bin/a20-authd`，监视 EXITED 并按既有 flap budget 重启；server world 使用 `--authd-only` 只托管 authd，不启动 rtcd/echod/ufsd。

### 4.2 Session broker（`a20-su`）

`a20-su` 不再做任何凭证写入。它以固定请求结构 + SCM_RIGHTS 的三个 stdio fd 连接 `/run/a20-session.sock`。`sessiond` 先检查全局 32 个 worker 与每 euid 配额（普通 euid 同时最多 2 个，预留 8 个 root 槽位），通过后再 spawn 一个 Native `a20-session-worker`（连接句柄经 task_spawn 注入槽位 100），因此一个长会话不会阻塞其他 su，单个用户也无法占满 broker 或触发无谓的 root worker 派生：

1. worker 先把连接接收超时设为 5 秒，再用 Native `net_peer_creds` 读取内核在 accept 时捕获的 peer pid/euid/egid；半包客户端最多占用一个 worker 5 秒；
2. 用 `SESSION_POLICY` 取得目标账户和策略。普通调用者须通过账户锁定和有效期检查。若需目标密码，worker 使用 `VERIFY` 回应中的身份和策略创建会话。
3. 若账户登记的 shell 为禁用登录壳（`nologin`/`false`），非 root 调用者即使传入 `-s` 覆盖也会被拒绝；同时校验最终目标 shell 是 regular executable、无 setuid/setgid、无 group/world 写；
4. Landlock 已启用且允许目录列表为空时拒绝启动。使用 authd 给出的策略，通过 `sys_a20_task_spawn` v6 创建 `/bin/a20-session-exec`：`uid/gid` 为目标值、`cap_effective/permitted` 为空、`cap_bounding`、`rlimit_*`、Landlock 与 MLS ceiling 由内核在 runnable 前应用、supplementary groups 清空；
5. `a20-session-exec` adopt 收到的 stdio 句柄、chdir 到 home、构造最小环境并 `execve` 目标 shell；
6. worker 等待会话退出，把 exit status 经连接返回给 `a20-su`。

Native `recvmsg` 的 SCM_RIGHTS 接收会把每个收到的 vfile 安装成 A20_OBJ_FILE/SOCKET 句柄，并通过 `a20_net_scm_rights_t` 返回句柄号；因此 SSH、管道和 tty 的 stdio 都能原样传给会话。Native `fs_umask` 让 broker 能创建 0777 的兼容 socket。

## 5. 会话建立

`a20-login` 使用 `a20_start_session()`（`auth_cli.c`）完成会话：

1. 校验 shell 绝对路径、regular executable、不得 setuid/setgid、不得 group/world 可写；`nologin`/`false` 拒绝。
2. `umask` 取 `/etc/login.defs`；login 模式 `chdir(home)`，失败退到 `/`。
3. `clearenv()`，只设置 `HOME/SHELL/USER/LOGNAME/PATH/PWD/MAIL/TERM/LANG`；`TERM` 只允许`[A-Za-z0-9._+-]`，否则回退 `vt100`。
4. `a20_auth_drop_privileges()`：按 `/etc/group` 收集 primary + supplementary gids，`setgroups`、`setresgid(gid,gid,gid)`、`setresuid(uid,uid,uid)`，随后断言 real/effective 全部等于目标值。
5. `execve(shell, ...)`；login 模式 argv[0] 为 `-sh`。

`a20-su` 不走这段 root 代码；它由 session broker 的 `a20-session-exec` 完成等价的环境/chdir/shell 校验，但凭证写入发生在内核 `task_spawn` v6 中（v7 额外支持 Biba 完整性；当前 broker 使用 v6）。当前 broker 路径同样不携带 supplementary groups，因此会话的附加组为空（不会继承 broker 的 root 组）；按 `/etc/group` 注入附加组仍是后续 ABI 工作。

内核侧 `setresuid`/spawn 在失去 root 时清空 effective/permitted capabilities（`cred_state.rs` / `spawn_apply_credentials`），因此用户 shell 不会继承登录程序或 broker 的 root capability。`AT_SECURE` 和 auxv 的`AT_UID/EUID/GID/EGID` 由 exec 凭证计划发布，用户态不能伪造。

## 6. 与内核授权栈的组合

认证只回答“你是谁”，不替代其余授权层：

| 层 | 作用点 |
|---|---|
| DAC | VFS 的 uid/gid/mode、sticky、目录 `W|X`、只读挂载 |
| capabilities | `proc_has_cap()` 以初始 user namespace 为宿主全局作用域；`proc_has_cap_in_ns()` 只用于命名空间内资源 |
| user namespace | 凭证 id 在 syscall/procfs 边界按 map 翻译；未映射 id 不泄露宿主编号 |
| Landlock | vnode 锚定规则覆盖 open/exec/mkdir/mknod/symlink/truncate/unlink/rmdir/rename/link，rename 后随目录 inode 生效 |
| MLS | Native handle 的 8 级 + 16 位 category，lookup 时按 rights 做 BLP dominance；每个任务在 `task_spawn` v5 创建时固定 `clearance_ceiling`，`security_set_context` 只能在该上限内 raise-only；独立 4 级 Biba integrity 在 channel send 时执行 no-write-up |
| 服务总线 | `channel_peer_creds` 返回内核在 send 时捕获的 pid/uid/euid/gid/egid、主/补充组和 effective/permitted/ambient capability；registry 按 uid/组/能力三种路由准入；`A20_REG_OP_MINT_DIRECT` 可预取收窄 `A20_RIGHT_*` + op/TTL 预算的端点句柄 |
| 审计 | `/proc/<pid>/loginuid` 记录会话登录 uid；authd/login 认证事件与内核安全事件统一追加到 0600 的 `/var/log/a20-audit.log`；内核事件先进入有界只读 audit ring（Native `security_audit_read`、Linux `SYS_a20_audit_read`），由仅持 `CAP_AUDIT_READ` 的 `user/svc/auditd.c` 消费，syslog 仍并行输出 |

### 6.1 统一 DAC 判定

`kernel/security/dac.c` 的 `sec_dac_may()` 是唯一的 POSIX 权限位代数。调用者提供对象的`(uid, cuid, gid, cgid, mode)` 和主体已经选定的 `(uid, gid, groups, bypass)`，函数只做 owner/group/other 类选择、主组 + supplementary group 匹配和位测试。`kernel/security/cred.c`的 `a20_dac_may_current()` 从当前任务取 euid/egid + 补充组快照，供 SysV SHM/MSG/SEM 与 POSIX MQ 使用；VFS 的 `vfs_task_mode_has_perm()` / `vfs_mode_has_perm_ids_nocap()` 用 fsuid/fsgid（`access()` 使用调用者传入的 real id）调用同一函数。capability 策略仍留在调用者：IPC 的 `CAP_IPC_OWNER`/`CAP_SYS_ADMIN`、VFS 的 `CAP_DAC_OVERRIDE`/ `CAP_DAC_READ_SEARCH` 作为 `bypass` 输入，不再由各子系统手写 `(mode >> shift)`。因此`shm_may` / `msg_may` / `sem_may` / `mq_may` / `access(2)` 对补充组的结论必然一致。

### 6.2 映射保护天花板

`mm_seg_t::max_prot` 是所有 VMA 的通用 `PROT_*` 上限，不再只是 Native VMAR 的`vmar_cap`。`mprotect()` 与 `mremap()` 在任何 PTE/记录修改前检查`new_prot & ~max_prot == 0`，超限返回 `EACCES`。创建点按 backing grant 设置：普通匿名映射、私有文件映射和可写共享文件为 `R|W|X`（`PROT_NONE` 起始仍允许后续 `mprotect`，与 Linux 的 `VM_MAY*` 一致）；`shmat(SHM_RDONLY)` 为 `R`；`O_RDONLY` 文件的`MAP_SHARED` 为 `R|X`；vDSO 代码为 `R|X`、vvar 为 `R`；io_uring 与驱动 DMA 窗口为`R|W`。这样“只读附加后 `mprotect(PROT_WRITE)`”不再能绕过 attach/open 时的权限检查。

### 6.3 不可变授权快照

`task_t::cred` 仍作为 ABI/报告用的字段投影，但安全判定不再直接读它。`task_t::sec_cred` 指向一个引用计数的 `sec_cred_t`，其中保存完整的 `proc_cred_t` 副本；所有 `set*uid`/`set*gid`/`capset`/`PR_SET_SECUREBITS`/`setgroups`/`exec` 在写完投影后调用 `cred_snapshot_publish()`，用 release 语义原子替换快照。`proc_has_cap()`、`proc_has_cap_in_ns()`、`a20_dac_may_current()`、VFS 组检查、keyring、信号/ptrace 权限和通道发送者捕获都读取快照，因此并发 `setuid`/`capset` 不会让一个权限判定看到半更新的 uid/gid/capability 组合。旧快照挂在任务本地 retired 链上，任务析构时回收；链上限 256 个，超过后发布失败并清空当前快照（fail closed），不会无界消耗内核内存。

### 6.4 Ambient capabilities

`proc_cred_t::cap_ambient` 实现 Linux ambient 集：`prctl(PR_CAP_AMBIENT_RAISE/LOWER/CLEAR_ALL/IS_SET)` 只允许 ambient ⊆ permitted ∩ inheritable，`SECBIT_NO_CAP_AMBIENT_RAISE` 冻结 raise；`capset` 拒绝让已有 ambient 位落到新的 permitted/inheritable 之外；`exec` 在非特权转换中执行 `P' = E' = ambient`，在 set-id/特权转换中清空 ambient。这样非 root 服务可以显式携带一个最小 ambient 位跨 `execve`，而不是让 `SECBIT_KEEP_CAPS` 的旧 permitted 位重新变成 effective。

## 7. 控制台策略与首次启动

- `user/rootfs_busybox/etc/inittab` 的 respawn 入口固定为 `/bin/a20-console`。
- 默认（`RAMFS_CONSOLE_AUTH=1`）不生成 `/etc/a20/console-dev`，`a20-console` 执行`/bin/a20-login`。首次启动时 root shadow 为 `!` 且 `/etc/a20/firstboot` 存在，login 在允许的终端请求登记，authd 写入密码并删除标记；之后必须通过密码认证。rcS 在启动 console 前先拉起 `/bin/a20-authd`，login/su/passwd 的校验与改密都经该守护进程完成。
- 只有显式传入 `RAMFS_CONSOLE_AUTH=0` 的开发镜像才产生 `/etc/a20/console-dev`，`a20-console` 执行 `sh -l` 供自动化 QEMU 门禁使用；该标记文本明确说明这是无认证开发控制台。默认构建不再可能因“忘记传变量”而落到 root shell。
- `/etc/securetty` 默认列出 `console`、`ttyS0/1`、`ttyAMA0`、`hvc0`、`tty1..6`；root 在其他终端上认证成功也会被拒绝。
- Alpine/server world 的 stage-2 init 与 RAMFS 共用同一条认证路径：先启动 `/bin/a20-svcmgr --authd-only`（未打包 supervisor 时直接启动 `/bin/a20-authd`），等待 `/run/a20-authd.ready`，删除 Alpine 的 `/bin/login`、`/usr/bin/passwd` applet，然后循环执行 `/bin/a20-login`。首次登记由 a20-login 调 authd `ENROLL` 完成并删除 `/etc/a20/firstboot`；daemon 不可达或 a20-login 缺失时 init 失败退出，不回退 root shell。
- Dropbear 保持正常的 `-p 22`（不再使用 `-s`），通过 `LD_PRELOAD=/usr/lib/liba20authshim.so` 加载 `user/svc/dropbear_authshim.c`：`getspnam()` 返回合成 verifier 而不是真实 shadow 散列，`crypt()` 只把密码作为 `VERIFY` 请求发往 `/run/a20-authd.sock`，仅当 daemon 返回 `A20_AUTH_OK` 才让 Dropbear 的比较成功。错误密码、锁定、限流、过期或 daemon 不可达都返回不同字符串，fail closed；`/etc/shadow` 不进入 SSH 进程。shim 缺失时 init 不启动 Dropbear，而不是回退到直接 shadow 校验。shim 由 `riscv64-linux-gnu-gcc` 构建（裸机 cross 的 ld 不支持 `-shared`）；该编译器不存在时 `user` 构建跳过 shim，server 镜像随之禁用 SSH，普通镜像构建不受影响。

## 8. 验证

```sh
# 全部 C/Rust 安全策略宿主单测（认证、DAC、cred_state、userns、
# landlock、seccomp、envelope、keyring）
make check-security-host

# 否定安全不变量门禁；--self-test 会逐条注入回归并要求门禁拒绝
make check-honesty-policy

# 手工重建单项宿主测试时（临时 root 下覆盖解析、哈希、老化、限流、改密、增删用户）
cc -std=gnu11 -Wall -Wextra -Werror -Iuser/lib \
   user/tests/test_auth_host.c user/lib/a20auth/auth.c -lcrypt \
   -o /tmp/a20-auth-test
/tmp/a20-auth-test

# 内核统一 DAC 原语的纯函数单测
cc -std=gnu11 -Wall -Wextra -Werror -I kernel/include \
   kernel/security/dac.c user/tests/test_dac_host.c -o /tmp/a20-dac-test
/tmp/a20-dac-test

# 认证、会话与运行时安全探针（产物位于 USER_BUILD_DIR，如 build/user/riscv64-musl）
make -C user ARCH=riscv64 a20-authd ambient_cap_test audit_read_test

# 构建并启动认证控制台（RAMFS；这也是默认）
make ARCH=riscv64 BOARD=qemu-virt-riscv64 RAMFS_USER=1 RAMFS_BUSYBOX=1 \
     kernel-only

# 构建开发控制台（显式选择无认证 shell，仅供自动化门禁）
make ARCH=riscv64 BOARD=qemu-virt-riscv64 RAMFS_USER=1 RAMFS_BUSYBOX=1 \
     RAMFS_CONSOLE_AUTH=0 kernel-only

# 构建 server world 镜像（无密码 sudo 环境用 --usermode + fakeroot）
python3 tools/packaging/mkrootfs.py --arch riscv64 \
    --world packages/world/server.world --overlay packages/overlay/server \
    --output build/images/server-riscv64.img --size-mb 512 --format ext4 \
    --journal --usermode --alpine-mirror https://dl-cdn.alpinelinux.org/alpine \
    --alpine-version v3.23

# 离线复验 server 首次启动 + login/logout（使用已构建的三个产物）
python3 tools/probes/server_login_probe.py \
    --kernel build/kernel/riscv64-qemu-virt-riscv64-both-*/kernel.elf \
    --fat32  build/kernel/riscv64-qemu-virt-riscv64-both-*/fat32.img \
    --image  build/images/server-riscv64.img
```

- **宿主门禁**：`make check-security-host` 覆盖 C auth/DAC/manifest/fcaps/MLS/Biba/nsproxy/netns 单测与 Rust `elf_core`/`svcmgr`/策略单测；`make check-honesty-policy` 校验安全否定不变量并通过 `--self-test` 确认回归可被捕获。
- **QEMU 认证与会话探针**：`tools/probes/ramfs_console_probe.py` 覆盖 RAMFS 首次登记、普通用户自助改密、旧密码拒绝、并发建组、`su` 身份切换与空 Landlock 规则拒绝；`tools/probes/server_login_probe.py` 覆盖 Alpine/server `svcmgr --authd-only` 监督重启、Dropbear `LD_PRELOAD` shim 经 authd 校验与 `/var/log/a20-audit.log` 统一日志。运行时探针与内核运行级安全演进记录见 [hardening.md](hardening.md#加固演进索引)，任何作为当前提交依据的 PASS 结论须按 [docs/zh/README.md](../README.md#文档时效性约定) 在 HEAD 上重跑。

## 9. 明确未覆盖

- **没有 PAM/NSS**：认证只读本地静态文件，不支持 LDAP/SSSD、PAM 模块堆栈、`pam_limits`等；`/etc/nsswitch.conf` 不参与。
- **没有完整 shadow-utils**：未实现 `chage`、`gpasswd`、`newgrp`、密码历史、`/etc/gshadow`、`login.defs` 的全部键；`usermod` 不支持改名/UID 迁移/主组迁移。
- **审计消费端已落地，但不是完整审计系统**：`kernel/security/audit.c` 的 ring 仍是本机有界内存，不防内核内篡改；`user/svc/auditd` 仅持 `CAP_AUDIT_READ`，把内核事件追加到 0600 的 `/var/log/a20-audit.log`；authd/login 通过 `a20_auth_audit()` 直接向同一文件追加认证记录，二者共享一个时间线。仍没有远端汇聚、签名、轮转与完整性证明，也没有独立 audit 规则引擎。
- **Dropbear 仍使用 ABI 拦截而非源码级回调**：密码 SSH 已恢复并经过 authd，但实现是 `LD_PRELOAD` 覆盖 `getspnam()`/`crypt()`，因为仓库内没有 Dropbear 源码。它只接受合成 verifier、不读取真实 shadow，行为已由 QEMU 门禁覆盖；长期应在构建 Dropbear 时改为源码级 authd hook，删除 shim。
- **服务清单仍是全局文件**：`/etc/a20/services.conf` 只有一份受保护清单，尚未按 world/租户拆分覆盖；Rust supervisor 与共享 C 解析器协作，`svcmgr` 已具备 `mint` 收窄端点并直投子进程的能力（见下），但会话策略尚未声明具体授权服务列表。
- **会话策略目前只有全局键**：`/etc/a20/auth.conf` 的 `session_*` 键对普通账号统一生效，尚未支持按用户/组/服务覆盖；root 会话刻意豁免。Landlock 目前只强制 `READ_FILE`/`WRITE_FILE`/`MAKE_FIFO` 子集（示例基线使用 `WRITE_FILE`），规则已按 `(generation, mnt_id, ino)` vnode 锚定并逐级校验；MLS ceiling 的默认 level 2 是全局普通会话值，按用户/组覆盖仍需后续声明式表。
- **会话的 supplementary groups 尚未注入**：broker 使用的 `task_spawn` v6 只携带 uid/gid/caps/rlimits/Landlock/MLS ceiling（v7 另加 Biba 完整性）；`spawn_apply_credentials` 会清空组集，避免 broker 的 root 组泄漏，但因此 su 会话没有 `/etc/group` 中的附加组。需要后续字段或会话启动器在 exec 前调用 setgroups。
- **交互式 job control 未验证**：QEMU 门禁覆盖 `a20-su -c`、错误/正确密码和双向用户切换；broker 创建的子进程不在调用者的前台进程组，完整交互式 `su` 的 tty job control 仍需单独验证。
- 账户管理工具（useradd/usermod 等）仍以 root 直接写账户数据库，这是管理路径而不是认证路径。
- 服务总线 ACL 的 uid/组/能力三路路由来自受保护清单 `/etc/a20/services.conf`，组名在加载期从 `/etc/group` 解析；svcmgr 现可 mint 收窄 `A20_RIGHT_*` + op/TTL 预算的端点句柄并直投子进程，但会话策略尚未声明具体的服务授权列表，生产会话仍主要按名查询。
- `task_t::cred` 仍是可写字段投影，`sec_cred_t` 快照是安全判定读取的不可变副本；把所有报告路径也切换成单一引用计数对象这一扩展已明确取消（会牵动 procfs/auxv/审计/热路径），只保留快照判定。快照旧副本按任务保留，单任务上限 256 个。
- BLP/MLS 覆盖 Native handle 的机密性；Biba 提供 4 级完整性并拒绝低完整性任务向高完整性 channel 注入，但还没有完整性 ceiling/降级审计，也没有文件系统标签继承。
- **文件能力只做最小只读子集**：`security.capability` 仅解析 revision 2 的 32×2 位 `permitted`/`inheritable` 掩码和 `VFS_CAP_FLAGS_EFFECTIVE`；不支持 revision 3 rootid、没有内核 setcap/写入 API、也没有 `setcap` 工具。`plan_exec_creds()` 按 `pP'=(pI&fI)|(fP&bounding)`、`pE'=effective?pP':0` 计算，`nosuid`/traced/unmapped/no_new_privs 与 set-id 一样抑制文件能力；root 的有效 exec 仍按 bounding 处理。普通非 root Linux 工具因此可由镜像预置 xattr 获得单一最小 capability，但当前仍未安装任何这样的工具。
- `a20_ns_apply` 已支持 `A20_NS_FILESYSTEM` 与原子 `A20_NS_PROXY`（mnt/pid-for-children/user）；独立 PID、NETWORK、DEVICE 命名空间仍返回 `A20_ERR_NOT_SUPPORTED`，不会假装隔离。Linux `setns()` 受单 fd ABI 限制一次只切一个成员，多成员原子切换是 Native 扩展。
- Landlock 每层上限 64 条规则；规则锚定 `(generation, mnt_id, ino)`，rename 后随 vnode 重定位，`generation` 防止 inode 号重用误匹配。规则本身不持有 vnode 引用，锚点目录删除后只保留不会命中的陈旧 ID。
