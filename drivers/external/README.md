# 外部与第三方驱动目录 (`drivers/external/`)

本目录用于存放**独立于内核核心源码**的第三方或临时合入驱动。

## 设计约定

1. **即插即用**：每个驱动占一个子目录（例如 `drivers/external/<name>/`），内含 `driver.toml` 与 C 源码。放入即可被构建系统自动发现并编入 `.a20drv`，删除目录即可干净移除，无需修改顶层 `Makefile` 或 `components/drivers.toml`。
2. **编译器级边界隔离**：本目录下的驱动**只能**包含 `kernel/include/driver-sdk/`（`-Ikernel/include/driver-sdk`），构建系统不会传入 `-Ikernel` 或 `-Ikernel/include`，从编译期禁止引用内核私有头文件（如 `mm/`、`proc/`、`drivers/core/driver_core.h`）。
3. **二进制 ABI 稳定**：推荐使用 `#include "a20_drv_sdk.h"` 提供的 `A20_DRIVER_ABI_SDK_V1`（`drv_sdk_register_v1` + 不透明设备句柄 `a20_sdk_dev_t`），不依赖内核内部 `driver_t` / `device_t` 结构体偏移。

## `driver.toml` 示例

```toml
name = "my-driver"
sources = ["my_driver.c"]
arches = ["x86_64", "aarch64"]
# 可选：若需要放进 RAMFS Early DriverStore，再填写 early_arches
# early_arches = ["x86_64"]
```
