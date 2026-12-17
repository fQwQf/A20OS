# A20OS Native ABI：安全模型设计

本文档定义 Native ABI 的对象权限体系（Rights），包括权限位域代数结构、Handle 传递语义与单调衰减不变量。

---

## 1. Rights 定义

### 1.1 权限位布局

```c
// ===== 基础权限（适用于大部分对象） =====
#define A20_RIGHT_READ       (1ull << 0)   /* 读取数据 */
#define A20_RIGHT_WRITE      (1ull << 1)   /* 写入数据 */
#define A20_RIGHT_EXEC       (1ull << 2)   /* 执行（内存映射） */
#define A20_RIGHT_STAT       (1ull << 3)   /* 查询属性 */
#define A20_RIGHT_SEEK       (1ull << 4)   /* 修改位置 */
#define A20_RIGHT_DUP        (1ull << 5)   /* 复制 handle */
#define A20_RIGHT_TRANSFER   (1ull << 6)   /* 通过 IPC 传递 */
#define A20_RIGHT_MAP        (1ull << 7)   /* 映射到地址空间 */

// ===== 等待与控制权限 =====
#define A20_RIGHT_WAIT       (1ull << 8)   /* 等待对象事件 */
#define A20_RIGHT_CONNECT    (1ull << 9)   /* 发起连接（socket） */
#define A20_RIGHT_ACCEPT     (1ull << 10)  /* 接受连接（socket） */
#define A20_RIGHT_CONTROL    (1ull << 11)  /* 对象特定控制操作 */
#define A20_RIGHT_ADMIN      (1ull << 12)  /* 管理操作 */
#define A20_RIGHT_SIGNAL     (1ull << 13)  /* 发送信号（task/event） */
```

共 14 个权限位，构成权限域：

$$\mathcal{R}ights = 2^{\{R, W, X, Stat, Seek, Dup, Transfer, Map, Wait, Connect, Accept, Control, Admin, Signal\}}$$

### 1.2 权限分类

| 类别 | 权限 | 说明 |
|------|------|------|
| 数据操作 | R, W, X | 读写执行，最基本的对象操作 |
| 元数据 | Stat, Seek | 查询属性和修改位置 |
| Handle 操作 | Dup, Transfer | 复制和传递 handle |
| 内存 | Map | 映射到地址空间 |
| 等待 | Wait | 等待对象事件 |
| 网络 | Connect, Accept | socket 连接操作 |
| 控制 | Control, Admin | 对象控制和管理 |
| 信号 | Signal | 发送信号给 task |

---

## 2. Rights 代数

### 2.1 格结构

权限集合 $(\mathcal{R}ights, \subseteq)$ 构成偏序集。对任意两个权限集合 $\rho_1, \rho_2$，交集 $\rho_1 \cap \rho_2$ 是两者都允许的操作，并集 $\rho_1 \cup \rho_2$ 是至少一方允许的操作。

$(\mathcal{R}ights, \subseteq, \cap, \cup)$ 构成**有限格**（finite lattice），顶元素 $\top = \{R, W, X, Stat, Seek, Dup, Transfer, Map, Wait, Connect, Accept, Control, Admin, Signal\}$，底元素 $\bot = \emptyset$。

### 2.2 降级单调性

定理（权限单调递减）：对于任何操作序列 $\sigma_0 \to \sigma_1 \to \cdots \to \sigma_n$，任意 handle 的权限满足：

$$\forall i.\ \rho_i(handle) \subseteq \rho_{i-1}(handle)$$

证明依赖三条操作约束：`handle_dup` 要求 $\rho_{new} \subseteq \rho_{old}$（子集要求），`handle_transfer` 给出 $\rho_{recv} = \rho_{send} \cap \rho_{transfer} \subseteq \rho_{send}$，`handle_replace` 要求 $\rho_{new} \subseteq \rho_{old}$。不存在任何操作使权限增加。

### 2.3 Confused Deputy 不可行性

**目标性质**：handle 不可伪造和 rights 单调收缩能减少 confused-deputy 攻击面，但不能一般性证明 confused deputy 不可行；服务若错误地代表低权限调用者使用自己的高权限 handle，仍可能成为 deputy。

handle 层能保证 A 无法增加 B handle 的权限（降级单调性），无法伪造指向 R 的 handle（handle 是进程本地编号，无法跨进程伪造），也无法通过 transfer 获得超过 B 显式传递上限的 rights。服务协议仍必须认证请求方并按最小权限选择操作；handle 代数本身不验证 B 的授权决策。

---

## 3. 类型-权限兼容矩阵

每种对象类型只有部分权限有意义。对不兼容的权限位，内核在 `handle_dup` 时自动忽略。

### 3.1 合法权限集

| 类型 | 合法权限 | 说明 |
|------|---------|------|
| task | Wait, Signal, Stat, Dup, Transfer, Control, Admin | 进程操作 |
| thread | Stat, Dup, Transfer, Control | 线程操作 |
| file | R, W, Exec, Stat, Seek, Dup, Transfer, Map, Control | 文件 I/O |
| dir | R, Stat, Dup, Transfer, Control | 目录操作 |
| socket | R, W, Stat, Dup, Transfer, Connect, Accept, Control | 网络操作 |
| pipe | R, W, Stat, Dup, Transfer | 管道 I/O |
| channel | R, W, Stat, Dup, Transfer | 消息传递 |
| eventq | R, Stat, Dup, Transfer, Control | 事件队列 |
| timer | Stat, Dup, Transfer, Control | 定时器 |
| shm | R, W, Map, Stat, Dup, Transfer, Control | 共享内存 |
| device | R, W, Map, Stat, Seek, Dup, Transfer, Control | 设备操作 |
| ns | Stat, Dup, Transfer, Control, Admin | 命名空间 |
| debug | Read, Write, Wait, Signal, Stat, Dup, Transfer, Control, Admin | 调试会话 |
| ext_prog | Read, Dup, Transfer, Control | 内核扩展程序 |

### 3.2 操作-权限映射

| 操作 | 所需权限 | 适用类型 |
|------|---------|---------|
| handle_read | R | file, dir, pipe, socket, device（当前 global-fd 后端；MEMORY 不支持直接 read） |
| handle_write | W | file, pipe, socket, device（当前 global-fd 后端；MEMORY 不支持直接 write） |
| handle_stat | Stat | all |
| handle_control | Control（`SET/GET_TEMPORAL` 用 Dup；`MAKE_REVOCABLE`/`REVOKE` 用 Transfer） | all |
| handle_dup | Dup | all |
| channel_send | W | channel |
| channel_recv | R | channel |
| event_wait | R | eventq |
| task_wait | Wait | task |
| vm_map | Map | file, shm, device |
| net_connect | Connect | socket |
| net_accept | Accept | socket |
| task_kill | Signal | task |
| ns_apply | Admin | ns, debug |

### 3.3 完备性论证

每种权限控制至少一个操作，且每个操作至少需要一个权限。14 种权限和 14 种对象类型构成最小充分集：移除任何一种权限都会使某种合法操作无法独立授权，而 14 种权限已足以表达 POSIX 子集的全部资源操作需求。

---

## 4. Handle Transfer 安全语义

### 4.1 Transfer 规则

Handle 通过 channel 传递时，接收方获得的权限：

$$\rho_{recv} = \rho_{send} \cap \rho_{transfer}$$

| 场景 | $\rho_{send}$ | $\rho_{transfer}$ | $\rho_{recv}$ |
|------|-------------|-----------------|-------------|
| 完整传递 | {R, W} | {R, W} | {R, W} |
| 降级传递 | {R, W} | {R} | {R} |
| 过度请求 | {R} | {R, W} | {R}（交集） |
| 无效请求 | {R} | {W} | $\emptyset$（返回错误） |

### 4.2 共享语义 vs 移动语义

A20OS 选择共享语义。`channel_send(handle)` 后发送方仍持有原 handle，对象的引用计数相应增加（refcount_inc），接收方获得的是指向同一对象的独立 handle。

不选移动语义（send 后原 handle 失效）有三个理由：共享语义允许一个 handle 同时传递给多个接收方，形成一对多分发；transfer 失败（接收方 HT 满）时发送方不需要重新获取 handle；发送方在 send 后仍可查询 handle 状态，便于审计。

### 4.3 Spawn 中的 Handle 传递

`task_spawn` 的 `handles` 数组允许显式传递资源给新进程：

```c
typedef struct a20_spawn_handle {
    a20_handle_t handle;
    a20_rights_t rights;         /* 传递给新进程的权限 */
    uint32_t target_slot;
    uint32_t flags;
} a20_spawn_handle_t;
```

新进程获得的权限 $\rho_{child} = rights$，要求 $rights \subseteq \rho_{parent}(handle)$。

这是实现 sandbox 的核心机制：父进程只传递子进程需要的最小资源集合。

`task_spawn` v3 的 `A20_SPAWN_SET_CREDENTIALS` 同时把子任务的 uid/gid（real/effective/saved/fs）设为目标值、把 capability 集设为请求值，并**清空 supplementary groups**。v3 结构没有 groups 字段；继承 supervisor 的组会把 root/broker 的附加组泄漏给刚降权的服务或会话。需要附加组的调用方必须使用后续 ABI 或由会话启动器在 exec 前调用 `setgroups`。

v4 在凭证字段之后追加 `rlimit_mask` 与 NOFILE/NPROC/AS/CORE/STACK 的 soft/hard 数组。内核在 `proc_make_ready()` 前调用 `spawn_apply_limits()`：无 `CAP_SYS_RESOURCE` 的调用方只能降低自己的硬限制；NOFILE 受 `A20_LIMIT_HANDLES_ABSOLUTE` 约束，STACK 受 `USER_STACK_MAX_SIZE` 约束。这样 cap_bounding、uid/gid、rlimits 在同一个创建边界装配，exec 不会看到半配置状态。

Linux `execve` 额外支持一个最小的 `security.capability` 只读子集：`kernel/security/file_caps.c` 在已打开的 inode 上调用 `xattr_get_vnode()`，`file_caps_parse.c` 只接受 revision 2 的 64 位 `permitted`/`inheritable` 与 effective flag，拒绝 revision 1/3、未知 flag、错误长度和 0..40 之外的位。`proc_plan_exec_creds()` 把解码结果填入 `a20_elf_cred_input_t`，Rust `plan_exec_creds()` 统一计算 `pP'=(pI&fI)|(fP&bounding)`、`pE'=effective?pP':0`、`pA'=0`，并保留 `cap_inheritable`；`proc_apply_exec_creds()` 在 Creds 阶段发布。`nosuid`、被 trace、owner 不在 user namespace、`no_new_privs` 和 honoured set-id 都抑制文件能力；root 的有效 exec 仍按 bounding 处理。内核没有 setcap/写入 API，缺失或畸形 xattr 只会得到 `valid=0`，不会授予能力。

---

## 5. 安全标签格（信息流控制）

### 5.1 标签定义

A20OS 定义 8 级分类与 16 位类别集组成的 MLS 格：

$$\mathcal{L} = \{(l, C) \mid l \in \{0,\dots,7\},\ C \subseteq \{0,\dots,15\}\}$$

$(l_1,C_1) \sqsubseteq (l_2,C_2)$ 当且仅当 $l_1 \le l_2$ 且 $C_1 \subseteq C_2$。传统三值 L/M/H 对应 $l=0/1/2$ 且 $C=\varnothing$，保持兼容。打包形式为 `label = level | (categories << 8)`，由 `security_get/set_context` 的 `label` 字段承载。

- $0$：公开数据
- $1$：内部数据
- $2$：机密数据
- $3..7$：更细的敏感级
- category 位用于同一级内的 compartment（如部门、项目）。

### 5.2 标签传播规则

每个对象携带分类 $(l_o,C_o)$，主体携带 clearance $(l_p,C_p)$。Handle 查找统一在 `a20_handle_lookup_internal()` 中按请求的 rights 执行 Bell-LaPadula 检查：

简单安全性（No Read Up）：$$read(p, o) \implies (l_p,C_p) \sqsupseteq (l_o,C_o)$$

星属性（No Write Down）：$$write(p, o) \implies (l_o,C_o) \sqsupseteq (l_p,C_p)$$

同时请求读写（如 `channel_call`）在两种支配关系同时成立时只可能是分类相等，因此等价于等式检查。

> `handle_read`、`handle_write`、`channel_send/recv/call`、`vm_share` 等路径均先经过同一 lookup 检查；各子系统原有的方向性检查保留为第二道防线。`handle_transfer` 仍要求接收方 clearance 支配源 handle 分类，且目标 handle 分类支配发送方 clearance。

分类变更只允许提升：`handle_control(SET_LABEL)` 与 `security_set_context` 要求新标签在 dominance 序上不低于旧标签，且 handle 的 category 只能增加。spawn、clone、channel handle 传递与 `vm_share` 保留源分类（包括 categories），不能静默降级。

**固定 ceiling**：每个任务在 handle table 中除 clearance 外还有一个创建时固定的 `clearance_ceiling`（同一 packed 布局）。默认值为格顶 `(7, 0xFFFF)`，因此 v1-v4 的旧任务保持原有自升能力。`task_spawn` v5 追加 `clearance_ceiling`/`clearance_flags`：`A20_SPAWN_SET_CLEARANCE_CEILING` 生效时，子进程 ceiling 必须同时满足两点——被父进程 ceiling 支配（只能收窄、不能放宽），且支配子进程将要继承的父 clearance（不能创建一开始就低于继承分类的 ceiling）。`task_clone` 继承父 ceiling。`a20_ht_set_clearance()` 是 raise-only 且 ceiling-bounded；`security_set_context` 在超出 ceiling 时返回 `A20_ERR_ACCESS`，而不是静默忽略存储。ceiling 没有运行期修改入口：事后降低不能撤回已观察的高分类状态，事后提高则等于绕过监督者。task policy 另存一份 session ceiling，使 Linux-ABI login 可以在 drop 前用 `A20_PR_MLS_CEILING` 单向收窄，并在之后 Native exec 创建 handle table 时继承。

**Landlock 基线**：`task_spawn` v6 追加 `landlock_rules`/`landlock_rule_count`/`landlock_handled_access`。内核在子进程 runnable 前按子进程 root 解析绝对目录规则，并安装为新的 Landlock 层（规则锚定目录 vnode 身份）；规则 access 必须是 handled 子集，缺失目录跳过，全不可用时 spawn 失败。会话策略编译器把 `/etc/a20/auth.conf` 的 `session_landlock_handled`/`session_landlock_rule` 与 `session_mls_ceiling` 一起发给 login 与 broker；login 用 Linux Landlock syscalls 在 drop 前安装，broker 通过 v6 在 spawn 边界安装。规则在安装时解析为目录 vnode 的 `(generation, mnt_id, ino)` 锚点，执行时沿目标 vnode 的祖先链逐级匹配（跨 mount 经 mountpoint vnode）；rename 锚点后规则随 vnode 生效，旧路径上的新 inode 不会继承规则。当前内核只强制 `READ_FILE`/`WRITE_FILE`/`MAKE_FIFO` 子集，示例基线使用 `WRITE_FILE`。

**Biba 完整性**：`kernel/include/security/biba.h` 定义 4 级完整性（0 untrusted .. 3 critical）。handle table 有 task integrity，channel endpoint 记录自身 integrity；endpoint 安装进更高完整性任务时只升不降。`channel_send`/`channel_call` 在 BLP 检查之后执行 no-write-up：发送任务的 integrity 必须 ≥ peer endpoint 的 integrity，否则返回 `A20_ERR_ACCESS`。`task_spawn` v7 的 `A20_SPAWN_SET_INTEGRITY` 允许持有 `CAP_SYS_ADMIN` 的监督者为子任务固定 integrity；未设置时继承父任务。该模型与 BLP clearance 正交：完整性防止低可信数据污染高可信服务，机密性仍由 clearance/categories 控制。

### 5.3 $\mathcal{L}$-Noninterference

**目标性质**：如果所有可观察路径都执行标签传播规则，可建立高标签行为不影响低标签观察的 noninterference 性质。当前内核在 handle read/write、channel、transfer、vm_share 等选定路径执行检查，但尚无覆盖所有对象、共享内存映射、namespace、调试和侧信道的完整证明，因此下式是设计目标而非已验收定理。

形式化：对任意两个初始状态 $\sigma_0, \sigma_0'$，如果它们在低标签部分相同（$L$-equivalent），则经过任意操作序列后仍 $L$-equivalent。

$$\sigma_0 \stackrel{L}{=} \sigma_0' \implies \forall \pi.\ exec(\sigma_0, \pi) \stackrel{L}{=} exec(\sigma_0', \pi)$$

---

## 6. 时态权限模型（Temporal Permission Model）

### 6.1 动机

传统能力系统一旦授予权限，权限就永久有效直到显式撤销。在若干场景下这种"永不过期"的能力是不够的：第三方库只需在请求处理期间的网络访问权限（供应链安全）；子任务完成后应自动失去所有权限（最小权限委托）；即使能力被意外泄露也能在过期后自动失效（沙箱逃逸防护）；以及限制某个组件的总 I/O 操作次数（资源预算）。

现有内核能力系统（Zircon、seL4）都没有内核级的时间受限委托。OAuth/X.509 有过期机制但那是用户态构造。

### 6.2 有效权限定义

Handle 的有效权限 $\rho_{eff}$ 是声明权限 $\rho$ 的时态投影：

$$\rho_{eff}(h, t) = \begin{cases} \rho(h) & \text{if } expiry(h) = 0 \text{ or } t < expiry(h) \text{, and } remaining(h) \neq 0 \\ \emptyset & \text{otherwise} \end{cases}$$

各条件对应的有效权限与含义：

| 条件 | $\rho_{eff}$ | 含义 |
|------|-------------|------|
| `expiry_tick == 0` 且 `remaining_ops == 0` | $\rho$ | 无时态约束，传统语义 |
| `expiry_tick > 0` 且 `t < expiry_tick` | $\rho$ | 未到过期时间，权限正常 |
| `expiry_tick > 0` 且 `t ≥ expiry_tick` | $\emptyset$ | 时间过期，权限清零 |
| `remaining_ops > 0`（OP_COUNT 模式） | $\rho$（每次操作后递减） | 操作次数未耗尽 |
| `remaining_ops == 0`（OP_COUNT 模式） | $\emptyset$ | 操作次数耗尽 |

`remaining_ops == 0` 且 `OP_COUNT` 未设置时表示"无限次"，不是"已耗尽"。只有 `OP_COUNT` flag 被设置后，`remaining_ops == 0` 才表示"已耗尽"。

### 6.3 时态单调性

定理（时态权限单调递减）对任意 handle $h$，其有效权限随时间单调不增：

$$\forall t_1, t_2.\ t_2 > t_1 \implies \rho_{eff}(h, t_2) \subseteq \rho_{eff}(h, t_1)$$

证明有四步。时间衰减指 $t$ 跨过 $expiry(h)$ 时 $\rho_{eff}$ 从 $\rho$ 变为 $\emptyset$，而 $\emptyset \subseteq \rho$。操作计数衰减指每次操作后 $remaining\_ops$ 递减，从 1 变为 0 时 $\rho_{eff}$ 同样从 $\rho$ 变为 $\emptyset$。显式降级（handle_dup、handle_replace）给出 $\rho_{new} \subseteq \rho_{old}$。最后，没有任何操作能增加 $\rho_{eff}$：expiry 不能延长，remaining_ops 只减不增。

此定理严格包含原定理 2.2（权限单调递减）：原定理是 $t_2 = t_1$ 时的特殊情况（只考虑显式操作，不考虑时间衰减）。

### 6.4 时态不可刷新性

定理（不可刷新）持有 handle $h$（$\rho_{eff}(h, t) \neq \emptyset$）的进程 $p$ 无法创建一个有效权限严格包含 $\rho_{eff}(h, t)$ 或过期时间晚于 $h$ 的新 handle $h'$。

证明要点：`handle_dup` 的时态约束要求 `expiry' ≤ expiry(h)` 和 `ops' ≤ remaining_ops(h)`。因此 $\rho_{eff}(h', t') \subseteq \rho_{eff}(h, t')$。

> `handle_control(SET_TEMPORAL)` 是用户态入口，只允许添加 flag、提前 expiry、减少 remaining_ops；违反不可刷新性返回 `A20_ERR_ACCESS`。`handle_dup`、`handle_replace`、spawn handle 转移、`vm_share` 和 channel handle 传递均继承源 handle 的 `expiry_tick`、`remaining_ops`、`temporal_flags` 和 `security_label`。`a20_handle_lookup_internal()` 每次查找时计算 `a20_effective_rights()` 并在 OP_COUNT 模式下递减预算。`GET_TEMPORAL` 用于查询当前参数，`SET_LABEL` 只能上调标签。

### 6.5 过期行为

Handle 过期后有两种行为：

| 模式 | `temporal_flags` | 过期后行为 | 适用场景 |
|------|------------------|-----------|---------|
| 惰性化 | 未设 `AUTO_CLOSE` | $\rho_{eff} = \emptyset$，entry 仍占用 slot 和 refcount | 需要显式控制资源回收 |
| 自动关闭 | `AUTO_CLOSE` | deadline 驱动 sweeper 摘下 entry，并在 HT 锁外按对象类型执行 `handle_close` 等效释放 | 自动资源回收 |

当前实现中所有 syscall（包括 `handle_query`）都按 $\rho_{eff}$ 检查 rights：惰性过期条目访问时返回 `ACCESS`，直接访问已标记 `EXPIRED` 的条目返回 `A20_ERR_EXPIRED`；其 slot 与对象引用保留到显式 `handle_close` 或进程退出。若需要对过期 handle 做独立审计，应后续增加不依赖 handle rights 的管理员审计接口，而不是绕过统一权限检查。

### 6.6 与其他系统的对比

| 特性 | A20OS | Zircon | seL4 | CHERI | OAuth 2.0 |
|------|-------|--------|------|-------|-----------|
| 时间过期 | 是（内核级） | 否 | 否 | 否 | 是（用户态） |
| 操作次数限制 | 是（内核级） | 否 | 否 | 否 | 否 |
| 自动回收 | 是（可选） | 否 | 否 | 否 | 是（refresh token） |
| 不可刷新性保证 | 是（定理证明） | N/A | N/A | N/A | 否（有 refresh） |
| 形式化时态性质 | 是（SOS 证明） | 否 | 否 | 否 | 否 |

---

## 7. 命名空间隔离

### 7.1 Namespace 类型与当前边界

| 类型 | 说明 | 隔离内容 | 当前状态 |
|------|------|---------|---------|
| filesystem (0) | 文件系统命名空间 | 路径解析根 | 已接入：`ns_apply` 把 `root_path` 解析为 `(mount, vnode)`，经 `vfs_task_root_set()` 同步 `root_vn`/`root_mnt`/`root_path` 并把 cwd 重置到新 root；解析失败或目标非目录时拒绝 |
| network (1) | 网络命名空间 | socket 地址空间 | 未接入：`ns_apply` 返回 `A20_ERR_NOT_SUPPORTED` |
| pid (2) | PID 编号对象 | task 编号空间 | 未接入：单类型对象仍返回 `A20_ERR_NOT_SUPPORTED`；pid-for-children 通过 proxy 类型切换 |
| device (3) | 设备命名空间 | 设备可见性 | 未接入：`ns_apply` 返回 `A20_ERR_NOT_SUPPORTED` |
| proxy (4) | 原子命名空间三元组 | mnt + pid-for-children + user | 已接入：`ns_create` 快照当前代理并按 `A20_NS_PROXY_NEW_*` 创建新成员；`ns_apply` 一次安装全部成员 |

### 7.2 Namespace 操作

```c
/* 创建命名空间；handle 由返回值交付，不写 arg2 */
int64_t ns_create(uint32_t ns_type, a20_flags_t flags);

/* 应用命名空间到目标 task */
int64_t ns_apply(a20_handle_t ns, a20_handle_t target);
```

`ns_create` 读 arg0（`ns_type`，取值 0..4，越界返回 `A20_ERR_INVALID_ARGUMENT`）和 arg1（低 32 位 flags）。普通类型把 flags 原样存进对象；`A20_NS_PROXY` 只接受 `A20_NS_PROXY_NEW_MNT`、`A20_NS_PROXY_NEW_PID`、`A20_NS_PROXY_NEW_USER`，未知位返回 `A20_ERR_INVALID_ARGUMENT`。成功时返回 namespace handle，失败时返回负的错误码；没有输出参数。

`ns_apply` 需要 namespace handle 的 `ADMIN` 和 target task handle 的 `CONTROL`。Namespace 是 handle，可以传递和降级。

PROXY 是原子形式：`ns_create` 先 `nsproxy_capture_task()` 复制调用者的 mnt/pid-for-children/user 成员引用，再按 flag 分别用 `mntns_create_copy()`、`pidns_create_child()`、`userns_create_child()` 替换对应成员。`ns_apply` 对 PROXY 额外要求调用者持初始命名空间的 `CAP_SYS_ADMIN`（不是 euid 0），随后 `nsproxy_apply()` 先取得 source bundle 与全部成员的引用，再在 `task->nsproxy_lock` 下一次性替换三个字段并释放旧成员。任何分配失败都发生在修改任务字段之前，因此不存在只切换一部分成员的半隔离状态；成功后任务自己的 pid 编号不变，只有之后创建的子进程进入新的 pid namespace。

FILESYSTEM 仍是单 root 操作：`ns_apply` 把 `root_path` 解析为 `(mount, vnode)`，调用 `vfs_task_root_set()` 更新 `root_vn`/`root_mnt`/`root_path`，把 cwd 重置到新 root，并设置 `ns_ctx.fs_root` 与 active 位。解析失败或目标非目录时拒绝，而不是记录一个无法解析的路径。

network/device 与独立 PID 类型没有可组合的消费点——`ns_ctx.net_ifindex`、`ns_ctx.pid_offset`、`ns_ctx.dev_access_mask` 全仓无人读取，因此返回 `A20_ERR_NOT_SUPPORTED`。Linux ABI 侧对未实现类型返回 `EINVAL`（`kernel/abi/linux/sys_proc.c` 的 `sys_unshare`），本 ABI 的 `A20_ERR_NOT_SUPPORTED` 映射到 `ENOSYS`（[02-errors.md](02-errors.md)）。Linux 侧没有与 `ns_apply` 对应的多成员原子 syscall；`setns()` 一次只接收一个 fd，但每个 join 都只改任务私有 nsproxy 的对应成员。

### 7.3 Spawn 中的 Namespace

`task_spawn` 的 `flags` 支持 `A20_SPAWN_PARENT_BOUND`（bit0，父退出时 SIGKILL 子进程），`task_clone` 支持 `A20_CLONE_COW_VM` 与 `A20_CLONE_STACK`；都没有 namespace 选择位。子进程无条件继承父进程当前的 mnt/pid-for-children/user 成员（`mntns_fork()`/`pidns_fork()`/`userns_fork()` 经 nsproxy 复制引用），`fs.root_path` 也随任务复制；子进程自己的 namespace 需要在创建后用 `ns_apply` 设置，或由监督者把一个 PROXY handle 交给子进程自行安装。

---

## 8. 安全审计与调试

### 8.1 调试接口

```c
/* 会话对象：A20_OBJ_DEBUG，object = 目标任务的独立身份对象 */
int64_t debug_attach(a20_handle_t task);              /* ADMIN on task handle */
int64_t debug_traceme(void);                          /* 子任务声明可被调试 */
int64_t debug_wait(a20_handle_t dbg, uint64_t timeout_us, a20_debug_event_info_t *out);  /* WAIT */
int64_t debug_event(a20_handle_t dbg, a20_debug_event_info_t *out);                      /* WAIT */
int64_t debug_resume(a20_handle_t dbg, uint32_t mode);                                   /* CONTROL */
int64_t debug_detach(a20_handle_t dbg);               /* CONTROL */
int64_t debug_kill(a20_handle_t dbg);                 /* SIGNAL */
int64_t debug_read_regs(a20_handle_t dbg, a20_regs_t *out);        /* READ */
int64_t debug_write_regs(a20_handle_t dbg, const a20_regs_t *in);  /* WRITE */
int64_t debug_read(a20_handle_t dbg, uint64_t addr, void *buf, uint64_t len);   /* READ */
int64_t debug_write(a20_handle_t dbg, uint64_t addr, const void *buf, uint64_t len); /* WRITE */
int64_t debug_map_memory(a20_handle_t dbg, uint64_t addr, uint64_t len, uint32_t prot); /* READ */
```

调试能力通过 handle rights 控制。只有持有 task 的 `ADMIN` 权限的进程才能附加调试器（`debug_attach` 在 `proc_debug_attach` 中还会复核 uid/capability，纵深防御）。`A20_OBJ_DEBUG` 的合法权限为 READ | WRITE | WAIT | SIGNAL | STAT | DUP | TRANSFER | CONTROL | ADMIN，持有者可自行用 `handle_replace` 收窄；`spawn`/`thread_create` 返回的 task handle 自带 ADMIN（创建者对创建对象拥有管理权）。

> Debug 分区为完整实现，与 Linux ABI 的 ptrace(2) 共享同一内核状态机（`kernel/proc/debug.c` 的 `proc_debug_*`）。 停止/恢复、寄存器与地址空间访问、exec/exit 事件、syscall 边界停止均可用。 已知边界：无硬件单步（riscv64，与 Linux 一致）、无 TRACEFORK/CLONE 事件、 无 seccomp 集成；`debug_traceme` 与 `debug_attach` 互斥（同 Linux）。契约名为 NATIVE_DEBUG_CONTRACT。

### 8.2 Handle 查询审计

`handle_query` 允许进程查询自己持有的 handle 的类型和权限，但不能查询其他进程的 handle。这是最小权限审计：每个进程只能看到自己的权限。

### 8.3 通道发送者凭证与服务 ACL

`a20_channel_peer_creds` 返回内核在 send 时捕获的发送者快照：pid、uid/euid、gid/egid、主/补充组列表，以及 `cap_effective`/`cap_permitted`/`cap_ambient`。快照随消息保存，recv 把它复制到端点（`valid == 0` 表示尚无有效发送者快照，对应 uid/gid 字段为 `(uint32_t)-1`），因此共享端点上的不同发送者不会互相覆盖身份。存活任务若没有有效的不可变 `sec_cred` 快照（如快照链达到上限 256 或分配失败），`channel_send`/`channel_call` 直接 fail-closed 返回 `-A20_ERR_ACCESS`，禁止降级写入 `0`（root）。svcmgr 从受保护清单 `/etc/a20/services.conf` 读取三种路由：`allow_uid`、`allow_gid`（匹配主组或任一补充组；组名在加载期按 `/etc/group` 的 `name:password:gid:members` 解析）、`allow_caps`（要求 effective 集包含指定掩码），任一匹配即通过。请求方无法伪造这些字段，`SO_PEERCRED`/`channel_peer_creds` 的值都来自内核任务凭证。

**Capability minting**：`A20_REG_OP_MINT_DIRECT` 在通过同样的服务准入后，由 svcmgr 复制服务端点、仅保留请求的 `A20_RIGHT_*` 交集，并附加 handle 级 temporal 预算（op 数 + TTL）。原句柄保留完整权利，只有接收方得到显式 transfer-rights 掩码；句柄的预算随 channel transfer 复制，不能刷新。客户端可用 `a20_registry_mint()` 预取后把 minted handle 放进 `task_spawn` 的 handle manifest 固定槽位，子进程无需运行期再查注册表。

### 8.4 安全审计读取

`kernel/security/audit.c` 提供有界只读 ring，记录 `set*id`、`capset`、`setgroups`、`exec`、Landlock 拒绝，以及 mount/umount、module load/unload、kexec、敏感 ptrace、userns map 与 netfilter 变更。Native ABI 用 `security_audit_read (0x0804)`，Linux ABI 用扩展号 `SYS_a20_audit_read (926)` 读取；两者要求初始命名空间的 `CAP_AUDIT_READ` 或 `CAP_SYS_ADMIN`，因此主动清空能力的 euid 0 任务不能继续读取，而通过 ambient capability 获得 `CAP_AUDIT_READ` 的非 root 进程可以读取。事件身份取自不可变凭证快照；返回 `seq/timestamp/type/result/pid/uid/euid/loginuid/cap_effective/arg0/arg1`，并在 `lost` 中报告 ring 覆盖数量。`user/svc/auditd.c` 仅持 `CAP_AUDIT_READ`，把事件追加到 0600 的 `/var/log/a20-audit.log`（打不开时回退继承的串口句柄）；authd/login 的 `a20_auth_audit()` 也追加到同一文件，认证与内核敏感动作共享一个受保护时间线；ring 本身仍不做磁盘持久化、远端汇聚、签名或轮转，定位是本机内核安全事件的低开销追溯。

---

## 9. 与其他系统的对比

| 特性 | A20OS | Zircon | seL4 | Capsicum |
|------|-------|--------|------|----------|
| 权限模型 | 14 位 rights | ~30 种 rights | CNode cap types | fd capabilities |
| 对象类型 | 14 | ~25 | ~15 | N/A (fd-based) |
| 权限降级 | dup 子集 + transfer 交集 | zx_handle_duplicate | CNode mint | cap_enter |
| 形式化证明 | 文档中的纸笔 SOS 模型（未机器验证） | 无 | Isabelle/HOL | 无 |
| Handle 传递 | channel 共享语义 | channel 移动语义 | IPC endpoint | SCM_RIGHTS |
| 信息流控制 | $\mathcal{L}$-noninterference | 无 | 信息流策略 | 无 |
| 双 ABI 隔离 | 信息流能力边界定理 | 无 | 无 | 在 POSIX 内 |
| 时态能力 | 内核级（expiry + ops） | 无 | 无 | 无 |
| 时态形式化 | SOS 时态证明 | 无 | 无 | 无 |
