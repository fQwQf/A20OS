# ---- netd: userspace lwIP service (removed).
# The TCP/IP stack lives in the kernel (kernel/net and the selected protocol submodule);
# the user-space netd frame-ring/socket-proxy plane was abandoned.


native-rtcd-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-rtcd-arch

$(NATIVE_REGISTRY_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) user/tests/test_native_registry.c user/liba20rt/a20_registry.h $(A20_SERVICES_IDL_HDR) \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/tests/test_native_registry.c,$@)

native-registry-arch: $(NATIVE_REGISTRY_BIN) $(if $(filter 1,$(NATIVE_RUST_SVCMGR)),$(NATIVE_SVCMGR_BIN))

native-registry-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-registry-arch

# Session broker: Native listener, per-connection worker and the
# already-dropped exec shim.  They share the a20auth wire headers under user/lib.
define NATIVE_SESSION_RECIPE
@mkdir -p $(dir $(5))
$(1) -ffreestanding -nostdlib -static $(2) \
    -Iuser -Iuser/liba20rt -Iuser/lib -T$(NATIVE_LD) \
    $(3) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
    $(4) $(NATIVE_LIBS) -o $(5)
endef

SESSION_PROTO_HDR := user/lib/a20auth/session_protocol.h
AUTHD_PROTO_HDR   := user/lib/a20auth/authd_protocol.h

$(NATIVE_SESSIOND_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/svc/sessiond.c $(SESSION_PROTO_HDR) \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SESSION_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/sessiond.c,$@)

$(NATIVE_SESSION_WORKER_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/svc/session_worker.c $(SESSION_PROTO_HDR) $(AUTHD_PROTO_HDR) \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SESSION_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/session_worker.c,$@)

$(NATIVE_SESSION_EXEC_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/svc/session_exec.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SESSION_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/session_exec.c,$@)

native-session-arch: $(NATIVE_SESSIOND_BIN) $(NATIVE_SESSION_WORKER_BIN) $(NATIVE_SESSION_EXEC_BIN)
native-session-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-session-arch

$(NATIVE_ISOLATION_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) user/tests/test_native_isolation.c $(A20_SERVICES_IDL_HDR) \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/tests/test_native_isolation.c,$@)

native-isolation-arch: $(NATIVE_ISOLATION_BIN)

native-isolation-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-isolation-arch

NATIVE_UBD_RUST_OBJ := $(USER_BUILD_DIR)/rust/virtio_blk_core.o
ifeq ($(VIRTIO_BLK_CORE_IMPL),rust)
ifneq ($(ARCH),riscv64)
$(error VIRTIO_BLK_CORE_IMPL=rust user placement currently requires ARCH=riscv64)
endif
$(NATIVE_UBD_RUST_OBJ): kernel/drivers/block/virtio_blk_core.rs
	@mkdir -p $(dir $@)
	$(RUSTC) --edition=2021 --crate-type lib --emit=obj --target riscv64gc-unknown-none-elf \
		-C panic=abort -C opt-level=3 -C codegen-units=1 \
		-C relocation-model=static -C code-model=medium $< -o $@
NATIVE_UBD_CORE_DEFS := -DCONFIG_VIRTIO_BLK_CORE_RUST
NATIVE_UBD_CORE_OBJ := $(NATIVE_UBD_RUST_OBJ)
endif

$(NATIVE_UBDD_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) user/svc/ubd.c $(A20_SERVICES_IDL_HDR) \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h kernel/include/drivers/driver_descriptor.h \
		kernel/include/drivers/block/virtio_blk_core.h $(NATIVE_UBD_CORE_OBJ)
	$(NATIVE_CC) -ffreestanding -nostdlib -static $(NATIVE_CFLAGS) $(NATIVE_UBD_CORE_DEFS) \
		-Iuser -Iuser/liba20rt -Ikernel/include -T$(NATIVE_LD) $(NATIVE_CRT0) \
		$(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) user/svc/ubd.c \
		$(NATIVE_UBD_CORE_OBJ) $(NATIVE_LIBS) -o $@

# ufsd：用户态 FAT32 文件系统服务；fat32lite 与内核 NOMMU 构建同源编译。
# ufsd：用户态文件系统宿主。fat32lite 同源编译；ext4/isofs/ntfs 内核
# diskfs 源码经 fscompat 兼容环境（-Iuser/svc/fscompat 优先解析）原样编译。
UFSD_CORE_SRCS := user/svc/ufsd.c user/svc/fscompat/compat.c \
	user/svc/fscompat/bcache_user.c user/svc/ufs_fat_backend.c \
	user/svc/ufs_vnfs_backend.c kernel/fs/diskfs/fat32/fat32lite.c
UFSD_VNFS_SRCS := kernel/fs/diskfs/ext4/ext4.c kernel/fs/diskfs/ext4/ext4_file.c \
	kernel/fs/diskfs/ext4/ext4_journal.c kernel/fs/diskfs/ext4/ext4_csum.c \
	kernel/fs/diskfs/ext4/ext4_namei.c kernel/fs/diskfs/ext4/ext4_xattr.c \
	kernel/fs/diskfs/ext4/ext4_sync.c kernel/fs/diskfs/iso9660/isofs.c kernel/fs/diskfs/btrfs/btrfs.c \
	kernel/fs/diskfs/ntfs/ntfs.c kernel/fs/diskfs/ntfs/ntfs_file.c \
	kernel/fs/diskfs/ntfs/ntfs_index.c kernel/fs/diskfs/ntfs/ntfs_namei.c

# The C service links a self-contained Rust archive for the target user ABI.
# The Rust service includes the same source in its existing crate.
UFSD_CODEC_LIB := $(USER_BUILD_DIR)/btrfs-codecs/libbtrfs-codecs.a
$(UFSD_CODEC_LIB): $(BTRFS_CODEC_DEPS)
	$(MAKE) -f kernel/fs/diskfs/btrfs/codecs/Makefile OUT=$(dir $@) CC="$(NATIVE_CC)" CFLAGS="$(NATIVE_CFLAGS)" all
UFSD_BTRFS_LIB := $(USER_BUILD_DIR)/rust/libbtrfs-user.a
UFSD_BTRFS_TARGET = $(if $(filter riscv64,$(ARCH)),riscv64gc-unknown-none-elf,$(RUST_KERNEL_RUNTIME_TARGET))
$(UFSD_BTRFS_LIB): kernel/fs/diskfs/btrfs/btrfs_engine.rs $(wildcard kernel/fs/diskfs/btrfs/*.rs) kernel/rust/runtime.rs $(RUST_TARGET_CORE_READY)
	@mkdir -p $(dir $@)
	$(RUST_TARGET_BOOTSTRAP) $(RUSTC) --edition=2021 --crate-type staticlib --cfg btrfs_c_service \
		--target $(UFSD_BTRFS_TARGET) $(RUST_TARGET_OBJECT_FLAGS) -C panic=abort \
		-C opt-level=2 -C codegen-units=1 -C relocation-model=static \
		-C code-model=$(if $(filter riscv32 riscv64 loongarch64,$(ARCH)),medium,small) $< -o $@

define NATIVE_UFSD_RECIPE
@mkdir -p $(dir $(5))
$(1) -ffreestanding -nostdlib -static \
    $(2) \
    -Iuser -Iuser/liba20rt -Iuser/svc/fscompat -Ikernel/include \
    -T$(NATIVE_LD) \
    $(3) \
    $(NATIVE_SDK_SRC) \
    $(NATIVE_COMPILER_RT_SRC) \
    $(NATIVE_ARCH_SRC) \
    $(UFSD_CORE_SRCS) $(UFSD_VNFS_SRCS) $(UFSD_BTRFS_LIB) $(UFSD_CODEC_LIB) \
    $(NATIVE_LIBS) \
    -o $(5)
endef

$(NATIVE_UFSD_BIN): $(UFSD_CODEC_LIB) $(UFSD_BTRFS_LIB) kernel/fs/diskfs/btrfs/engine.h kernel/include/fs/btrfs.h $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) $(UFSD_CORE_SRCS) $(UFSD_VNFS_SRCS) \
		kernel/include/fs/fat32lite.h kernel/include/fs/ufs_proto.h kernel/fs/diskfs/ext4/ext4_inode_free_txn.h \
		user/svc/ufs_backends.h user/svc/ufs_close_token.h user/svc/ufs_fat_backend.c user/svc/ufs_vnfs_backend.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_UFSD_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/ufsd.c,$@)

native-ufsd-arch: $(NATIVE_UFSD_BIN)

native-ufsd-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-ufsd-arch

$(NATIVE_UINPUTD_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) user/svc/uinputd.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h \
		kernel/include/drivers/driver_descriptor.h kernel/include/drivers/dual/drv_env.h kernel/include/drivers/dual/virtio_mmio.h kernel/include/drivers/dual/virtio_input.h kernel/include/drivers/dual/virtq.h
	$(call NATIVE_RTCD_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/uinputd.c,$@)

native-uinputd-arch: $(NATIVE_UINPUTD_BIN)

native-uinputd-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-uinputd-arch

$(NATIVE_UEDUD_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) user/svc/uedud.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h \
		kernel/include/drivers/driver_descriptor.h kernel/include/drivers/dual/drv_env.h
	$(call NATIVE_RTCD_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/uedud.c,$@)

native-uedud-arch: $(NATIVE_UEDUD_BIN)

native-uedud-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-uedud-arch

define NATIVE_PERSONALITY_RECIPE
@mkdir -p $(dir $(4))
$(1) -ffreestanding -nostdlib -static \
    $(2) -Iuser -Iuser/liba20rt -T$(NATIVE_LD) \
    $(3) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
    user/tests/test_native_personality.c $(NATIVE_LIBS) -o $(4)
endef

$(NATIVE_PERSONALITY_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_personality.c user/liba20rt/a20_personality.h
	$(call NATIVE_PERSONALITY_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),$@)

native-personality-arch: $(NATIVE_PERSONALITY_BIN)

native-personality-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-personality-arch

define NATIVE_LINUX_RECIPE
@mkdir -p $(dir $(4))
$(1) -ffreestanding -nostdlib -static \
    $(2) -Iuser -Iuser/liba20rt -T$(NATIVE_LD) \
    $(3) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
    user/tests/test_native_linux.c $(NATIVE_LIBS) -o $(4)
endef

$(NATIVE_LINUX_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_linux.c user/liba20rt/a20_linux.h user/liba20rt/a20_personality.h
	$(call NATIVE_LINUX_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),$@)

native-linux-arch: $(NATIVE_LINUX_BIN)

native-linux-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-linux-arch

# Native twin of /bin/abi_behavior: the same normalized operation set through
# raw Native primitives, printed as identical ABI_BEHAVIOR lines.
define NATIVE_ABI_BEHAVIOR_RECIPE
@mkdir -p $(dir $(4))
$(1) -ffreestanding -nostdlib -static \
    $(2) -Iuser -Iuser/liba20rt -T$(NATIVE_LD) \
    $(3) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
    user/tests/test_native_abi_behavior.c $(NATIVE_LIBS) -o $(4)
endef

$(NATIVE_ABI_BEHAVIOR_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_abi_behavior.c user/liba20rt/a20_personality.h
	$(call NATIVE_ABI_BEHAVIOR_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),$@)

native-abi-behavior-arch: $(NATIVE_ABI_BEHAVIOR_BIN)

native-abi-behavior-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-abi-behavior-arch

$(NATIVE_MLS_CEILING_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_mls_ceiling.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/tests/test_native_mls_ceiling.c,$@)

native-mls-ceiling-arch: $(NATIVE_MLS_CEILING_BIN)

native-mls-ceiling-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-mls-ceiling-arch

$(NATIVE_LANDLOCK_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_landlock_vnode.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/tests/test_native_landlock_vnode.c,$@)

native-landlock-vnode-arch: $(NATIVE_LANDLOCK_BIN)

native-landlock-vnode-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-landlock-vnode-arch

$(NATIVE_AUDITD_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/svc/auditd.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/svc/auditd.c,$@)

native-auditd-arch: $(NATIVE_AUDITD_BIN)

native-auditd-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-auditd-arch

$(NATIVE_AUDIT_TEST_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_audit.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/tests/test_native_audit.c,$@)

native-audit-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-audit-test-arch

native-audit-test-arch: $(NATIVE_AUDIT_TEST_BIN)

$(NATIVE_NSPROXY_BIN): $(NATIVE_CRT0) $(NATIVE_SDK_SRC) $(NATIVE_COMPILER_RT_SRC) $(NATIVE_ARCH_SRC) \
		user/tests/test_native_nsproxy.c \
		user/liba20rt/a20-generic.ld user/liba20rt/crt0_a20.h user/liba20rt/a20_syscall.h
	$(call NATIVE_SVC_RECIPE,$(NATIVE_CC),$(NATIVE_CFLAGS),$(NATIVE_CRT0),user/tests/test_native_nsproxy.c,$@)

native-nsproxy-arch: $(NATIVE_NSPROXY_BIN)

native-nsproxy-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-nsproxy-arch

native-ubd-arch: $(NATIVE_UBDD_BIN)

native-ubd-rv:
	$(MAKE) ARCH=riscv64 NOMMU=$(NOMMU) native-ubd-arch

UBD_SCRATCH_IMG := $(BUILD_DIR)/ubd-scratch.img
UBD_SCRATCH_BIG := $(BUILD_DIR)/ubd-big.bin

$(UBD_SCRATCH_BIG): FORCE
	@$(PYTHON) tools/img.py scratch --scratch-kind zeros \
		--scratch-out "$@" --scratch-mb 4 \
		--mkfs-fat "$(MKFS_FAT)"
$(UBD_SCRATCH_IMG): $(UBD_SCRATCH_BIG)
	@$(PYTHON) tools/img.py scratch --scratch-kind fat-marker \
		--scratch-out "$@" --scratch-mb 64 \
		--mkfs-fat "$(MKFS_FAT)" --payload "$(UBD_SCRATCH_BIG)"
UFS_SCRATCH_IMG := $(BUILD_DIR)/ufs-scratch.img

$(UFS_SCRATCH_IMG): FORCE
	@$(PYTHON) tools/img.py scratch --scratch-kind fat-hello \
		--scratch-out "$@" --scratch-mb 32 \
		--mkfs-fat "$(MKFS_FAT)"
UFS_EXT4_IMG := $(BUILD_DIR)/ufs-ext4.img
UFS_ISO_IMG  := $(BUILD_DIR)/ufs-iso.img
UFS_NTFS_IMG := $(BUILD_DIR)/ufs-ntfs.img

.PHONY: native-ubd-image native-ufs-image native-ufs-images
native-ubd-image: $(UBD_SCRATCH_IMG)
native-ufs-image: $(UFS_SCRATCH_IMG)
native-ufs-images: $(UFS_SCRATCH_IMG) $(UFS_EXT4_IMG) $(UFS_ISO_IMG) $(UFS_NTFS_IMG)

$(UFS_EXT4_IMG): FORCE
	@$(PYTHON) tools/img.py scratch --scratch-kind ext4 \
		--scratch-out "$@" --scratch-mb 32 \
		--mkfs-fat "$(MKFS_FAT)"
$(UFS_ISO_IMG): tools/fs/mkisofs_test.c
	$(HOST_CC) $(HOST_CFLAGS) $< -o $(BUILD_DIR)/a20-mkisofs-gen
	$(BUILD_DIR)/a20-mkisofs-gen $@

$(UFS_NTFS_IMG): FORCE
	@$(PYTHON) tools/img.py scratch --scratch-kind ntfs \
		--scratch-out "$@" --scratch-mb 32 \
		--mkfs-fat "$(MKFS_FAT)"
# smoke-native-fs-all：ufsd 全部四种文件系统后端的端到端门禁。
# 盘位（避开 bus.3/bus.5 的用户驱动预留）：bus.2=fat(1) bus.4=ext4(2)
# bus.6=iso9660(3) bus.7=ntfs(4)；主存储在 bus.0。
# smoke-native-ufs：文件系统实现运行在用户态服务（ufsd）的端到端门禁。
# 第二块盘挂在空闲槽位 bus.2（bus.3/bus.5 已预留给 ubd/uinputd），
# DEV_CLASS_BLOCK 序号 1 由 ufsd 经 fs_block_io 访问；FAT32 解析全部发生
# 在 ufsd 进程内，内核仅保留 VFS 代理。
# ABI-01/ABI-03: identical normalized fixture on the Linux and Native
# personalities, checked against one independent expectation.
# ABI-02: the full malformed-ACK matrix on the reserved AArch64 ABI.
# One Native application contract across server ISAs, real kernel boots.
