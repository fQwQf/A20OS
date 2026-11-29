# 通用 AArch64 EFI 平台

`aarch64-efi` 是不绑定具体整机的 AArch64 UEFI 目标。Surface Laptop 7 也使用该目标，通过 `machine.platform = "surface-laptop-7"` 选择 X1E80100 的 `machine_profile` 与对应启动布局：

- 内存窗口来自 UEFI handoff 的 memory map，`board_boot.h` 只保留加载窗口与引导映射边界。
- GICv3 distributor/redistributor 基址由 ACPI MADT 的 GICD/GICR 记录提供；`aarch64_gicv3_set_bases()` 在 `early_init` 中覆盖架构默认值。
- PCIe ECAM 与总线范围来自 ACPI MCFG；没有 MCFG 时不枚举 PCI。
- CPU 发现读取 MADT GICC 的 MPIDR 与 enabled 标志，CPU 启动通过 PSCI；无 MADT 时只启动 BSP。
- 命令行走 UEFI `LoadOptions`/handoff，板级不再维护 QEMU 专用默认网络参数。

## 构建

```sh
make ARCH=aarch64 BOARD=aarch64-efi ABI=linux \
     DRIVER_DEPLOYMENT=generic RAMFS_USER=1 NET_STACK=native kernel-only
```

`tools/a20 boards` 可列出该目标。默认使用 UEFI loader 的通用分支；Surface 实例通过 `MACHINE_PROFILE=surface-laptop-7` 选择 GOP 采集、Wi-Fi MAC 注入和 Romulus 启动布局，运行期设备与资源仍由 `machine_profile` 发布。

## 当前边界

- 已通过 `kernel-only` 构建；尚未在实体 ACPI 机器上做启动验收。
- 平台设备仍依赖 ACPI namespace 与可加载 `.a20drv`；Surface 的 GCC/reset/TLMM/SMMU 已通过通用 `clk`/`reset`/`pinctrl`/`iommu_stream` provider 发布，GENI/QSPI 等其余资源仍由 `machine_profile` 的静态资源表描述。
- 无 ACPI 的自描述平台应使用 FDT 路径（`qemu-virt-aarch64` 等），不在本目标范围内。
