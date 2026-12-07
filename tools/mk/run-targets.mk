# Development launch, VirtualBox image, and GDB entry points.
#
# The per-arch run/debug targets are thin compatibility wrappers around the
# declarative instances in instances/*.toml (see docs/zh/dev/instances.md).  New
# configurations should be added as instance files and launched with
# `tools/a20 run <instance>`; the generic variable-driven `run` target and
# the *_impl targets below remain the execution engine shared by
# `make run ARCH=...` and tools/a20.

.PHONY: run _run_impl _debug_impl _qemu_argv _qemu_argv_debug run-nommu-riscv64 run-nommu-loongarch64 run-nommu-aarch64 run-nommu-arm64 run-nommu-x86_64 run-nommu-arm32 run-nommu-riscv32

# run-<arch> boots the text instance; BRINGUP=1 selects the -bringup variant.
define A20_RUN
	$(if $(filter 1,$(BRINGUP)),tools/a20 run qemu-$(1)-bringup,tools/a20 run qemu-$(1))
endef
define A20_DEBUG
	$(if $(filter 1,$(BRINGUP)),tools/a20 debug qemu-$(1)-bringup,tools/a20 debug qemu-$(1))
endef

run:
	$(MAKE) ARCH=$(ARCH) BRINGUP=$(BRINGUP) _run_impl

run-riscv64:            ; $(call A20_RUN,riscv64)
run-loongarch64:        ; $(call A20_RUN,loongarch64)
run-arm64:              ; $(call A20_RUN,aarch64)
run-x86_64:             ; $(call A20_RUN,x86_64)
run-arm32:              ; $(call A20_RUN,arm32)
run-riscv32:            ; $(call A20_RUN,riscv32)

run-nommu-riscv64:      ; tools/a20 run qemu-riscv64-nommu
run-nommu-aarch64 run-nommu-arm64: ; tools/a20 run qemu-aarch64-nommu
run-nommu-arm32:        ; tools/a20 run qemu-arm32-nommu
run-nommu-riscv32:      ; tools/a20 run qemu-riscv32-nommu
run-nommu-loongarch64:
	@echo "run-nommu-loongarch64: skipped (LoongArch64 NOMMU is not supported)"
run-nommu-x86_64:
	@echo "run-nommu-x86_64: skipped (x86_64 NOMMU is not supported)"

debug-riscv64:    ; $(call A20_DEBUG,riscv64)
debug-loongarch64: ; $(call A20_DEBUG,loongarch64)
debug-arm64:      ; $(call A20_DEBUG,aarch64)
debug-x86_64:     ; $(call A20_DEBUG,x86_64)
debug-arm32:      ; $(call A20_DEBUG,arm32)
debug-riscv32:    ; $(call A20_DEBUG,riscv32)

# Thin wrappers: VirtualBox image configurations live in instances/vbox-*.toml.
vbox-iso-x86_64:        ; tools/a20 package vbox-iso-x86_64
vbox-image-aarch64:     ; tools/a20 package vbox-aarch64
vbox-text-image-aarch64: ; tools/a20 package vbox-aarch64-text

_vbox_iso_x86_64_impl: dev-build
	tools/boot/mk_grub_iso.sh $(KERNEL_ELF) $(BUILD_DIR)/a20os-x86_64.iso

# The same ISO at a path an instance can name in [target].boot_media.  The
# VirtualBox one lives under the per-build directory, whose name carries the arch,
# board and variant, so it cannot be written by a manifest that has to commit to
# one path.  This is the whole deployment route for a thin client: dd this to a
# USB stick and boot it.
PC_RESCUE_ISO ?= build/x86_64-pc/a20os-rescue.iso
pc-rescue-iso: $(if $(filter 1,$(BRINGUP) $(RAMFS_USER)),kernel-only,dev-build)
	@mkdir -p "$(dir $(PC_RESCUE_ISO))"
	tools/boot/mk_grub_iso.sh "$(KERNEL_ELF)" "$(PC_RESCUE_ISO)"
	@echo "rescue ISO ready: $(PC_RESCUE_ISO)"

# The same content as the ISO, on a real GPT disk, so a VM or a machine boots it
# as a hard disk instead of as optical media.  This is the shape the aarch64
# VirtualBox image already has, so both architectures hand an operator one disk
# to attach rather than one thing that has to be mounted first.
#
# GRUB rather than BOOTX64.EFI, because GRUB's multiboot v1 module starts from
# BIOS or UEFI alike.  The UEFI disk below is the better artifact where it can
# be used -- its ESP hands the kernel the ACPI RSDP that GRUB 2.12 drops -- but
# it is built for the qemu-virt board, so pc-rescue-disk stays the generic
# thin-client route described in docs/zh/platforms/x86_64-pc.md.
pc-rescue-disk: dev-build
	@mkdir -p build/x86_64-pc
	A20_X86_LOG_MB=$(LOG_PARTITION_MB) A20_LOG_SESSION=$(KLOG_SESSION_NUM) tools/boot/mk_grub_disk_image.sh \
		$(KERNEL_ELF) build/x86_64-pc/a20os-rescue-disk.img $(if $(filter 1,$(RAMFS_BUSYBOX)),,$(FAT32_IMG))
	@echo "rescue disk ready: build/x86_64-pc/a20os-rescue-disk.img"

# The BOOTX64.EFI disk at a path an instance can name in [target].boot_media.
# $(VBOX_X86_64_IMG) alone cannot be written from a manifest, because it lands
# under build/kernel/$(ARCH)-$(BOARD)-$(BUILD_VARIANT) and that name varies
# with the build.  Staging it here is what lets instances/vbox-x86_64.toml
# deploy the disk its own comment describes, rather than a GRUB one.
PC_UEFI_OUTPUT ?= build/x86_64-pc/a20os-uefi-disk.img
x86_64-uefi-disk: $(VBOX_X86_64_IMG)
	@mkdir -p "$(dir $(PC_UEFI_OUTPUT))"
	cp -f "$(VBOX_X86_64_IMG)" "$(PC_UEFI_OUTPUT)"
	@echo "UEFI disk ready: $(PC_UEFI_OUTPUT)"

# Reuse the apk world builder and distro init used by run-world-gui, with the
# world on an explicitly named GPT partition instead of a QEMU second disk.
#
# PREBUILT_WORLD=1 uses WORLD_IMAGE as the source instead of rebuilding it from
# the package repository.  That is how a physical-machine image is assembled
# from an already-built desktop rootfs (build/images/xfce-x86_64.img): the
# rebuild needs the apk mirror, while the artifact only needs the ext4 image.
WORLD_IMAGE ?= $(PKG_IMAGE_DIR)/$(PKG_WORLD)-$(PKG_ARCH).img
pc-uefi-world-disk: $(VBOX_X86_64_EFI)
ifneq ($(and $(filter 1,$(PREBUILT_WORLD)),$(PC_WORLD_STORE)),)
	@test -s "$(WORLD_IMAGE)" || { echo "Missing desktop world: $(WORLD_IMAGE)" >&2; exit 1; }
	@set -eu; stage=$$(mktemp -d "$(BUILD_DIR)/legion-world.XXXXXX"); \
		trap 'rm -rf "$$stage"' EXIT; \
		cp --reflink=auto --sparse=always "$(WORLD_IMAGE)" "$$stage/world.img"; \
		$(call install_pc_store,$$stage/world.img); \
		tools/boot/mk_uefi_fat_image.sh "$(VBOX_X86_64_EFI)" "$(PC_UEFI_OUTPUT)" - BOOTX64.EFI \
			"$$stage/world.img" "$(UEFI_LOG_MB)" "$(KLOG_SESSION_NUM)"
else
ifeq ($(PREBUILT_WORLD),1)
	@test -s "$(WORLD_IMAGE)" || { \
		echo "PREBUILT_WORLD=1 but $(WORLD_IMAGE) is missing or empty" >&2; \
		exit 1; }
else
	$(MAKE) PKG_WORLD=$(PKG_WORLD) PKG_SIZE_MB=$(PKG_SIZE_MB_WORLD) world-for-boot
endif
	tools/boot/mk_uefi_fat_image.sh "$(VBOX_X86_64_EFI)" "$(PC_UEFI_OUTPUT)" - BOOTX64.EFI "$(WORLD_IMAGE)" "$(UEFI_LOG_MB)" "$(KLOG_SESSION_NUM)"

endif

# A board with no block driver has no medium to write, so its artifact is the
# kernel plus the commands that hand it to the boot chain already on the board.
# The load address is read back out of the ELF by the script, so a board that
# relocates its image needs no entry here.
kernel-bundle: $(if $(filter 1,$(BRINGUP) $(RAMFS_USER)),kernel-only,dev-build)
	@mkdir -p build/$(BOARD)
	READELF="$(READELF)" tools/boot/mk_kernel_bundle.sh \
		$(KERNEL_ELF) $(KERNEL_BIN) build/$(BOARD)/handoff $(BOARD) "$(HANDOFF_INSTANCE)"
_x86_64_uefi_disk_impl: $(VBOX_X86_64_IMG)
	@echo "VirtualBox x86_64 UEFI disk ready: $(VBOX_X86_64_IMG)"
_vbox_image_aarch64_impl: $(VBOX_AARCH64_IMG)
	@echo "VirtualBox ARM64 image ready: $(VBOX_AARCH64_IMG)"
_vbox_text_image_aarch64_impl: $(VBOX_AARCH64_TEXT_IMG)
	@echo "VirtualBox ARM64 text image ready: $(VBOX_AARCH64_TEXT_IMG)"

# The QEMU command line: make owns every flag, and these targets only expand
# them.  tools/qemu.py reads the result and does the running, so the launch
# sequence (build, verify, exec) is no longer shell inside a recipe.  They must
# stay free of prerequisites, or asking for the argv would rebuild the world.
#
# Serialize the command as data, including the quotes which describe argv
# boundaries. Escape embedded apostrophes rather than requiring flag values
# to use one quote style; a double-quoted printf would also execute backticks
# or shell substitutions in otherwise literal instance arguments.
a20_qemu_quote = '$(subst ','"'"',$(1))'
_qemu_argv:
	@printf '%s\n' $(call a20_qemu_quote,$(QEMU) $(QEMU_FLAGS) -kernel $(QEMU_KERNEL))

_qemu_argv_debug:
	@printf '%s\n' $(call a20_qemu_quote,$(QEMU) $(QEMU_FLAGS) -kernel $(QEMU_KERNEL) -S -s)

_run_impl:
	$(PYTHON) tools/qemu.py run --arch $(ARCH) --bringup $(BRINGUP)

_debug_impl:
	$(PYTHON) tools/qemu.py debug --arch $(ARCH) --bringup $(BRINGUP)
