# Driver Deployment Profiles

A20OS only has two driver deployment profiles: `generic` and `embedded`. The profile describes how artifacts are deployed without changing the unified device/driver model, per-binding protocols, or request/queue lifecycle; both support managed failed-probe and fallible execution stop.

## generic

By default, except for the embedded architectures armv7m/arm32/riscv32, active hosted builds use `DRIVER_DEPLOYMENT=generic`. Optional hardware must be deployed using `.a20drv` packages listed in the architecture-specific manifest, scanned by the driver manager and activated by descriptor placement: kernel modules enter drvmod; user services can only be spawned at Runtime based on whitelisted MMIO and Native ABI boundaries, and packages marked with `SUPERVISED` are only recorded for an external supervisor.

The generic profile has two levels of DriverStore:

| Directory | Purpose | Current Status |
|---|---|---|
| `/boot/drivers` | Early DriverStore; selected `.a20drv` packages are linked as read-only blobs into root ramfs during build and loaded before mounting the real root disk | Exposed by each architecture (such as RISC-V64, `x86_64`, `aarch64`, `loongarch64`) in `early_drivers.c` (where `x86_64` and `aarch64` both consume generated `early-list.h`); may be missing or empty |
| `/bin/lib/drivers` | Runtime DriverStore; regular modules and user services available after root filesystem mount | Used by FAT32 images |

The Early DriverStore is the only permitted mechanism to break the bootstrap cycle where a module sits on the root disk while the root disk driver itself is a module. Startup policy may specify early loading order, while device identity, resources, and placement can still appear only in the ELF `.a20drv` descriptor without restoring sidecar manifests.

The startup lifecycle is split into two entry points: `driver_manager_early_init()` runs after `vfs_init()` and before `mount_block_devices()`, scanning only `/boot/drivers` and activating only kernel modules; `driver_manager_init()` runs after `proc_init()`, registering runtime board devices and scanning `/bin/lib/drivers`, where spawning user services is permitted. Thus early packages cannot mistakenly launch user-space code before process subsystems initialize.

The generic profile links only the driver core, buses, and `GENERIC_KERNEL_SERVICE_SRCS` explicit kernel services: I²C registry, firmware GPIO input adapter, loop/udisk/tun, pty/uart/fbcon, framebuffer/simplefb/lsdc-boot/gpu_core/DRM, audio_core/ALSA, input_mux, and USB core. simplefb and lsdc-boot are startup exceptions for preserving firmware scanout, not a license to statically link all display drivers. Device packages are listed per architecture in `components/drivers.toml` and `tools/mk/driver-modules.mk`, and `EMBEDDED_DEVICE_DRIVER_SRCS` must not be treated as equivalent to the generic package set. The Early set varies by architecture; Runtime receives only that architecture's module list minus the Early set. StarFive/LS2K GMAC, DesignWare I²C, and I²C-HID currently have no generic packages; when `WIFI_RTW89=1`, RTW broker enters `GENERIC_KERNEL_SERVICE_SRCS` in both embedded and generic rather than being embedded-only. New services, embedded drivers, or generic packages must enter their respective ledgers with explicit startup dependencies and resource ownership.

Board-level devices are registered through `platform_bus` with a `hardware_id`, and drivers match by platform ID; the driver core no longer lets busless devices be claimed by arbitrary bus-agnostic drivers, and busless drivers must provide an explicit `match()` to bind (UART serial service matches by device name). Copying transport, IRQ, DMA, or class service implementations inside a module just to relocate sources is prohibited.

Machine-specific clock, reset, GPIO, and pin configuration go through provider/consumer interfaces under `kernel/drivers/clk`, `kernel/drivers/reset`, `kernel/drivers/gpio`, and `kernel/drivers/pinctrl`. Providers are registered by normal platform drivers and consumers hold only opaque handles; module import tables export generic `clk_*` / `reset_*` / `gpio_*` / `pinctrl_*` symbols instead of machine-private exports. Surface's GCC, PCIe reset, TLMM, and Apps SMMU follow this split so `surface_drvmod.c` no longer injects private clock/reset/pin/iommu helpers.

IOMMU belongs to kernel DMA-isolation infrastructure: RISC-V, x86_64 Intel VT-d / AMD-Vi, and AArch64 SMMUv3 providers compile from `kernel/drivers/iommu/*.c` and register with `iommu_ops`. VT-d uses ACPI DMAR root/context tables and four-level IOVA page tables; AMD-Vi uses IVRS, device tables, command/event rings, and four-level page tables; SMMUv3 uses ACPI IORT routing, two-level stream tables, context descriptors, and four-level page tables. All three retain bypass/identity paths for unattached devices and translate only explicitly attached requesters to avoid breaking unrelated DMA silently. Passive IVRS binding, checked aperture claims, and DMA-safe teardown infrastructure remain and cannot be released early under ordinary peripheral rules; see [Native Driver Runtime](native-runtime.md#原生-dma-domain-与页映射).

## embedded

For the full profile, `DRIVER_DEPLOYMENT=embedded` statically links `EMBEDDED_DEVICE_DRIVER_SRCS` with kernel services, filters out `driver_manager.c`, does not build `.a20drv` packages, and neither populates nor scans DriverStore. This static catalog is not an exact superset/union of generic packages: probe modules such as `abi-probe`, `audio-pcm-test`, and `vinput-probe` in `kernel/drvmod/probes/` remain module-only, whereas `goldfish_rtc.c`, `cmos_rtc.c`, `pc_speaker.c`, `hda.c`, `virtio_input.c`, and `tpm.c` have been extracted into shared implementations under `kernel/drivers/` for reuse by both `kernel/drvmod/modules/` wrappers and architecture-scoped `EMBEDDED_DEVICE_DRIVER_SRCS`.

The MCU profile is an exception to this construction pattern: `armv7m` mandates `PROFILE=mcu`, directly wildcarding `BOARD_DRIVER_DIR` (currently `kernel/arch/armv7m/boards/stm32f103/drivers/*.c`) and board platform sources without consuming the full profile's `DRIVER_KERNEL_SRCS`. armv7m, arm32, and riscv32 default to embedded; actual source selection still distinguishes MCU and full-profile branches. `ppc64le` and `loongarch32` are retired and removed from the source tree and no longer appear in the support matrix. Other architectures can explicitly choose embedded, provided capabilities match the actual build branch.

Module wrappers typically reuse shared implementations under `kernel/drivers/` by overriding `DRIVER_REGISTER`; dual deployment holds only when `tools/mk/driver-modules.mk` explicitly supplies the wrapper and architecture manifest entry. embedded is not a second driver model, nor should it spawn STM32-only deployment APIs.

## Build Checks

```sh
make ARCH=riscv64 print-driver-deployment
make ARCH=armv7m print-driver-deployment
make ARCH=x86_64 DRIVER_DEPLOYMENT=embedded kernel-only
```

The output reports both the profile's module count and the `EMBEDDED_DEVICE_DRIVER_SRCS` entry count; for the MCU profile, the latter is not the actual `BOARD_DRIVER_DIR` file count. Kernel object directories are isolated by architecture, board, ABI, and configuration keys rather than relying on legacy -embedded suffixes; check artifact locations with tools/a20 show-vars or Make output, and rebuild matching modules and images when switching profiles.

Build rules are organized by responsibility: the top-level `Makefile` retains global variables, core build graph, and aggregate targets; `tools/mk/driver-deployment.mk` defines profiles, `tools/mk/driver-sources.mk` maintains driver source ledgers, `tools/mk/driver-modules.mk` maintains driver packages and smoke targets, `tools/mk/stm32.mk` handles STM32 targets, and `tools/mk/run-targets.mk` maintains run, image, and debug targets.
