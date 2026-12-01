# 测试与质量门禁总览

A20OS 采用与成熟开源操作系统（Linux / BSD）一致的测试分层理念：**内核主仓库仅保留秒级运行的轻量宿主自检（`selftests`）、安全不变量检查与元数据清单检查**；系统级 QEMU 启动冒烟、故障注入、性能基准与复杂集成测试已完全解耦至独立的测试项目 [a20-tests](https://github.com/fQwQf/a20-tests)（作为 `tests/` 子模块按需加载，详见 [可选测试子仓库规范](dev/test-submodule.md)）。

日常开发与快速验证只需运行主仓入口：`make test`（轻量单测）、`make check`（`check-manifests`、`test`、`check-honesty-policy`、`check-security-host` 聚合）与 `make check-docs`（文档格式/引用/导航/译文一致性）。完整构建检查、集成测试与发布验收规则说明如下。

## 主仓内置检查（宿主侧，无需 `tests/` 与 QEMU）

```bash
make test                 # 主仓轻量 C/Python 宿主自检（别名 host-tests；含 selftests/drivers/）
make check                # 主仓聚合门禁（manifests + test + honesty-policy + security-host）
make check-manifests      # instances/、components/、Makefile 配置一致
make check-honesty-policy # 安全/诚实性否定不变量（21 条）及其 --self-test 回归
make check-security-host  # C auth/DAC 与 Rust cred_state/userns/landlock/seccomp/envelope/keyring 单测（tools/security/keyring_host_test.sh）
make check-driver-dma-paths # tools/check/check_driver_dma_paths.py 禁止驱动数据路径裸用 va_to_pa()
make check-x86-drvmod-isa # x86 drvmod 模块 ISA 门禁
make check-docs           # Markdown 排版、行号引用、MkDocs 导航与译文索引检查
make test-doc-tools       # 文档工具单元测试（需安装 mkdocs 等站点依赖）
```

> **内核内自检与探针构建门控**：驱动及平台内建自检（`kernel/drivers/tests/`）与探针模块（`kernel/drvmod/probes/`：`abi-probe`、`audio-pcm-test`、`vinput-probe`）默认按 `KERNEL_SELFTESTS ?= 0`、`DRIVER_PROBES ?= $(KERNEL_SELFTESTS)` 裁出；带 `selftests = true` 的测试实例或在构建时显式传 `KERNEL_SELFTESTS=1` / `DRIVER_PROBES=1` 才会编入。

## 集成宿主门禁（需先导入 `tests/` 子模块）

初始化 `git submodule update --init tests` 后，可使用以下宿主侧门禁（聚合入口为 `make check-integration-host` 或 `make full-host-tests`）：

```bash
make check-a20-tests           # a20 工具链与内核辅助逻辑单元测试
make check-smoke-cases         # smoke 用例表与 make 目标一致
make check-cluster-unit        # 集群协议、MCU 运行时与有界作业测试
make check-cluster-fuzz        # 集群编解码与运行时 ASan/UBSan
make check-cluster-wakeup      # 集群收包唤醒与 park 竞态
make check-slab-cpu-window     # per-CPU slab 窗口并发检查
make check-virtio-net-completion
make check-pt-mcs-preempt-window
make check-proc-wait-window
make check-wait4-controller
make check-tg-leader-lifetime
make check-pc-drivers          # 可复用 PC 驱动生命周期宿主单测
make check-firmware-model      # 固件/总线/IOMMU 模型宿主单测
make check-abi-boundary        # Linux syscall 覆盖表与登记表一致
make check-drm-abi             # DRM ioctl 编号与线布局对照 Linux UAPI
```

`make check` 仅运行主仓门禁，不因 `tests/` 子模块存在而扩张范围；完整的跨 ABI / 宿主集成回归使用 `make check-integration-host` 与 `make full-host-tests`。

## 构建检查

```bash
make check-kernel-build        # 当前 ARCH/BOARD 的 bring-up 构建
make check-user-build          # 当前 ARCH 的用户态构建
make check-build-matrix        # 多架构内核 + 用户态构建
make check-<arch>-bringup      # 单架构内核 bring-up
make check-<arch>-user         # 单架构用户态
make check-stm32f103           # STM32F103 固件构建
make check-mcu-program-rtl     # ARMv7-M 程序与 RTL 联合构建
```

## QEMU 行为测试

`smoke-*` 和 `check-cluster-*` 在 QEMU 中运行真实 guest。常用入口：

```bash
make smoke-riscv64        # BRINGUP 启动阶段与自动关机
make smoke-abi-linux      # Linux ABI syscall 冒烟
make smoke-mm-stress      # MM/COW 压力
make smoke-vfs-stress     # VFS 并发与一致性
make check-cluster-send   # 单向 SEND 与路由
```

完整目标列表可用 `make -qp | grep '::'` 查询。

## 1.0 验收

功能与性能验收方法见 [1.0 验收规范](releases/v1.0-validation.md)。系统发布范围与质量契约见 [1.0 发布计划](releases/v1.0.md)。
