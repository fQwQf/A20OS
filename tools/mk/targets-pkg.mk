# ================================================================
# A20OS package system (apk) —— 包构建、仓库与镜像组装
# ================================================================
# 文档：docs/zh/packaging/overview.md
#
#   make pkgs          # 将构建产物打成 .apk（默认 a20-base a20-drivers a20-kernel）
#   make pkg-repo      # pkgs + 建立本地仓库 build/repo/<arch>（签名索引）
#   make image-world   # pkg-repo + 按 world 清单组装 rootfs 镜像
#   make pkg-key       # 生成本地开发签名密钥（build/keys/，不提交）
#
# 常用变量：
#   PKG_RECIPES   要打包的 recipe 名列表（默认核心五件）
#   PKG_WORLD     packages/world/ 下的清单名（默认 base）
#   PKG_SIZE_MB   镜像大小（默认 512；桌面 world 见 PKG_SIZE_MB_GUI）
#   PKG_ALPINE    image-world 是否引入 Alpine 仓库（默认 1；纯本地组合设 0）
#   PKG_SIGN_KEY  签名私钥（默认 build/keys/a20os-dev.rsa，自动生成）
#
# vim/git/gcc 等移植软件不再走 recipe：直接从 Alpine 上游仓库按 world 清单
# 解析即可（devel / devtools world 已经包含它们）。旧的 extra 包流程已退役，
# 见 tools/mk/targets-extra.mk。

PKG_ARCH      ?= $(ARCH)
PKG_VARIANT   ?= $(USER_VARIANT)
PKG_KEYS_DIR  ?= build/keys
PKG_SIGN_KEY  ?= $(PKG_KEYS_DIR)/a20os-dev.rsa
PKG_KEY_NAME  ?= a20os-dev.rsa.pub
PKG_OUT_DIR   := build/packages/$(PKG_ARCH)
PKG_REPO_DIR  ?= build/repo
PKG_IMAGE_DIR ?= build/images
# a20-base 与 a20-min 是**互斥的替代**用户态（都 provide a20-userland），
# 默认两个都打：CI 的 pkg-repo 由此验证两个 recipe 都能构建，并让 min.world
# 在发布的仓库里可用。只想要其中一个时覆盖本变量即可。
PKG_RECIPES   ?= a20-base a20-min a20-auth a20-corpus-tools $(if $(or $(filter embedded,$(DRIVER_DEPLOYMENT)),$(PC_WORLD_STORE)),,a20-drivers) a20-kernel
PKG_WORLD     ?= base
PKG_WORLD_ADDONS ?=
WITH_WINE     ?= 0
PKG_SIZE_MB_DEFAULT ?= 512
PKG_SIZE_MB   ?= $(PKG_SIZE_MB_DEFAULT)
PKG_ALPINE    ?= 1

# 可选：在标准 XFCE 桌面中显式启用 Wine + Mesa Venus + DXVK（以及 aarch64 FEX-Emu）。
# 默认关闭（WITH_WINE=0），不影响默认 XFCE 镜像与缓存键。
ifeq ($(WITH_WINE),1)
ifeq ($(filter x86_64 aarch64,$(PKG_ARCH)),)
$(error WITH_WINE=1 only supports PKG_ARCH=x86_64 or aarch64 (got PKG_ARCH=$(PKG_ARCH)))
endif
ifneq ($(PKG_WORLD),xfce)
$(error WITH_WINE=1 only supports PKG_WORLD=xfce (got PKG_WORLD=$(PKG_WORLD)))
endif
PKG_RECIPES += a20-wine a20-mesa-venus a20-dxvk $(if $(filter aarch64,$(PKG_ARCH)),a20-fex-wine)
PKG_WORLD_ADDONS += packages/world/addons/wine.list
PKG_WINE_DEPS := wine-artifacts
endif

# 服务器 world 的远程入口：镜像里没有密码（密码一旦烤进镜像就等于永久泄露），
# 只能烤公钥。调用方给出自己的公钥路径，空格分隔多个；为空则镜像不带任何
# authorized_keys（dropbear 仍会启动，但没人能登进去）。
#   make image-world PKG_WORLD=server SSH_PUBKEY=~/.ssh/id_ed25519.pub
SSH_PUBKEY    ?=

# 桌面 world（xfce 等）解包后 >1 GiB，通用默认 512 MiB 装不下（mkfs.ext4 会以
# "Could not allocate block in ext2 filesystem" 失败，看起来像磁盘满）。只要调用方
# 没显式给出大小，桌面 world 就提升到 PKG_SIZE_MB_GUI；非桌面 world 仍用默认值。
PKG_SIZE_MB_GUI   ?= $(if $(filter 1,$(WITH_WINE)),5120,4096)
PKG_WORLD_GUI     ?= xfce
PKG_SIZE_MB_WORLD := $(if $(filter $(PKG_SIZE_MB_DEFAULT),$(PKG_SIZE_MB)),$(if $(filter $(PKG_WORLD_GUI),$(PKG_WORLD)),$(PKG_SIZE_MB_GUI),$(PKG_SIZE_MB)),$(PKG_SIZE_MB))

# 同理：桌面跑 Xwayland + 软件 GL，通用默认的 1G 一定会被 OOM 杀掉（Xwayland 首当其冲）。
# 调用方没显式指定内存时，GUI 入口把内存提升到这个值。
QEMU_MEMORY_DEFAULT ?= 1G
QEMU_MEMORY_GUI     ?= 4G
QEMU_MEMORY_WORLD   := $(if $(filter $(QEMU_MEMORY_DEFAULT),$(QEMU_MEMORY)),$(QEMU_MEMORY_GUI),$(QEMU_MEMORY))

# 可选：往 world 镜像里注入本地媒体文件（演示视频等）。GUI_MEDIA 可写空格
# 分隔的多个文件或目录，全部落到镜像内 $(GUI_MEDIA_DIR)/。
#   make run-gui-x86_64 GUI_MEDIA=/path/to/video.mp4
#   make run-gui-x86_64 GUI_MEDIA="/a.mp4 /b.mp4 clips/"
# 桌面里用 parole / mpv 打开，或在 Thunar 里双击即可播放。
# 桌面 world 默认从 build/minecraft/* 注入与目标架构兼容的完整客户端。
# 显式传 GUI_MEDIA= 可关闭自动注入，媒体也计入桌面基础盘的缓存键。
# 根据 natives 的 ELF 架构筛选，不能只剔除外架构 .so 后留下不能运行的客户端。
#
# 自动注入只对桌面 world 生效。PKG_WORLD 由调用方（a20 run / run-world）给出，
# 在本行展开时已知，所以可以直接判。非桌面 world 注入媒体是纯粹的伤害：一份
# 535 MiB 的 Minecraft 数据集进没有 JVM、没有启动器、没有桌面的 server 镜像，
# 既塞不进 world_size_mb=512 的 ext4（表现为 mkfs.ext4 的 "Could not allocate
# block"，看着像磁盘满），又让 server 镜像白白多占几百 MiB。
GUI_MEDIA_AUTO     = $(shell $(PYTHON) packages/overlay/xfce/usr/lib/a20/minecraft/select.py --media build/minecraft --arch $(PKG_ARCH) --all)
GUI_MEDIA          ?= $(if $(filter $(PKG_WORLD_GUI),$(PKG_WORLD)),$(GUI_MEDIA_AUTO),)
GUI_MEDIA_DIR      ?= /usr/share/a20-media
GUI_MEDIA_OVERLAY  := build/overlay-media/$(PKG_WORLD)-$(PKG_ARCH)

.PHONY: pkg-key pkgs pkgs-check pkg-repo image-world run-world run-world-gui wine-artifacts

wine-artifacts:
	$(PYTHON) tools/packaging/build_mesa_venus.py --arch "$(PKG_ARCH)"
	$(PYTHON) tools/packaging/fetch_dxvk.py --arch "$(PKG_ARCH)"
	$(PYTHON) tools/packaging/build_wine.py --arch "$(PKG_ARCH)" --mode $(if $(filter aarch64,$(PKG_ARCH)),arm64ec,wow64)
	$(if $(filter aarch64,$(PKG_ARCH)),$(PYTHON) tools/packaging/fetch_fex.py --arch aarch64)

# 本地开发签名密钥：不入库，仅用于本机/CI 内的签名验证闭环。
# 正式发布密钥由 CI secret 注入（见 docs/zh/packaging/repository.md）。
pkg-key:
	$(PYTHON) tools/pkg.py pkg-key  \
	--recipes "$(PKG_RECIPES)" --arch "$(PKG_ARCH)" --variant "$(PKG_VARIANT)" \
	--build-dir "$(BUILD_DIR)" --out-dir "$(PKG_OUT_DIR)" \
	--repo-dir "$(PKG_REPO_DIR)" --image-dir "$(PKG_IMAGE_DIR)" \
	--keys-dir "$(PKG_KEYS_DIR)" --sign-key "$(PKG_SIGN_KEY)" \
	--key-name "$(PKG_KEY_NAME)" --world "$(PKG_WORLD)" \
	--size-mb "$(PKG_SIZE_MB_WORLD)" --alpine "$(PKG_ALPINE)"
# 只校验 recipe 与产物路径，不写包（CI 快速门禁用）。
pkgs-check:
	$(PYTHON) tools/pkg.py pkgs-check  \
	--recipes "$(PKG_RECIPES)" --arch "$(PKG_ARCH)" --variant "$(PKG_VARIANT)" \
	--build-dir "$(BUILD_DIR)" --out-dir "$(PKG_OUT_DIR)" \
	--repo-dir "$(PKG_REPO_DIR)" --image-dir "$(PKG_IMAGE_DIR)" \
	--keys-dir "$(PKG_KEYS_DIR)" --sign-key "$(PKG_SIGN_KEY)" \
	--key-name "$(PKG_KEY_NAME)" --world "$(PKG_WORLD)" \
	--size-mb "$(PKG_SIZE_MB_WORLD)" --alpine "$(PKG_ALPINE)"
# 链式语义（与 docs/zh/packaging/overview.md 一致，也是 CI 的调用方式）：
#   pkg-key 生成签名密钥 → pkgs 打包（需先有内核与用户态构建产物）→
#   pkg-repo 建 repo → image-world 组镜像。重构进 pkg.py 时这些边曾被丢掉，
#   导致干净树上 `make pkg-repo` 复制空目录并让 mka20repo.sh 直接失败。
# a20-auth packages Native sessiond/worker/exec, so the Native build stamp is
# part of the store build (not only the kernel/user stamps).
pkgs: $(USER_BUILD_STAMP) $(NATIVE_BUILD_STAMP) $(KERNEL_ELF) $(PKG_WINE_DEPS) $(if $(PKG_SIGN_KEY),pkg-key,)
pkgs:
	$(PYTHON) tools/pkg.py pkgs  \
	--recipes "$(PKG_RECIPES)" --arch "$(PKG_ARCH)" --variant "$(PKG_VARIANT)" \
	--build-dir "$(BUILD_DIR)" --out-dir "$(PKG_OUT_DIR)" \
	--repo-dir "$(PKG_REPO_DIR)" --image-dir "$(PKG_IMAGE_DIR)" \
	--keys-dir "$(PKG_KEYS_DIR)" --sign-key "$(PKG_SIGN_KEY)" \
	--key-name "$(PKG_KEY_NAME)" --world "$(PKG_WORLD)" \
	--size-mb "$(PKG_SIZE_MB_WORLD)" --alpine "$(PKG_ALPINE)"
pkg-repo: pkgs
	$(PYTHON) tools/pkg.py pkg-repo  \
	--recipes "$(PKG_RECIPES)" --arch "$(PKG_ARCH)" --variant "$(PKG_VARIANT)" \
	--build-dir "$(BUILD_DIR)" --out-dir "$(PKG_OUT_DIR)" \
	--repo-dir "$(PKG_REPO_DIR)" --image-dir "$(PKG_IMAGE_DIR)" \
	--keys-dir "$(PKG_KEYS_DIR)" --sign-key "$(PKG_SIGN_KEY)" \
	--key-name "$(PKG_KEY_NAME)" --world "$(PKG_WORLD)" \
	--size-mb "$(PKG_SIZE_MB_WORLD)" --alpine "$(PKG_ALPINE)"
# 生成只含媒体文件的临时 overlay，由 mkrootfs 的 --overlay 机制合入镜像。
.PHONY: pkg-media-overlay
pkg-media-overlay:
	$(PYTHON) tools/pkg.py media-overlay --media "$(GUI_MEDIA)" --media-dir "$(GUI_MEDIA_DIR)" --media-overlay "$(GUI_MEDIA_OVERLAY)" \
	--recipes "$(PKG_RECIPES)" --arch "$(PKG_ARCH)" --variant "$(PKG_VARIANT)" \
	--build-dir "$(BUILD_DIR)" --out-dir "$(PKG_OUT_DIR)" \
	--repo-dir "$(PKG_REPO_DIR)" --image-dir "$(PKG_IMAGE_DIR)" \
	--keys-dir "$(PKG_KEYS_DIR)" --sign-key "$(PKG_SIGN_KEY)" \
	--key-name "$(PKG_KEY_NAME)" --world "$(PKG_WORLD)" \
	--size-mb "$(PKG_SIZE_MB_WORLD)" --alpine "$(PKG_ALPINE)"
WORLD_DRIVER_PACKAGES = $(addprefix $(or $(DRVMOD_BUILD_DIR),$(USER_BUILD_DIR))/,$(if $(PC_WORLD_STORE),$(PC_WORLD_MODULES),$(if $(filter 1,$(RAMFS_DISTRO)),$(or $(SURFACE_RUNTIME_MODULES),$(DRIVER_SELECTION)),$(DRIVER_SELECTION))))

ifneq ($(PC_WORLD_STORE),)
pc-uefi-world-disk: $(WORLD_DRIVER_PACKAGES) $(RTW89_STATION_PACKAGE)
endif

install_pc_store = $(PYTHON) tools/drivers/package_pc_drivers.py --world "$(1)" \
	$(if $(RTW89_STATION_PACKAGE),--station "$(RTW89_STATION_PACKAGE)" --notices "$(RAMFS_USER_BUILD_DIR)/rtw89-notices") \
	$(foreach m,$(WORLD_DRIVER_PACKAGES),--module "$(m)")

WORLD_IMAGE_ARGS = --media "$(GUI_MEDIA)" --media-dir "$(GUI_MEDIA_DIR)" --media-overlay "$(GUI_MEDIA_OVERLAY)" \
	--extra-overlay "$(PKG_EXTRA_OVERLAY)" \
	--recipes "$(PKG_RECIPES)" --arch "$(PKG_ARCH)" --variant "$(PKG_VARIANT)" \
	--build-dir "$(BUILD_DIR)" --out-dir "$(PKG_OUT_DIR)" \
	--repo-dir "$(PKG_REPO_DIR)" --image-dir "$(PKG_IMAGE_DIR)" \
	--keys-dir "$(PKG_KEYS_DIR)" --sign-key "$(PKG_SIGN_KEY)" \
	--key-name "$(PKG_KEY_NAME)" --world "$(PKG_WORLD)" \
	--world-addon "$(PKG_WORLD_ADDONS)" \
	--size-mb "$(PKG_SIZE_MB_WORLD)" --alpine "$(PKG_ALPINE)" \
	--ssh-pubkey "$(SSH_PUBKEY)" \
	$(if $(or $(filter embedded,$(DRIVER_DEPLOYMENT)),$(SURFACE_RUNTIME_MODULES),$(PC_WORLD_STORE)),--embedded-drivers) \
	--drivers "$(if $(PC_WORLD_STORE),,$(WORLD_DRIVER_PACKAGES))"

WORLD_CACHE ?= $(if $(filter build/images,$(PKG_IMAGE_DIR)),1,0)
WORLD_CACHE_MAX_MIB ?= $(if $(filter 1,$(WITH_WINE)),12288,8192)
WORLD_CACHE_MAX_IMAGES ?= 2
WORLD_CACHE_ARGS = --cache-max-mib "$(WORLD_CACHE_MAX_MIB)" --cache-max-images "$(WORLD_CACHE_MAX_IMAGES)"
WORLD_BOARD_DEPS = $(if $(or $(SURFACE_RUNTIME_MODULES),$(PC_WORLD_STORE)),$(WORLD_DRIVER_PACKAGES)) $(RTW89_STATION_PACKAGE) $(PKG_WINE_DEPS)
.PHONY: world-for-boot
ifeq ($(WORLD_CACHE),1)
# The public image-world target also delivers a freshly indexed package repo.
# Boot media consumers only need that repository when the base must be built.
image-world: private WORLD_REPO_FLAG := --publish-repo
image-world world-for-boot: $(KERNEL_ELF) $(USER_BUILD_STAMP) $(NATIVE_BUILD_STAMP) $(WORLD_BOARD_DEPS)
image-world world-for-boot:
	$(PYTHON) tools/pkg.py cached-image $(WORLD_IMAGE_ARGS) $(WORLD_CACHE_ARGS) $(WORLD_REPO_FLAG) \
		$(if $(PC_WORLD_STORE),-- $(call install_pc_store,@WORLD_IMAGE@))
else
world-for-boot: image-world
image-world: pkg-repo $(if $(GUI_MEDIA),pkg-media-overlay) $(if $(or $(SURFACE_RUNTIME_MODULES),$(PC_WORLD_STORE)),$(WORLD_DRIVER_PACKAGES)) $(RTW89_STATION_PACKAGE)
	$(PYTHON) tools/pkg.py image-world $(WORLD_IMAGE_ARGS)
ifneq ($(PC_WORLD_STORE),)
	$(call install_pc_store,$(PKG_IMAGE_DIR)/$(PKG_WORLD)-$(PKG_ARCH).img)
endif
endif
# A world stays on its own GPT partition. Older VBox profiles keep userspace
# on the ESP; use the same FAT input and verification as the release target.
DEV_EFI = $(if $(filter x86_64,$(ARCH)),$(VBOX_X86_64_EFI),$(VBOX_AARCH64_EFI))
DEV_EXTERNAL_WORLD = $(filter 1,$(RAMFS_DISTRO))
DEV_FAT_ROOT = $(if $(or $(DEV_EXTERNAL_WORLD),$(filter aarch64-efi,$(BOARD)),$(if $(filter x86_64,$(ARCH)),$(filter 1,$(RAMFS_USER)),$(filter 1,$(RAMFS_BUSYBOX)))),,$(FAT32_IMG))
DEV_LOG_MB = $(if $(and $(filter aarch64-efi,$(BOARD)),$(if $(DEV_EXTERNAL_WORLD),,1)),0,$(UEFI_LOG_MB))
DEV_MEDIA_DIR ?= $(BUILD_DIR)/dev-media
DEV_WORLD_FINISH = $(if $(PC_WORLD_STORE),$(call install_pc_store,@WORLD_IMAGE@))
ifeq ($(WIFI_WCN7850):$(RAMFS_DISTRO),1:1)
DEV_WORLD_FINISH = $(call install_surface_store,@WORLD_IMAGE@,@WORLD_MANIFEST@,)
DEV_FW_DIR = $(SURFACE_WCN_FIRMWARE_ROOT)/ath12k/WCN7850/hw2.0
DEV_EXTRA_INPUTS = $(addprefix $(DEV_FW_DIR)/,amss.bin m3.bin Notice.txt) $(or $(SURFACE_WCN_BOARD_DATA),$(DEV_FW_DIR)/board-2.bin) $(SURFACE_WCN_FIRMWARE_ROOT)/LICENSES/LICENSE.QualcommAtheros_ath10k kernel/drivers/net/wireless/wcn7850/wcn7850_board.c
endif
.PHONY: dev-uefi package-uefi
# These consumers only read the published FAT image (QEMU uses a snapshot).
dev-uefi package-uefi run-world-dev: FAT32_REUSE = 1
package-uefi: private RELEASE_ARGS = --output "$(PACKAGE_UEFI_OUTPUT)" $(BOARD_MANIFEST_ARG)
ifeq ($(WIFI_WCN7850):$(RAMFS_DISTRO),1:1)
# The release rootfs attests the paired EFI in its on-disk Wi-Fi manifest.
package-uefi: private BOARD_MANIFEST_ARG = --board-manifest-output "$(BUILD_DIR)/surface-wcn7850-manifest.json"
package-uefi: private DEV_WORLD_FINISH = $(call install_surface_store,@WORLD_IMAGE@,@WORLD_MANIFEST@,$(DEV_EFI))
endif
dev-uefi package-uefi: $(DEV_EFI) $(DEV_FAT_ROOT) $(if $(DEV_FAT_ROOT),$(BUILD_DIR)/.vbox-rootfs-verified) $(if $(DEV_EXTERNAL_WORLD),$(WORLD_BOARD_DEPS) $(SURFACE_STATION_PACKAGE) $(if $(filter-out 1,$(or $(PREBUILT_WORLD),0)),$(USER_BUILD_STAMP) $(NATIVE_BUILD_STAMP)))
	$(PYTHON) tools/pkg.py dev-uefi $(WORLD_IMAGE_ARGS) $(WORLD_CACHE_ARGS) --dev-dir "$(DEV_MEDIA_DIR)" $(RELEASE_ARGS) $(if $(filter 1,$(DEV_SPLIT)),--split) --efi "$(DEV_EFI)" \
		$(if $(filter-out 1,$(WORLD_CACHE)),--no-base-cache) --log-mb "$(DEV_LOG_MB)" --log-session "$(KLOG_SESSION_NUM)" $(if $(DEV_FAT_ROOT),--fat-root "$(DEV_FAT_ROOT)") \
		$(if $(DEV_EXTERNAL_WORLD),--with-world $(if $(filter 1,$(PREBUILT_WORLD)),--prebuilt "$(WORLD_IMAGE)")) \
		$(foreach f,$(DEV_EXTRA_INPUTS),--data-input "$(f)") $(if $(and $(DEV_EXTERNAL_WORLD),$(DEV_WORLD_FINISH)),-- $(DEV_WORLD_FINISH))

WORLD_GUI_FLAGS = $(subst size=$(QEMU_MEMORY)$(comma)share=on,size=$(QEMU_MEMORY_WORLD)$(comma)share=on,$(patsubst -m $(QEMU_MEMORY),-m $(QEMU_MEMORY_WORLD),$(QEMU_GUI_FLAGS_NO_SDCARD)))
ifeq ($(PKG_WORLD):$(WORLD_CACHE):$(PC_WORLD_STORE),xfce:1:)
run-world-gui: $(KERNEL_ELF) $(FAT32_IMG) $(USER_BUILD_STAMP) $(NATIVE_BUILD_STAMP) $(PKG_WINE_DEPS) $(if $(SURFACE_RUNTIME_MODULES),$(WORLD_DRIVER_PACKAGES)) $(RTW89_STATION_PACKAGE)
	$(PYTHON) tools/pkg.py cached-run $(WORLD_IMAGE_ARGS) \
		$(WORLD_CACHE_ARGS) -- \
		$(QEMU) $(patsubst %$(comma)id=x0,%$(comma)id=x0$(comma)snapshot=on,$(WORLD_GUI_FLAGS)) \
		@WORLD_DRIVE@ \
		-device $(QEMU_BLK_SECOND),drive=xworld -kernel $(KERNEL_ELF)
else
run-world-gui: $(KERNEL_ELF) $(FAT32_IMG)
	$(MAKE) ARCH=$(ARCH) PKG_WORLD=$(PKG_WORLD) GUI_MEDIA="$(GUI_MEDIA)" \
		PKG_SIZE_MB=$(PKG_SIZE_MB_WORLD) world-for-boot
	$(QEMU) $(WORLD_GUI_FLAGS) \
		-drive file=$(abspath $(PKG_IMAGE_DIR)/$(PKG_WORLD)-$(PKG_ARCH).img),if=none,format=raw,id=xworld \
		-device $(QEMU_BLK_SECOND),drive=xworld \
		-kernel $(KERNEL_ELF)
endif

# 传统入口：以 GUI + 音频启动 XFCE 桌面实例（等价 tools/a20 run xfce-<arch>）。
# GUI_MEDIA 会在启动前注入镜像，例如：
#   make run-gui-x86_64 GUI_MEDIA=~/Videos/demo.mp4
.PHONY: run-gui run-gui-riscv64 run-gui-aarch64 run-gui-x86_64 run-gui-loongarch64
run-gui-riscv64:
	$(MAKE) ARCH=riscv64 PKG_WORLD=xfce run-world-gui
run-gui-aarch64:
	$(MAKE) ARCH=aarch64 PKG_WORLD=xfce run-world-gui
run-gui-x86_64:
	$(MAKE) ARCH=x86_64 PKG_WORLD=xfce run-world-gui
run-gui-loongarch64:
	$(MAKE) ARCH=loongarch64 PKG_WORLD=xfce run-world-gui

run-gui:
	$(MAKE) ARCH=$(ARCH) PKG_WORLD=xfce run-world-gui

# 组装并直接启动：world 镜像作为第二块盘（内核挂载为 /extra；
# 含 /usr/lib/a20/init 标记的镜像会被 init chroot 接管，即 distro 模式）。
# 根盘仍是常规开发镜像（FAT32 → /bin）。
.PHONY: run-world-dev run-world-auto
ifeq ($(WORLD_CACHE),1)
run-world-auto: run-world-dev
else
run-world-auto: $(if $(filter 1,$(DEV_WORLD_GUI)),run-world-gui,run-world)
endif
DEV_QEMU_FLAGS = $(if $(filter 1,$(DEV_WORLD_GUI)),$(WORLD_GUI_FLAGS),$(QEMU_FLAGS_NO_SDCARD))
DEV_QEMU = $(if $(filter-out 1,$(or $(DEV_WORLD_GUI),0)),$(QEMU_CONSOLE_RUNNER)) $(QEMU) $(patsubst %$(comma)id=x0,%$(comma)id=x0$(comma)snapshot=on,$(DEV_QEMU_FLAGS))
ifeq ($(WORLD_CACHE):$(PC_WORLD_STORE),1:)
run-world-dev: $(KERNEL_ELF) $(FAT32_IMG) $(USER_BUILD_STAMP) $(NATIVE_BUILD_STAMP) $(WORLD_BOARD_DEPS)
	$(PYTHON) tools/pkg.py cached-run $(WORLD_IMAGE_ARGS) $(WORLD_CACHE_ARGS) -- \
		$(DEV_QEMU) \
		@WORLD_DRIVE@ -device $(QEMU_BLK_SECOND),drive=xworld -kernel $(KERNEL_ELF)
else
run-world-dev: $(KERNEL_ELF) world-for-boot $(FAT32_IMG)
	$(DEV_QEMU) -drive file=$(abspath $(PKG_IMAGE_DIR)/$(PKG_WORLD)-$(PKG_ARCH).img),if=none,format=raw,snapshot=on,id=xworld \
		-device $(QEMU_BLK_SECOND),drive=xworld -kernel $(KERNEL_ELF)
endif
run-world: $(KERNEL_ELF) world-for-boot $(FAT32_IMG)
	$(QEMU_CONSOLE_RUNNER) $(QEMU) $(QEMU_FLAGS_NO_SDCARD) \
		-drive file=$(abspath $(PKG_IMAGE_DIR)/$(PKG_WORLD)-$(PKG_ARCH).img),if=none,format=raw,id=xworld \
		-device $(QEMU_BLK_SECOND),drive=xworld \
		-kernel $(KERNEL_ELF)

# 门禁：stock Mesa 能否 attach 到我们的 virtio-gpu（3D 传输层之外的另一半）。
#
# 与 smoke-gpu3d-* 的区别是本质的：那些门禁里说话的是 gpu3d_test 自己，它直接
# 发 DRM_IOCTL_VIRTGPU_* 并自己回读像素，所以只证明**传输层**通。决定桌面能否用上
# 3D 的客户端是 libEGL/libgbm 去加载 virtio_gpu_dri.so，那是 libdrm 设备枚举 +
# DRI device 创建，另一条路径另一组期待。
#
# 镜像刻意不带 /etc/a10-distro 标记（因此不带 packages/overlay），内核便不会
# chroot 进去 exec 桌面；它只作为 /extra 挂载，由 smoke.py 像 smoke-devtools
# 那样手动 chroot，于是串口上始终有一个读 stdin 的 shell。
#
# GPU_3D=1 是必需的：GPU_3D=0 时 QEMU 提供 2D-only 设备，Mesa 找不到 virgl，
# 测的是另一件事。
SMOKE_MESA_IMG := $(PKG_IMAGE_DIR)/mesa-probe-$(ARCH).img

# GPU_3D=1 is what asks QEMU for the virgl-capable device, and DISPLAY_MODE=gui
# is what attaches a GPU device *at all* -- under -nographic QEMU attaches none,
# so without it the guest has no virtio-gpu and every VIRTGPU ioctl answers
# -ENODEV.  Both are required, and the failure without them is silent: the probe
# still runs, still reports, and reports a device that is simply not there.
# egl-headless,gl=on rather than the gtk default: gtk needs an X display, and
# without gl=on QEMU refuses to create the device at all.  Run it under
# tools/with-virgl-display.sh on a host with two GPU drivers.
# Whether "Mesa bound virgl" is a hard failure. On by default because it now
# holds: stock Mesa reaches virgl and the renderer string says so. Set 0 to
# downgrade to reporting-only while bisecting an attach regression.
MESA_REQUIRE_VIRGL_ATTACH ?= 1
# 回归门禁：上游 Alpine 包（gcc/fastfetch）经 chroot 在 guest 内真实运行。
# 守护 trap.S freemap 的 pfn 翻译修复（历史上 gcc 级负载触发
# "corrupted kernel stack pointer" 误报 panic）。需要网络拉取上游包
#（之后走 build/cache/apk 缓存）。
SMOKE_DEVTOOLS_IMG := $(PKG_IMAGE_DIR)/devtools-smoke-$(ARCH).img
