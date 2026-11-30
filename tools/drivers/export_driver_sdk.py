#!/usr/bin/env python3
"""Export a standalone A20OS Driver SDK bundle for out-of-tree .a20drv builds."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil


ARCH_TOOLCHAIN = {
    "x86_64": {
        "cc": "x86_64-linux-gnu-gcc",
        "ld": "x86_64-linux-gnu-ld",
        "cflags": "-ffreestanding -nostdlib -mno-red-zone -mgeneral-regs-only -fno-pic -fno-pie -mcmodel=large -DCONFIG_X86_64 -DCONFIG_64BIT",
    },
    "aarch64": {
        "cc": "aarch64-linux-gnu-gcc",
        "ld": "aarch64-linux-gnu-ld",
        "cflags": "-ffreestanding -nostdlib -fno-pic -mcmodel=large -mno-outline-atomics -DCONFIG_AARCH64 -DCONFIG_64BIT",
    },
    "riscv64": {
        "cc": "riscv64-linux-gnu-gcc",
        "ld": "riscv64-linux-gnu-ld",
        "cflags": "-ffreestanding -nostdlib -mcmodel=medany -fPIC -mno-relax -march=rv64g -mabi=lp64d -DCONFIG_RISCV64 -DCONFIG_64BIT",
    },
    "loongarch64": {
        "cc": "loongarch64-linux-gnu-gcc",
        "ld": "loongarch64-linux-gnu-ld",
        "cflags": "-ffreestanding -nostdlib -fno-pic -mcmodel=medium -DCONFIG_LOONGARCH64 -DCONFIG_64BIT",
    },
}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--arch", required=True, choices=sorted(ARCH_TOOLCHAIN))
    ap.add_argument("--src", default="kernel/include/driver-sdk")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    tc = ARCH_TOOLCHAIN[args.arch]
    out_dir = Path(args.out)
    inc_dst = out_dir / "include"
    if inc_dst.exists():
        shutil.rmtree(inc_dst)
    shutil.copytree(Path(args.src), inc_dst)

    mk_content = f"""# Standalone A20OS Driver SDK Makefile fragment ({args.arch})
# Usage in an out-of-tree driver Makefile:
#   DRIVER_NAME := my-driver
#   DRIVER_SRCS := my_driver.c
#   include $(DRIVER_SDK)/a20drv.mk

DRIVER_SDK ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
A20_SDK_CC ?= {tc['cc']}
A20_SDK_LD ?= {tc['ld']}
A20_SDK_CFLAGS := -std=gnu99 -O2 -Wall -Wextra -Werror {tc['cflags']} -DCONFIG_DRIVER_MODULE -I$(DRIVER_SDK)/include

DRIVER_OBJS := $(DRIVER_SRCS:.c=.sdk.o)

%.sdk.o: %.c
\t$(A20_SDK_CC) $(A20_SDK_CFLAGS) $(EXTRA_CFLAGS) -c $< -o $@

$(DRIVER_NAME).a20drv: $(DRIVER_OBJS)
\t$(A20_SDK_LD) -r -o $@ $(DRIVER_OBJS)

.PHONY: all clean
all: $(DRIVER_NAME).a20drv

clean:
\trm -f $(DRIVER_OBJS) $(DRIVER_NAME).a20drv
"""
    (out_dir / "a20drv.mk").write_text(mk_content, encoding="utf-8")

    readme = f"""# A20OS Driver SDK ({args.arch})

用于**在内核源码树外**独立编译符合 `A20_DRIVER_ABI_SDK_V1` 或 `A20_DRIVER_ABI_SDK_V2` 的 `.a20drv` 二进制驱动。

v2 在 v1 的类 vtable 之外增加了 DMA 域/SG、IRQ drain、PCI config/MSI-X、workqueue 与 fence 原语；使用 `A20_SDK_DRIVER_DESCRIPTOR_V2` 和 `drv_sdk_register_v2()` 声明并注册，见 `include/a20_drv_sdk_v2.h`。

## 快速使用

在你的外部驱动目录创建 `Makefile`：

```makefile
DRIVER_NAME := my-driver
DRIVER_SRCS := my_driver.c
include $(DRIVER_SDK)/a20drv.mk
```

然后编译并安装到运行中的 A20OS：

```sh
make DRIVER_SDK=/path/to/driver-sdk-{args.arch}
drvctl install my-driver.a20drv my-driver --activate
```
"""
    (out_dir / "README.md").write_text(readme, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
