# 资源命名空间

`/proc/<pid>/ns/{uts,ipc,net,cgroup}` 现在标识真实且被引用的命名空间对象。`clone`/`clone3` 创建成员关系，普通 fork 继承，`unshare` 新建一个域，`setns` 加入由已打开命名空间描述符固定的那个对象。命名空间所有者固定为 user namespace 引用；由更有特权的任务打开描述符不会改变其归属。组合的 NEWUSER 请求先创建该域，再处理资源命名空间。分配失败会回滚命名空间成员关系与凭据。

| 域 | 隔离的资源 |
| --- | --- |
| UTS | 经 uname、setter 与 procfs 暴露的 hostname/domainname |
| IPC | SysV 消息队列、信号量集、共享内存 ID/key，POSIX MQ 名字与计数 |
| Network | socket 端口/监听查找、抽象 Unix 地址、每命名空间独立的接口表与 IPv4 FIB（lo/veth/dummy、MTU/flags/地址、静态路由）、netlink 链路/地址/路由转储、procfs 网络视图、新挂载的 sysfs 网络视图 |
| Cgroup | 命名空间根、procfs 中相对的 cgroup 路径、新挂载 cgroupfs 视图的根 |

切换 IPC 命名空间后，已存在的 SHM 映射与 MQ 描述符仍可用。最后一个命名空间引用会移除其 SysV 资源并 unlink 其 MQ 名字；映射与已打开的 MQ 文件保留各自的底层存储。socket 在 setns、fork 与 accept 之间保持创建时的命名空间。

新建的网络命名空间拥有独立的接口与路由实例（`kernel/net/core/netns.c`）：初始状态是 down 的 loopback（127.0.0.1/8），最多 8 个接口与 32 条 IPv4 路由。`RTM_NEWLINK` 支持 `dummy` 和 `veth` 对（`IFLA_LINKINFO`/`VETH_INFO_PEER`），`RTM_SETLINK` 可用 `IFLA_NET_NS_FD`/`IFLA_NET_NS_PID` 把 veth/dummy 端点移入另一个已注册的网络命名空间，`RTM_DELLINK` 删除接口并清理引用它的路由。MTU、IFF_UP、IPv4 地址/掩码/网关与路由增删都按调用者当前网络命名空间解析；非初始命名空间的 ifindex 只在本域有效，不能借此改写初始命名空间的接口或后端 RIB。veth 对端可以跨域存在，carrier（IFF_RUNNING）随两端管理状态联动。

**边界**：这是接口/路由控制面的最小骨架，不是完整的第二套协议栈。非初始命名空间仍没有独立的 lwIP/BSD 协议实例，veth/dummy 不向协议栈转发帧；该域内的 AF_INET socket 继续只支持 loopback 数据面，AF_PACKET 与 TUN 仍拒绝非初始命名空间。因此它可以承载接口/路由隔离和多租户控制面，但还不能把两个命名空间通过 veth 实际连通到外部网络。非初始域的旧式 `/proc/net/{dev,route,status}` 返回空，避免把初始后端的接口和路由泄漏给容器；接口/路由以 rtnetlink 视图为准。物理网卡不迁移；IPC 与 socket 存储仍使用内核有界的共享分配池。命名空间 procfs 描述符沿用仓库既有的 `type:[inode]` 可读格式；nsfs magic-link 与命名空间所有者 ioctl 的兼容属于另外的工作。不支持的操作返回错误，而不是在没有隔离的情况下成功。

网络骨架另有两条直接门禁：宿主 `NETNS_HOST`（`user/tests/test_netns_host.c` 编译生产 `netns.c`，覆盖 loopback 初始化、veth/dummy、链路状态、地址/路由、跨域移动与拆除）和 QEMU `tools/probes/netns_route_probe.py`（运行 `/bin/netns_route_test`：创建 veth 与 10.42.0.0/24 路由，移动一端到第二个网络命名空间，要求初始域与两个私有域互相看不到对方的接口和路由）。

资源命名空间总门禁为 `make -j8 smoke-resource-ns-x86_64` 与 `make -j8 smoke-resource-ns`，两者运行同一套资源命名空间回归，外加既有的 mount、PID、user namespace 与 procfs 用例。覆盖范围包括跨域拒绝、末次引用后 IPC 的重复拆除、命名空间描述符生命周期、旧 SHM/MQ/socket 句柄、IPv4/IPv6 loopback、继承的成员关系、挂载根与能力归属；目标平台是 x86_64（4 CPU、抢占）与 RISC-V。`make -j8 smoke-vm-fault-x86_64` 另覆盖真实硬件的 GS 读写、fork/exec/COW、稀疏 unmap 与 `no_new_privs`/seccomp ABI 行为。
