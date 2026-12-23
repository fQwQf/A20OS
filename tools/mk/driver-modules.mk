# Loadable driver package rules for the generic deployment profile.
#
# All packages are copied into /lib/drivers by the FAT32 image rule.  The
# driver manager owns discovery and activation; this file only builds the
# packages and their smoke targets.

ifeq ($(DRIVER_DEPLOYMENT),generic)

# DRVMOD_MODULES / EARLY_DRVMOD_MODULES are generated from
# components/drivers.toml -- the only place a driver is declared.  Regenerate
# with `make regen-driver-fragment` after editing the TOML; `make
# check-component-registry` fails if the generated file is stale.
include components/drivers.mk

# Surface-specific drivers stay excluded from generic AArch64 images unless
# explicitly requested by MACHINE_PROFILE=surface-laptop-7 or instance selection.
SURFACE_MODULE_NAMES := $(filter surface-%.a20drv,$(DRVMOD_MODULES))
DRVMOD_MODULES := $(filter-out $(SURFACE_MODULE_NAMES),$(DRVMOD_MODULES))
ifeq ($(MACHINE_PROFILE),surface-laptop-7)
SURFACE_BOOT_MODULES := surface-keyboard.a20drv usb-storage.a20drv usb-hub.a20drv usb-hid.a20drv xhci-platform.a20drv surface-usb.a20drv
ifeq ($(RAMFS_DISTRO),1)
SURFACE_RUNTIME_MODULES := $(or $(strip $(DRIVER_SELECTION)),surface-geni-i2c.a20drv surface-i2c-hid.a20drv surface-lid.a20drv surface-touchpad.a20drv surface-wcn7850.a20drv)
else
SURFACE_RUNTIME_MODULES :=
endif
EARLY_DRVMOD_MODULES := $(or $(strip $(EARLY_DRIVER_SELECTION)),$(filter-out dw-sdio.a20drv sunxi-mmc.a20drv,$(EARLY_DRVMOD_MODULES)) $(SURFACE_BOOT_MODULES))
DRVMOD_MODULES := $(sort $(EARLY_DRVMOD_MODULES) $(SURFACE_RUNTIME_MODULES) $(DRIVER_SELECTION))
else ifneq ($(filter para,$(MACHINE_PROFILE))$(filter para-rk,$(BOARD)),)
PARA_BOOT_MODULES := dw-sdio.a20drv sdhci.a20drv ahci.a20drv nvme.a20drv     xhci.a20drv xhci-platform.a20drv usb-hub.a20drv usb-storage.a20drv usb-hid.a20drv usb-cdc-ncm.a20drv     dwmac-rk.a20drv r8169.a20drv rtw89-pci.a20drv aic8800-sdio.a20drv     i2c-designware.a20drv i2c-hid.a20drv es8388-codec.a20drv para-pmu-ec.a20drv ufshcd.a20drv lt6911uxc-csi.a20drv tca8418-keypad.a20drv iqs7211e-tp.a20drv lis2dw12-imu.a20drv
EARLY_DRVMOD_MODULES := $(or $(strip $(EARLY_DRIVER_SELECTION)),$(sort $(filter-out sunxi-mmc.a20drv,$(EARLY_DRVMOD_MODULES)) $(PARA_BOOT_MODULES)))
DRVMOD_MODULES := $(sort $(EARLY_DRVMOD_MODULES) $(DRIVER_SELECTION))
else
ifneq ($(strip $(EARLY_DRIVER_SELECTION)),)
EARLY_DRVMOD_MODULES := $(EARLY_DRIVER_SELECTION)
endif
endif

# Diagnostic / negative-fixture probes are gated by DRIVER_PROBES (defaults to
# KERNEL_SELFTESTS so release/default builds stay free of test probes).
ifeq ($(DRIVER_PROBES),1)
DRVMOD_MODULES += audio-pcm-test.a20drv
else
DRVMOD_MODULES := $(filter-out abi-probe.a20drv,$(DRVMOD_MODULES))
endif

ifeq ($(BOARD):$(RAMFS_DISTRO),x86_64-pc:1)
PC_WORLD_STORE := $(strip $(DRIVER_SELECTION))
PC_WORLD_MODULES := $(PC_WORLD_STORE)
ifneq ($(WIFI_RTW89),1)
PC_WORLD_MODULES := $(filter-out rtw89-pci.a20drv,$(PC_WORLD_MODULES))
endif
endif

ifneq ($(filter $(ARCH),x86_64 aarch64),)
# Generate the overlay from the exact same ordered list as the binary blobs.
EARLY_DRIVER_HEADER := $(BUILD_DIR)/rootfs-drivers/early-list.h
_EARLY_DRIVER_EXPECTED := $(strip $(foreach m,$(EARLY_DRVMOD_MODULES),EARLY_MODULE("$(m)", $(subst -,_,$(basename $(m))))))
ifneq ($(strip $(file < $(EARLY_DRIVER_HEADER))),$(_EARLY_DRIVER_EXPECTED))
$(EARLY_DRIVER_HEADER): FORCE_DRVMOD_FLAGS
endif
$(EARLY_DRIVER_HEADER):
	@mkdir -p $(dir $@)
	@{ $(foreach m,$(EARLY_DRVMOD_MODULES),echo 'EARLY_MODULE("$(m)", $(subst -,_,$(basename $(m))))';) } > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi
$(BUILD_DIR)/arch/$(ARCH)/platform/early_drivers.o: $(EARLY_DRIVER_HEADER)
$(BUILD_DIR)/arch/$(ARCH)/platform/early_drivers.o: private CFLAGS += -I$(dir $(EARLY_DRIVER_HEADER))
endif

# BusyBox kernels keep driver objects independent of source-built userspace.
DRVMOD_BUILD_DIR := $(if $(filter 1,$(RAMFS_USER)),$(BUILD_DIR)/driver-modules,$(USER_BUILD_DIR))
DRVMOD_USER_BUILD_PREREQ := $(if $(filter 1,$(RAMFS_USER)),,$(USER_BUILD_STAMP))

DRVMOD_DIR := kernel/drvmod/modules
DRVMOD_PROBES_DIR := kernel/drvmod/probes
ifeq ($(ARCH),riscv64)
DRVMOD_GCC := $(CCACHE_PREFIX)$(RISCV_ELF_PREFIX)gcc
DRVMOD_CFLAGS := -ffreestanding -nostdlib -mcmodel=medany -fPIC -mno-relax \
                 -march=rv64g -mabi=lp64d -DCONFIG_RISCV64 -Ikernel/arch/riscv64/include -Ikernel/include -Ikernel
else ifeq ($(ARCH),x86_64)
DRVMOD_GCC := $(CCACHE_PREFIX)x86_64-linux-gnu-gcc
DRVMOD_CFLAGS := -ffreestanding -nostdlib -mno-red-zone \
                 -mgeneral-regs-only -fno-pic -fno-pie -mcmodel=large -DCONFIG_X86_64 -Ikernel/arch/x86_64/include -Ikernel/include -Ikernel
else ifeq ($(ARCH),aarch64)
DRVMOD_GCC := $(CCACHE_PREFIX)aarch64-linux-gnu-gcc
DRVMOD_CFLAGS := -ffreestanding -nostdlib -fno-pic -mcmodel=large \
                 -mno-outline-atomics \
                 -DCONFIG_AARCH64 -DCONFIG_NR_CPUS=1 -Ikernel/arch/aarch64/include -Ikernel/include -Ikernel
else ifeq ($(ARCH),loongarch64)
DRVMOD_GCC := $(CCACHE_PREFIX)loongarch64-linux-gnu-gcc
DRVMOD_CFLAGS := -ffreestanding -nostdlib -fno-pic -mcmodel=medium \
                 -DCONFIG_LOONGARCH64 -Ikernel/arch/loongarch64/include -Ikernel/include -Ikernel
endif
ifeq ($(TOOLCHAIN),llvm)
DRVMOD_GCC := $(LLVM_CC) $(LLVM_LINK)
DRVMOD_CFLAGS += -Wno-typedef-redefinition
endif
# The loader protects one executable .text section per package. Keep GCC's
# cold basic blocks in that section when optimizing driver modules.
DRVMOD_TEXT_FLAGS := $(if $(filter llvm,$(TOOLCHAIN)),,-fno-reorder-blocks-and-partition)
DRVMOD_CFLAGS += -O2 $(DRVMOD_TEXT_FLAGS) -fno-builtin -std=gnu99
ifeq ($(ARCH),x86_64)
DRVMOD_CFLAGS += -DCONFIG_NR_CPUS=$(NR_CPUS)
endif
ifeq ($(STORAGE_READ_ONLY),1)
DRVMOD_CFLAGS += -DCONFIG_STORAGE_READ_ONLY
endif
ifeq ($(QEMU_SHARED_SMP),1)
DRVMOD_CFLAGS += -DCONFIG_SHARED_DEVICE_CALL -DCONFIG_SHARED_MMIO_OWNER=0
endif
# A drvmod blob embeds a driver_t, so it shares the kernel's struct layout.  These
# rules list their headers by hand, and any header left off the list turns a
# driver_t or device_t change into a silent ABI mismatch: the blob keeps the old
# offsets while the kernel reads the new ones, and the failure surfaces far away
# as a driver registering with the wrong class.  Generate the real dependency
# list instead of maintaining it by hand.
DRVMOD_CFLAGS += -MMD -MP -DCONFIG_DRIVER_MODULE -DA20_KERNEL_BUILD
ifeq ($(KERNEL_SELFTESTS),1)
DRVMOD_CFLAGS += -DCONFIG_KERNEL_SELFTESTS
endif
ifeq ($(DRIVER_BOOT_SELFTESTS),1)
DRVMOD_CFLAGS += -DCONFIG_DRIVER_BOOT_SELFTESTS
endif
ifneq ($(filter $(ARCH),riscv64 x86_64 aarch64 loongarch64),)
DRVMOD_CFLAGS += -DCONFIG_64BIT
endif

# Isolated SDK CFLAGS for drivers/external/: strips kernel-internal -I paths
# and exposes ONLY kernel/include/driver-sdk so external drivers cannot include
# private kernel headers.
DRVMOD_SDK_CFLAGS := $(filter-out -Ikernel -Ikernel/include -Ikernel/arch/$(ARCH)/include,$(DRVMOD_CFLAGS)) -Ikernel/include/driver-sdk -Wall -Wextra -Werror

EXTERNAL_DRVMOD_MK := $(BUILD_DIR)/external-drivers.mk
EXTERNAL_DRVMOD_MANIFESTS := $(wildcard drivers/external/*/driver.toml)
$(EXTERNAL_DRVMOD_MK): tools/drivers/scan_external_drivers.py $(EXTERNAL_DRVMOD_MANIFESTS)
	@mkdir -p $(dir $@)
	@$(PYTHON) tools/drivers/scan_external_drivers.py --arch $(ARCH) --out $@
-include $(EXTERNAL_DRVMOD_MK)

# Consume the dependency lists those flags generate.  -MP keeps a rule buildable
# after its header is deleted, and -include (rather than a wildcard prerequisite)
# is what lets a freshly generated .d file take effect on the next run.
-include $(wildcard $(DRVMOD_BUILD_DIR)/*.d)

# The user build and generic driver packages share USER_BUILD_DIR.  On a fresh
# parallel build, USER_BUILD_STAMP may run `make -C user clean` while a driver
# compiler is writing its output, removing the directory after the driver's
# mkdir and making the compile fail with ENOENT.  Finish the user build (and
# any required clean) before allowing driver package recipes to enter the
# shared directory.  This must be a normal prerequisite: when a profile change
# rebuilds USER_BUILD_STAMP, its clean step can remove driver files that Make
# had already found during dependency discovery.  A normal dependency makes
# those packages stale and rebuilds them after the clean finishes.
# Ordinary kernels share build/user/<arch> across CPU and driver profiles.
# A changed inline CPU helper or smoke/read-only flag must rebuild the packages
# even when their C sources and the userspace build identity are unchanged.
# Keep one current stamp so switching A -> B -> A also invalidates B's objects.
drvmod_shellquote = '$(subst ','"'"',$(1))'
DRVMOD_BUILD_FLAGS := $(DRVMOD_BUILD_DIR)/.driver-build-flags
_DRVMOD_FLAGS_SIG := $(strip $(DRVMOD_GCC) $(DRVMOD_CFLAGS) DRVMOD_SMOKE=$(DRVMOD_SMOKE))
.PHONY: FORCE_DRVMOD_FLAGS
FORCE_DRVMOD_FLAGS:
ifneq ($(strip $(file < $(DRVMOD_BUILD_FLAGS))),$(_DRVMOD_FLAGS_SIG))
$(DRVMOD_BUILD_FLAGS): FORCE_DRVMOD_FLAGS
endif
$(DRVMOD_BUILD_FLAGS): $(DRVMOD_USER_BUILD_PREREQ)
	@mkdir -p $(dir $@)
	@printf '%s\n' $(call drvmod_shellquote,$(DRVMOD_GCC)) $(call drvmod_shellquote,$(DRVMOD_CFLAGS)) $(call drvmod_shellquote,DRVMOD_SMOKE=$(DRVMOD_SMOKE)) > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi
$(addprefix $(DRVMOD_BUILD_DIR)/,$(DRVMOD_MODULES)): tools/mk/driver-modules.mk $(DRVMOD_USER_BUILD_PREREQ) $(DRVMOD_BUILD_FLAGS)

# Early DriverStore packages: linked into the kernel root ramfs and loaded
# before the real root disk is mounted.  Every driver that can own the root
# block device (virtio-blk, virtio-scsi, AHCI, dw-sdio) plus the base RTC
# must be present here; anything else may live in the Runtime DriverStore.
ifeq ($(DRIVER_DEPLOYMENT),generic)
ifeq ($(ARCH),x86_64)
EARLY_DRIVER_BFD := elf64-x86-64 -B i386:x86-64
else ifneq ($(filter $(ARCH),riscv64 aarch64 loongarch64),)
EARLY_DRIVER_BFD_riscv64 := elf64-littleriscv -B riscv:rv64
EARLY_DRIVER_BFD_aarch64 := elf64-littleaarch64 -B aarch64
EARLY_DRIVER_BFD_loongarch64 := elf64-loongarch -B loongarch
EARLY_DRIVER_BFD := $(EARLY_DRIVER_BFD_$(ARCH))
endif
endif
EARLY_DRIVER_BLOBS := $(addprefix $(BUILD_DIR)/rootfs-drivers/,$(EARLY_DRVMOD_MODULES:.a20drv=.o))
RUNTIME_DRVMOD_MODULES := $(filter-out $(EARLY_DRVMOD_MODULES),$(DRVMOD_MODULES))

# Optional instance-driven runtime driver selection (tools/a20
# [rootfs].drivers; see docs/zh/dev/instances.md).  Restricts which packages land in
# /lib/drivers; early DriverStore members are always built and embedded.
# a20 validates the names against components/drivers.toml before make runs.
ifneq ($(strip $(DRIVER_SELECTION)),)
RUNTIME_DRVMOD_MODULES := $(DRIVER_SELECTION)
endif

$(BUILD_DIR)/rootfs-drivers/%.o: $(DRVMOD_BUILD_DIR)/%.a20drv
	@mkdir -p $(dir $@)
	cd $(DRVMOD_BUILD_DIR) && $(OBJCOPY) -I binary -O $(word 1,$(EARLY_DRIVER_BFD)) -B $(word 3,$(EARLY_DRIVER_BFD)) \
		--rename-section .data=.rodata.rootfs_drivers,alloc,load,readonly,data,contents $*.a20drv "$(abspath $@)"

ifeq ($(MACHINE_PROFILE),surface-laptop-7)
SURFACE_MODULE_FLAGS := -O2 -I$(BOARD_INCLUDE_DIR) -I$(SURFACE_PLATFORM_DIR) -I$(WCN7850_DIR) -mgeneral-regs-only -fno-builtin -fno-stack-protector \
    $(if $(filter 1,$(WIFI_WCN7850)),-DCONFIG_WIFI_WCN7850)
DRVMOD_CFLAGS += -UCONFIG_NR_CPUS -DCONFIG_NR_CPUS=$(NR_CPUS) $(SURFACE_MODULE_FLAGS)

SURFACE_WCN_SRCS := $(addprefix $(SURFACE_PLATFORM_DIR)/,surface_wcn_platform.c surface_wcn_pcie.c surface_wcn_power.c surface_pcie_smmu.c wcn7850_bus.c) \
                    $(wildcard $(WCN7850_DIR)/*.c)
SURFACE_PACKAGE_SRCS_touchpad := surface_qspi.c drivers/spi/geni-qspi.c drivers/hid/hid-spi.c drivers/hid/ipts/ipts-touchpad.c drivers/hid/ipts/ipts_heatmap.c
SURFACE_PACKAGE_SRCS_wcn7850 := $(notdir $(SURFACE_WCN_SRCS))
SURFACE_MODULE_BUILD_DIR := $(DRVMOD_BUILD_DIR)/surface

$(SURFACE_MODULE_BUILD_DIR)/%.o: $(SURFACE_PLATFORM_DIR)/%.c $(DRVMOD_BUILD_FLAGS)
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(SURFACE_MODULE_BUILD_DIR)/%.o: $(WCN7850_DIR)/%.c $(DRVMOD_BUILD_FLAGS)
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(SURFACE_MODULE_BUILD_DIR)/drivers/%.o: kernel/drivers/%.c $(DRVMOD_BUILD_FLAGS)
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

SURFACE_ENTRY_OBJS := $(patsubst surface-%.a20drv,$(SURFACE_MODULE_BUILD_DIR)/entry-%.o,$(SURFACE_MODULE_NAMES))
$(SURFACE_ENTRY_OBJS): $(SURFACE_MODULE_BUILD_DIR)/entry-%.o: $(SURFACE_PLATFORM_DIR)/module.c $(DRVMOD_BUILD_FLAGS)
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -DSURFACE_PACKAGE_$(shell printf '%s' '$*' | tr '[:lower:]-' '[:upper:]_') -c $< -o $@

SURFACE_TOUCHPAD_OBJS := $(addprefix $(SURFACE_MODULE_BUILD_DIR)/,$(SURFACE_PACKAGE_SRCS_touchpad:.c=.o))
SURFACE_WCN_OBJS := $(addprefix $(SURFACE_MODULE_BUILD_DIR)/,$(SURFACE_PACKAGE_SRCS_wcn7850:.c=.o))
$(DRVMOD_BUILD_DIR)/surface-keyboard.a20drv: $(addprefix $(SURFACE_MODULE_BUILD_DIR)/drivers/,char/geni-uart.o input/surface-aggregator/keyboard.o)
$(DRVMOD_BUILD_DIR)/surface-usb.a20drv: $(SURFACE_MODULE_BUILD_DIR)/drivers/usb/host/dwc3-retained.o
$(DRVMOD_BUILD_DIR)/surface-geni-i2c.a20drv: $(SURFACE_MODULE_BUILD_DIR)/drivers/i2c/geni-i2c.o
$(DRVMOD_BUILD_DIR)/surface-touchpad.a20drv: $(SURFACE_TOUCHPAD_OBJS)
$(DRVMOD_BUILD_DIR)/surface-wcn7850.a20drv: $(SURFACE_WCN_OBJS)

$(addprefix $(DRVMOD_BUILD_DIR)/,$(SURFACE_MODULE_NAMES)): $(DRVMOD_BUILD_DIR)/surface-%.a20drv: $(SURFACE_MODULE_BUILD_DIR)/entry-%.o
	$(DRVMOD_GCC) -nostdlib -no-pie -Wl,-r,--build-id=none $(filter %.o,$^) -o $@

.SECONDARY: $(SURFACE_TOUCHPAD_OBJS) $(SURFACE_WCN_OBJS) $(SURFACE_ENTRY_OBJS)
-include $(wildcard $(SURFACE_MODULE_BUILD_DIR)/*.d $(SURFACE_MODULE_BUILD_DIR)/drivers/*/*.d $(SURFACE_MODULE_BUILD_DIR)/drivers/*/*/*.d)
endif

$(DRVMOD_BUILD_DIR)/rtc.a20drv: $(DRVMOD_DIR)/goldfish_rtc.c kernel/drivers/rtc/goldfish_rtc.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/abi-probe.a20drv: $(DRVMOD_PROBES_DIR)/abi_probe.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/audio-pcm-test.a20drv: $(DRVMOD_PROBES_DIR)/audio_pcm_test.c \
		kernel/include/drvmod/drvmod.h kernel/include/drivers/audio/audio_core.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/pc-spkr.a20drv: $(DRVMOD_DIR)/pc_spkr.c kernel/drivers/audio/pc_speaker.c \
		kernel/include/drivers/audio/pc_speaker.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/cmos-rtc.a20drv: $(DRVMOD_DIR)/cmos_rtc.c kernel/drivers/rtc/cmos_rtc.c \
		kernel/include/drvmod/drvmod.h kernel/include/drivers/rtc/cmos_rtc.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/vinput.a20drv: $(DRVMOD_DIR)/vinput.c kernel/drivers/input/virtio_input.c \
		kernel/include/drvmod/drvmod.h kernel/include/drivers/input/virtio_input.h \
		kernel/include/drivers/dual/virtio_mmio.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/hda.a20drv: $(DRVMOD_DIR)/hda.c kernel/drivers/audio/hda.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) $(if $(filter 1,$(DRVMOD_SMOKE)),-DCONFIG_HDA_SMOKE_TEST,) -c $< -o $@

$(DRVMOD_BUILD_DIR)/nvme.a20drv: $(DRVMOD_DIR)/nvme.c kernel/drivers/block/nvme.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) $(if $(filter 1,$(DRVMOD_SMOKE)),-DCONFIG_NVME_SMOKE_TEST,) -c $< -o $@

$(DRVMOD_BUILD_DIR)/tpm.a20drv: $(DRVMOD_DIR)/tpm.c kernel/drivers/security/tpm.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/ps2.a20drv: $(DRVMOD_DIR)/ps2.c kernel/drivers/input/ps2.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/vinput-probe.a20drv: $(DRVMOD_PROBES_DIR)/vinput_probe.c \
		kernel/include/drvmod/drvmod.h kernel/include/drivers/dual/drv_env.h \
		kernel/include/drivers/dual/virtio_input.h kernel/include/drivers/dual/virtio_mmio.h \
		kernel/include/drivers/virtio_ids.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/virtio-blk.a20drv: $(DRVMOD_DIR)/virtio_blk.c \
		kernel/drivers/block/virtio_blk.c kernel/include/drvmod/drvmod.h \
		kernel/include/drivers/block/virtio_blk.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/virtio-scsi.a20drv: $(DRVMOD_DIR)/virtio_scsi.c \
		kernel/drivers/block/virtio_scsi.c kernel/include/drvmod/drvmod.h \
		kernel/include/drivers/block/virtio_blk.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/ahci.a20drv: $(DRVMOD_DIR)/ahci.c \
		kernel/drivers/block/ahci.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -DCONFIG_AHCI -c $< -o $@

$(DRVMOD_BUILD_DIR)/dw-sdio.a20drv: $(DRVMOD_DIR)/dw_sdio.c \
		kernel/drivers/block/dw_sdio.c kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/sunxi-mmc.a20drv: $(DRVMOD_DIR)/sunxi_mmc.c \
		kernel/drivers/block/sunxi_mmc.c kernel/drivers/block/sunxi_mmc_core.c \
		kernel/include/drivers/block/sunxi_mmc.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/sdhci.a20drv: $(DRVMOD_DIR)/sdhci.c \
		kernel/drivers/block/sdhci.c kernel/drivers/block/sdhci_core.c \
		kernel/include/drivers/block/sdhci.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/virtio-net.a20drv: $(DRVMOD_DIR)/virtio_net.c \
		kernel/drivers/net/virtio_net.c kernel/include/drivers/block/virtio_blk.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/virtio-gpu.a20drv: $(DRVMOD_DIR)/virtio_gpu.c \
		kernel/drivers/gpu/virtio_gpu.c kernel/include/drivers/block/virtio_blk.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/vmsvga.a20drv: $(DRVMOD_DIR)/vmsvga.c kernel/drivers/gpu/vmsvga.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/virtio-snd.a20drv: $(DRVMOD_DIR)/virtio_snd.c \
		kernel/drivers/audio/virtio_snd.c kernel/include/drivers/block/virtio_blk.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/sunxi-codec.a20drv: $(DRVMOD_DIR)/sunxi_audio.c \
		kernel/drivers/audio/sunxi_audio.c kernel/drivers/audio/pcm_period_ring.h \
		kernel/include/drivers/audio/sunxi_audio.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/rk817-codec.a20drv: $(DRVMOD_DIR)/rk817_audio.c \
		kernel/drivers/audio/rk817_audio.c kernel/drivers/audio/pcm_period_ring.h \
		kernel/drivers/audio/pl330_audio_program.h \
		kernel/include/drivers/audio/rk817_audio.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/sg2002-audio.a20drv: $(DRVMOD_DIR)/sg2002_audio.c \
		kernel/drivers/audio/sg2002_audio.c kernel/drivers/audio/sg2002_audio_hw.h \
		kernel/drivers/audio/pcm_period_ring.h \
		kernel/include/drivers/audio/sg2002_audio.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

# These settings affect only this driver, not the common userland build ID.
# Recheck the header on each build, but change its timestamp only when the
# resolved values change. Switching presets (including back to defaults)
# therefore rebuilds the module and its dependent images without make clean.
VIRTIO_CONSOLE_PROFILE ?= throughput
VPORT_CONFIG_HEADER := $(DRVMOD_BUILD_DIR)/.virtio-console-config.h
vport_shellquote = '$(subst ','"'"',$(1))'
VPORT_CONFIG_ARGS = --profile $(call vport_shellquote,$(VIRTIO_CONSOLE_PROFILE)) \
    $(if $(strip $(VIRTIO_CONSOLE_RX_SLOTS)),--rx-slots $(call vport_shellquote,$(VIRTIO_CONSOLE_RX_SLOTS))) \
    $(if $(strip $(VIRTIO_CONSOLE_TX_SLOTS)),--tx-slots $(call vport_shellquote,$(VIRTIO_CONSOLE_TX_SLOTS))) \
    $(if $(strip $(VIRTIO_CONSOLE_BUFFER_SIZE)),--buffer-size $(call vport_shellquote,$(VIRTIO_CONSOLE_BUFFER_SIZE))) \
    $(if $(strip $(VIRTIO_CONSOLE_RING_SIZE)),--ring-size $(call vport_shellquote,$(VIRTIO_CONSOLE_RING_SIZE)))
.PHONY: FORCE_VPORT_CONFIG
FORCE_VPORT_CONFIG:
$(VPORT_CONFIG_HEADER): tools/virtio_console_config.py $(DRVMOD_USER_BUILD_PREREQ) FORCE_VPORT_CONFIG
	@$(PYTHON) tools/virtio_console_config.py $(VPORT_CONFIG_ARGS) --output $(call vport_shellquote,$@)

$(DRVMOD_BUILD_DIR)/virtio-console.a20drv: $(DRVMOD_DIR)/virtio_console.c $(VPORT_CONFIG_HEADER) \
		kernel/drivers/char/virtio_console.c \
		kernel/include/drivers/char/virtio_console.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -include $(call vport_shellquote,$(VPORT_CONFIG_HEADER)) -c $< -o $@

$(DRVMOD_BUILD_DIR)/virtio-rng.a20drv: $(DRVMOD_DIR)/virtio_rng.c \
		kernel/drivers/char/virtio_rng.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/e1000.a20drv: $(DRVMOD_DIR)/e1000.c kernel/drivers/net/e1000.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(addprefix $(DRVMOD_BUILD_DIR)/,i2c-designware.a20drv i2c-hid.a20drv rtw89-pci.a20drv): $(DRVMOD_BUILD_DIR)/%.a20drv: $(DRVMOD_DIR)/%.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -fno-stack-protector -c $< -o $@

$(DRVMOD_BUILD_DIR)/dwmac-rk.a20drv: $(DRVMOD_DIR)/dwmac_rk.c 		kernel/drivers/net/dwmac_rk.c kernel/include/drivers/net/dwmac_rk.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/aic8800-sdio.a20drv: $(DRVMOD_DIR)/aic8800_sdio.c 		kernel/drivers/net/aic8800_broker.c kernel/include/uapi/a20/aic8800.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/usb-cdc-ncm.a20drv: $(DRVMOD_DIR)/usb_cdc_ncm.c 		kernel/drivers/usb/class/usb_cdc_ncm.c kernel/include/drivers/usb/usb_cdc_ncm.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/es8388-codec.a20drv: $(DRVMOD_DIR)/es8388_audio.c 		kernel/drivers/audio/es8388_i2s.c kernel/include/drivers/audio/es8388_i2s.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/ufshcd.a20drv: $(DRVMOD_DIR)/ufshcd.c 		kernel/drivers/block/ufshcd_rk.c kernel/include/uapi/a20/para_pocket.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/lt6911uxc-csi.a20drv: $(DRVMOD_DIR)/lt6911uxc_csi.c 		kernel/drivers/platform/para/lt6911uxc_csi.c kernel/include/uapi/a20/para_pocket.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/tca8418-keypad.a20drv: $(DRVMOD_DIR)/tca8418_keypad.c 		kernel/drivers/input/tca8418_keypad.c kernel/include/uapi/a20/para_pocket.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/iqs7211e-tp.a20drv: $(DRVMOD_DIR)/iqs7211e_tp.c 		kernel/drivers/input/iqs7211e_tp.c kernel/include/uapi/a20/para_pocket.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/lis2dw12-imu.a20drv: $(DRVMOD_DIR)/lis2dw12_imu.c 		kernel/drivers/input/lis2dw12_imu.c kernel/include/uapi/a20/para_pocket.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/para-pmu-ec.a20drv: $(DRVMOD_DIR)/para_pmu_ec.c 		kernel/drivers/platform/para/para_pmu_ec.c kernel/include/uapi/a20/para_pmu.h kernel/include/drvmod/drvmod.h
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/r8169.a20drv: $(DRVMOD_DIR)/r8169.c kernel/drivers/net/r8169.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/rtl8139.a20drv: $(DRVMOD_DIR)/rtl8139.c kernel/drivers/net/rtl8139.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/xhci.a20drv: $(DRVMOD_DIR)/xhci.c kernel/drivers/usb/host/xhci.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/xhci-platform.a20drv: $(DRVMOD_DIR)/xhci_platform.c kernel/drivers/usb/host/xhci.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/usb-hid.a20drv: $(DRVMOD_DIR)/usb_hid.c kernel/drivers/usb/class/usb_hid.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/usb-hub.a20drv: $(DRVMOD_DIR)/usb_hub.c kernel/drivers/usb/class/usb_hub.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

$(DRVMOD_BUILD_DIR)/usb-storage.a20drv: $(DRVMOD_DIR)/usb_storage.c kernel/drivers/usb/class/usb_storage.c
	@mkdir -p $(dir $@)
	$(DRVMOD_GCC) $(DRVMOD_CFLAGS) -c $< -o $@

.PHONY: virtio-blk-module drvmod-modules drvmod-examples check-x86-drvmod-isa

virtio-blk-module: $(DRVMOD_BUILD_DIR)/virtio-blk.a20drv

ifeq ($(ARCH),x86_64)
X86_DRVMOD_ELFS := $(addprefix $(DRVMOD_BUILD_DIR)/,$(DRVMOD_MODULES))
check-x86-drvmod-isa: $(X86_DRVMOD_ELFS) tools/check/check_x86_drvmod_isa.py
	$(PYTHON) tools/check/check_x86_drvmod_isa.py $(X86_DRVMOD_ELFS)
drvmod-modules: check-x86-drvmod-isa
endif

drvmod-modules: $(addprefix $(DRVMOD_BUILD_DIR)/,$(DRVMOD_MODULES))
drvmod-examples: drvmod-modules

$(FAT32_IMG): drvmod-modules $(addprefix $(DRVMOD_BUILD_DIR)/,$(RUNTIME_DRVMOD_MODULES))

DRIVER_STORE_USER_PACKAGES = $(notdir $(NATIVE_RTCDD_BIN)) \
                             $(notdir $(NATIVE_UBDD_BIN)) \
                             $(notdir $(NATIVE_UINPUTD_BIN)) \
                             $(notdir $(NATIVE_UEDUD_BIN))

else

DRIVER_STORE_USER_PACKAGES :=

drvmod-modules:
	@echo "drvmod-modules: skipped (DRIVER_DEPLOYMENT=embedded)"
drvmod-examples: drvmod-modules

endif

.PHONY: driver-sdk
driver-sdk:
	$(PYTHON) tools/drivers/export_driver_sdk.py --arch $(ARCH) --out build/driver-sdk-$(ARCH)
	@echo "Driver SDK exported to build/driver-sdk-$(ARCH)"
