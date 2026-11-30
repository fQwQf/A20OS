# 开发者指南文档索引

本目录面向 A20OS 内核与系统开发者，提供从环境配置、编译构建、实例声明、运行调试到工具链内部实现的完整技术指南。

---

## 1. 核心构建、测试与运行

| 文档 | 说明 |
|---|---|
| [build.md](build.md) | 完整构建与运行指南（依赖安装、交叉编译器、QEMU 启动与故障排查） |
| [instances.md](instances.md) | 实例化声明系统（`instances/*.toml` 与 `tools/a20` 统一入口） |
| [test-submodule.md](test-submodule.md) | 可选测试子仓库与集成测试解耦规范（`tests/` submodule 与分层 CI） |
| [debug.md](debug.md) | 内核调试实践指南（GDB 附加、断点设置与 QEMU 调试接口） |
| [boot-model.md](boot-model.md) | 系统启动模型与硬件探测流程（Multiboot2、FDT/DTB、UEFI） |
| [busybox-ramfs.md](busybox-ramfs.md) | 平台 Init 与 RAMFS 引导环境（上游 BusyBox 集成与关机信号流） |

---

## 2. 工具链、子系统与工程规范

| 文档 | 说明 |
|---|---|
| [llvm-toolchain.md](llvm-toolchain.md) | Clang/LLVM 安装、交叉编译、工具边界和启动验证 |
| [tooling-internals.md](tooling-internals.md) | 构建系统与宿主工具技术内幕（`tools/` 脚本原理解析） |
| [userland-submodules.md](userland-submodules.md) | 用户态子模块（Alpine rootfs、musl、ports）同步与管理 |
| [userland-cleanup-validation.md](userland-cleanup-validation.md) | 用户态瘦身与构建产物一致性验证记录 |
| [external-dependencies.md](external-dependencies.md) | 外部依赖项与第三方库准入规范 |
| [documentation-i18n.md](documentation-i18n.md) | 文档国际化、双语构建与增量翻译流水线 |
