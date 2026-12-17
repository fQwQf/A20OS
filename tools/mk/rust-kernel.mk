# Declarative, dependency-free Rust object integration for the A20OS kernel.
# Keep the per-architecture ABI table explicit: target triples, code models,
# and SIMD/redzone flags are part of the C/Rust ABI contract and must match
# each architecture's C compiler flags in Makefile.
ifeq ($(origin RUSTC),undefined)
RUSTC := rustc
endif
ifeq ($(origin CARGO),undefined)
CARGO := cargo
endif
RUSTC_VERSION_VERBOSE := $(shell $(RUSTC) --version --verbose 2>/dev/null)

RUST_OPT_FLAG := $(firstword $(filter -O0 -O1 -O2 -O3 -Os,$(if $(filter mcu,$(PROFILE)),$(TRIM_PROFILE_MCU_OPT),$(OPT))))
RUST_OPT_LEVEL := $(if $(filter -Os,$(RUST_OPT_FLAG)),s,$(patsubst -O%,%,$(RUST_OPT_FLAG)))
RUST_DEBUG_INFO := $(if $(findstring -g,$(OPT)),2,0)

# Custom core builds for targets whose default sysroot ABI differs from A20OS's
# kernel C ABI: RV32 (ILP32D vs rustc's ILP32F) and AArch64 (soft-float to keep
# NEON out of kernel Rust code). Both stay opt-in with active Rust modules.
RUST_RV32_TARGET_NAME := $(if $(filter mcu,$(PROFILE)),riscv32imc-a20,riscv32imafdc-a20)
RUST_RV32_TARGET := $(abspath tools/rust/targets/$(RUST_RV32_TARGET_NAME).json)
RUST_RV32_SYSROOT := $(BUILD_DIR)/rust/rv32-sysroot
RUST_RV32_CARGO_TARGET_DIR := $(BUILD_DIR)/rust/rv32-core-cargo
RUST_RV32_CORE_LIBDIR := $(RUST_RV32_SYSROOT)/lib/rustlib/$(RUST_RV32_TARGET_NAME)/lib
RUST_RV32_CORE_FLAGS := $(BUILD_DIR)/rust/.rv32-core-flags
RUST_RV32_CORE_READY := $(BUILD_DIR)/rust/.rv32-core-ready
RUST_RV32_BOOTSTRAP := $(if $(filter riscv32,$(ARCH)),RUSTC_BOOTSTRAP=1,)
RUST_RV32_OBJECT_FLAGS := $(if $(filter riscv32,$(ARCH)),-Z unstable-options --sysroot $(RUST_RV32_SYSROOT),)

RUST_AARCH64_TARGET := aarch64-unknown-none-softfloat
RUST_AARCH64_CORE_CACHE_ROOT ?= $(HOME)/.cache/a20os/rust-target-core

# Source-bound Rust modules are mandatory where their C adapters are compiled.
RUST_VFS_LIFECYCLE_ACTIVE := $(if $(filter $(KERNEL_DIR)/fs/vfs.c,$(KERNEL_SRC)),rust,$(if $(and $(filter $(KERNEL_DIR)/fs/file.c,$(KERNEL_SRC)),$(filter 1,$(NATIVE_FLAT_FILES))),rust,))
RUST_UXFS_VNODE_IDENTITY_ACTIVE := $(if $(filter $(KERNEL_DIR)/fs/uxfs/uxfs.c,$(KERNEL_SRC)),rust,)
RUST_UXFS_RPC_STATE_ACTIVE := $(if $(filter $(KERNEL_DIR)/fs/uxfs/uxfs.c,$(KERNEL_SRC)),rust,)
RUST_UXFS_OPS_STATE_ACTIVE := $(if $(filter $(KERNEL_DIR)/fs/uxfs/uxfs.c,$(KERNEL_SRC)),rust,)
RUST_UXFS_LIFETIME_STATE_ACTIVE := $(if $(filter $(KERNEL_DIR)/fs/uxfs/uxfs.c,$(KERNEL_SRC)),rust,)

RUST_ALL_ACTIVE_SELECTORS := $(filter rust,\
	$(NETFILTER_REWRITE_IMPL) $(TASK_OBJECTS_IMPL) $(CHANNEL_SEND_IMPL) $(CHANNEL_RECV_TXN_IMPL) \
	$(DONTUNMAP_TXN_IMPL) $(HANDLE_SLOT_TRANSITIONS_IMPL) $(USER_COPY_IMPL) $(PROCESS_VM_IMPL) \
	$(PARK_WAIT_IMPL) $(WAIT_TIMER_IMPL) $(WAIT_QUEUE_IMPL) $(RW_MUTEX_IMPL) $(MUTEX_STATE_IMPL) \
	$(COMPLETION_IMPL) $(PID_IMPL) $(VMA_IMPL) $(VMO_PAGE_IMPL) $(VMO_LIFECYCLE_IMPL) \
	$(VMO_PAGER_IMPL) $(DRIVER_REGISTRY_IMPL) $(VIRTIO_BLK_CORE_IMPL) $(ENVELOPE_POLICY_IMPL) \
	$(FDTABLE_STATE_IMPL) $(EVENTPOLL_STATE_IMPL) $(EVENT_DESCRIPTOR_STATE_IMPL) $(SYSV_SEM_IMPL) \
	$(LINUX_SCM_RIGHTS_IMPL) $(LINUX_MMSG_TXN_IMPL) $(NET_SOCKET_QUEUE_IMPL) $(EXT4_EXTENT_TXN_IMPL) \
	$(KEYRING_IMPL) $(POSIX_MQ_IMPL) $(SYSV_MSG_IMPL) $(SYSV_SHM_IMPL) $(USERFAULTFD_STATE_IMPL) \
	$(FUTEX_WAIT_IMPL) $(TASK_LIFECYCLE_IMPL) $(TASK_EXIT_IMPL) $(WAIT4_IMPL) $(TASK_PLACEMENT_IMPL) \
	$(EEVDF_MATH_IMPL) $(RT_SCHED_IMPL) $(TASK_CONSTRUCTION_IMPL) $(MM_SHUTDOWN_WRITE_IMPL) \
	$(RUST_VFS_LIFECYCLE_ACTIVE) $(RUST_FS_STATE_ACTIVE) $(RUST_SIGNAL_CORE_ACTIVE) \
	$(RUST_UXFS_VNODE_IDENTITY_ACTIVE) $(RUST_UXFS_RPC_STATE_ACTIVE) $(RUST_UXFS_OPS_STATE_ACTIVE) \
	$(RUST_UXFS_LIFETIME_STATE_ACTIVE))

ifeq ($(strip $(RUST_OPT_FLAG)),)
ifneq ($(strip $(RUST_ALL_ACTIVE_SELECTORS)),)
$(error Rust kernel slices require OPT to include one of -O0/-O1/-O2/-O3/-Os)
endif
endif

# Key the AArch64 soft-float core cache by rustc's verbose commit/LLVM identity
# plus the 3 local manifest files instead of hashing the entire rust-src tree on
# every Make parse (rustc's commit hash uniquely identifies its bundled rust-src).
ifeq ($(ARCH),aarch64)
ifneq ($(strip $(RUST_ALL_ACTIVE_SELECTORS)),)
RUST_AARCH64_CORE_ID := $(shell printf '%s\n' '$(RUSTC)|$(RUSTC_VERSION_VERBOSE)|$(RUST_AARCH64_TARGET)|panic=abort,opt=$(RUST_OPT_LEVEL),debuginfo=$(RUST_DEBUG_INFO),codegen-units=1,features=softfloat,build-std=core' | cat - tools/rust/core/Cargo.toml tools/rust/core/Cargo.lock tools/rust/core/src/lib.rs | sha256sum | cut -c1-32)
endif
endif
RUST_AARCH64_CORE_CACHE := $(RUST_AARCH64_CORE_CACHE_ROOT)/aarch64-softfloat-$(RUST_AARCH64_CORE_ID)
RUST_AARCH64_SYSROOT := $(RUST_AARCH64_CORE_CACHE)/sysroot
RUST_AARCH64_CARGO_TARGET_DIR := $(RUST_AARCH64_CORE_CACHE)/cargo
RUST_AARCH64_CORE_LIBDIR := $(RUST_AARCH64_SYSROOT)/lib/rustlib/$(RUST_AARCH64_TARGET)/lib
RUST_AARCH64_CORE_FLAGS := $(RUST_AARCH64_CORE_CACHE)/core-flags.txt
RUST_AARCH64_CORE_READY := $(RUST_AARCH64_CORE_CACHE)/core-ready

RUST_TARGET_BOOTSTRAP := $(if $(filter riscv32 aarch64,$(ARCH)),RUSTC_BOOTSTRAP=1,)
# Match C's -mcmodel=large on x86_64 (VIRT_BASE 0xFFFF800000200000 is outside
# the top 2 GiB window assumed by LLVM's default "kernel" code model).
RUST_TARGET_CODE_MODEL_FLAGS := $(if $(filter x86_64,$(ARCH)),-C code-model=large,)
RUST_TARGET_OBJECT_FLAGS := $(if $(filter riscv32,$(ARCH)),-Z unstable-options --sysroot $(RUST_RV32_SYSROOT),$(if $(filter aarch64,$(ARCH)),-Z unstable-options --sysroot $(RUST_AARCH64_SYSROOT),))$(RUST_TARGET_CODE_MODEL_FLAGS)
RUST_TARGET_CORE_READY := $(if $(filter riscv32,$(ARCH)),$(RUST_RV32_CORE_READY),$(if $(filter aarch64,$(ARCH)),$(RUST_AARCH64_CORE_READY),))
RUST_RV32_TARGET_HASH := $(if $(filter riscv32,$(ARCH)),$(shell sha256sum $(RUST_RV32_TARGET) 2>/dev/null | cut -c1-16),)
RUST_TARGET_BUILD_ID := arch=$(ARCH),target-flags=$(RUST_TARGET_OBJECT_FLAGS),core=$(if $(filter aarch64,$(ARCH)),$(RUST_AARCH64_CORE_ID),$(if $(filter riscv32,$(ARCH)),$(RUST_RV32_TARGET)-$(RUST_RV32_TARGET_HASH)-release-core,builtin-sysroot)),opt=$(RUST_OPT_LEVEL),debuginfo=$(RUST_DEBUG_INFO),bootstrap=$(RUST_TARGET_BOOTSTRAP)

# ---- Universal per-architecture Rust ABI table ----
RUST_ARCHES_ALL := x86_64 aarch64 loongarch64 riscv64 riscv32 arm32 armv7m
RUST_ARCHES_HOSTED := x86_64 aarch64 loongarch64 riscv64 riscv32 arm32
RUST_ARCHES_NO_RV32 := x86_64 aarch64 loongarch64 riscv64 arm32 armv7m
RUST_ARCHES_NO_RV32_MCU := x86_64 aarch64 loongarch64 riscv64 arm32
RUST_ARCHES_VIRTIO_BLK := x86_64 aarch64 riscv64 riscv32

RUST_ARCH_TARGET_x86_64 := x86_64-unknown-none
RUST_ARCH_TARGET_aarch64 := $(RUST_AARCH64_TARGET)
RUST_ARCH_TARGET_loongarch64 := loongarch64-unknown-none
RUST_ARCH_TARGET_riscv64 := riscv64imac-unknown-none-elf
RUST_ARCH_TARGET_riscv32 := $(RUST_RV32_TARGET)
RUST_ARCH_TARGET_arm32 := armv7a-none-eabihf
RUST_ARCH_TARGET_armv7m := thumbv7m-none-eabi
RUST_KERNEL_TARGET := $(RUST_ARCH_TARGET_$(ARCH))

RUST_ARCH_CODE_MODEL_x86_64 := large
RUST_ARCH_CODE_MODEL_aarch64 := large
RUST_ARCH_CODE_MODEL_loongarch64 := medium
RUST_ARCH_CODE_MODEL_riscv64 := medium
RUST_ARCH_CODE_MODEL_riscv32 := medium
RUST_ARCH_CODE_MODEL_arm32 := small
RUST_ARCH_CODE_MODEL_armv7m := small
RUST_KERNEL_CODE_MODEL := $(RUST_ARCH_CODE_MODEL_$(ARCH))

RUST_ARCH_EXTRA_x86_64 := -C no-redzone=yes
RUST_KERNEL_EXTRA := $(RUST_ARCH_EXTRA_$(ARCH))

RUST_ARCH_FEATURES_arm32 := -neon
RUST_ARCH_FEATURES_armv7m := -neon
RUST_KERNEL_FEATURES := $(RUST_ARCH_FEATURES_$(ARCH))

RUST_KERNEL_COMMON_FLAGS := --edition=2021 -C panic=abort -C opt-level=$(RUST_OPT_LEVEL) \
	-C debuginfo=$(RUST_DEBUG_INFO) -C codegen-units=1 -C relocation-model=static \
	$(if $(RUST_KERNEL_CODE_MODEL),-C code-model=$(RUST_KERNEL_CODE_MODEL)) \
	$(RUST_KERNEL_EXTRA) \
	$(if $(RUST_KERNEL_FEATURES),-C target-feature=$(RUST_KERNEL_FEATURES))

# Zero-fork flag stamp macro: compares the existing stamp in-process via Make's
# $(file < ...) and attaches FORCE only when missing or stale (zero shells on
# no-op builds, zero filesystem writes on `make -n` or `make clean`).
define RUST_DEFINE_STAMP
_RUST_SIG_$(1) := $$(strip $(3))
ifneq ($$(strip $$(file < $(2))),$$(_RUST_SIG_$(1)))
$(2): FORCE
endif
$(2):
	@mkdir -p $$(dir $$@)
	@printf '%s\n' '$$(_RUST_SIG_$(1))' > $$@
endef

# Custom core build rules (only invoked on aarch64 / riscv32).
$(eval $(call RUST_DEFINE_STAMP,AARCH64_CORE,$(RUST_AARCH64_CORE_FLAGS),identity=$(RUST_AARCH64_CORE_ID) $(RUSTC) $(RUSTC_VERSION_VERBOSE) target=$(RUST_AARCH64_TARGET) panic=abort opt=$(RUST_OPT_LEVEL) debuginfo=$(RUST_DEBUG_INFO) codegen-units=1 features=softfloat build-std=core))
$(RUST_AARCH64_CORE_READY): tools/rust/core/Cargo.toml tools/rust/core/Cargo.lock tools/rust/core/src/lib.rs $(RUST_AARCH64_CORE_FLAGS)
	@mkdir -p $(RUST_AARCH64_CORE_CACHE_ROOT) $(RUST_AARCH64_CORE_CACHE)
	@flock $(RUST_AARCH64_CORE_CACHE_ROOT)/.build.lock sh -ec '\
	 if test ! -f "$(RUST_AARCH64_CORE_READY)"; then \
	  mkdir -p "$(RUST_AARCH64_CORE_LIBDIR)" "$(RUST_AARCH64_CARGO_TARGET_DIR)"; \
	  RUSTC="$(RUSTC)" RUSTC_BOOTSTRAP=1 CARGO_TARGET_DIR="$(RUST_AARCH64_CARGO_TARGET_DIR)" CARGO_PROFILE_RELEASE_OPT_LEVEL="$(RUST_OPT_LEVEL)" CARGO_PROFILE_RELEASE_DEBUG="$(RUST_DEBUG_INFO)" CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1 CARGO_PROFILE_RELEASE_PANIC=abort "$(CARGO)" build -v --manifest-path tools/rust/core/Cargo.toml --target "$(RUST_AARCH64_TARGET)" -Z build-std=core --release > "$(RUST_AARCH64_CORE_CACHE)/cargo-build.verbose.log" 2>&1; \
	  set -- "$(RUST_AARCH64_CARGO_TARGET_DIR)/$(RUST_AARCH64_TARGET)/release/deps"/libcore-*.rlib; test "$$#" -eq 1; cp "$$1" "$(RUST_AARCH64_CORE_LIBDIR)/libcore.rlib"; \
	  set -- "$(RUST_AARCH64_CARGO_TARGET_DIR)/$(RUST_AARCH64_TARGET)/release/deps"/libcompiler_builtins-*.rlib; test "$$#" -eq 1; cp "$$1" "$(RUST_AARCH64_CORE_LIBDIR)/libcompiler_builtins.rlib"; \
	  cp "$(RUST_AARCH64_CORE_FLAGS)" "$(RUST_AARCH64_CORE_CACHE)/core-build-config.txt"; touch "$(RUST_AARCH64_CORE_READY)"; \
	 fi'

$(eval $(call RUST_DEFINE_STAMP,RV32_CORE,$(RUST_RV32_CORE_FLAGS),$(RUSTC) $(RUSTC_VERSION_VERBOSE) $(RUST_RV32_TARGET) $(RUST_RV32_TARGET_HASH) opt=$(RUST_OPT_LEVEL) debuginfo=$(RUST_DEBUG_INFO)))
$(RUST_RV32_CORE_READY): $(RUST_RV32_TARGET) tools/rust/core/Cargo.toml tools/rust/core/Cargo.lock tools/rust/core/src/lib.rs $(RUST_RV32_CORE_FLAGS)
	@mkdir -p $(RUST_RV32_CORE_LIBDIR) $(RUST_RV32_CARGO_TARGET_DIR)
	RUSTC=$(RUSTC) RUSTC_BOOTSTRAP=1 CARGO_TARGET_DIR=$(RUST_RV32_CARGO_TARGET_DIR) $(CARGO) clean \
		--manifest-path tools/rust/core/Cargo.toml \
		--target $(RUST_RV32_TARGET) -Z json-target-spec --release
	RUSTC=$(RUSTC) RUSTC_BOOTSTRAP=1 CARGO_TARGET_DIR=$(RUST_RV32_CARGO_TARGET_DIR) $(CARGO) build \
		--manifest-path tools/rust/core/Cargo.toml \
		--target $(RUST_RV32_TARGET) -Z json-target-spec -Z build-std=core --release
	cp $(RUST_RV32_CARGO_TARGET_DIR)/$(RUST_RV32_TARGET_NAME)/release/deps/libcore-*.rlib $(RUST_RV32_CORE_LIBDIR)/libcore.rlib
	cp $(RUST_RV32_CARGO_TARGET_DIR)/$(RUST_RV32_TARGET_NAME)/release/deps/libcompiler_builtins-*.rlib $(RUST_RV32_CORE_LIBDIR)/libcompiler_builtins.rlib
	@touch $@

# Shared flags stamp for all standard kernel Rust objects.
RUST_WAIT_TIMER_CAPACITY = $(or $(patsubst -DCONFIG_WAIT_TIMER_HEAP_MAX=%,%,$(lastword $(filter -DCONFIG_WAIT_TIMER_HEAP_MAX=%,$(CFLAGS)))),$(if $(filter -DCONFIG_MCU,$(CFLAGS)),64,8192))
RUST_KERNEL_FLAGS_STAMP := $(BUILD_DIR)/rust/.kernel-rust-flags
$(eval $(call RUST_DEFINE_STAMP,KERNEL_RUST,$(RUST_KERNEL_FLAGS_STAMP),$(RUSTC) $(RUSTC_VERSION_VERBOSE) --target $(RUST_KERNEL_TARGET) $(RUST_KERNEL_COMMON_FLAGS) wtcap=$(RUST_WAIT_TIMER_CAPACITY) $(RUST_TARGET_BUILD_ID)))

# Declarative kernel Rust object registration:
#   $(call RUST_KERNEL_OBJ,PREFIX,SRC,OBJ_NAME[,EXTRA_DEPS[,ARCHES[,STAMP_VAR[,EXTRA_CFG[,EXTRA_ENV]]]]])
define RUST_KERNEL_OBJ
$(1)_SRC := $(2)
$(1)_OBJECT := $(BUILD_DIR)/rust/$(3)
$(1)_TARGET := $$(if $$(filter $$(ARCH),$(if $(strip $(5)),$(5),$$(RUST_ARCHES_ALL))),$$(RUST_KERNEL_TARGET),)
$$($(1)_OBJECT): $(2) $(4) $(if $(strip $(6)),$(6),$$(RUST_KERNEL_FLAGS_STAMP)) $$(RUST_TARGET_CORE_READY) | tools/mk/rust-kernel.mk
	@test -n "$$($(1)_TARGET)" || { echo "$(1) has no kernel Rust target for ARCH=$$(ARCH)" >&2; exit 1; }
	@mkdir -p $$(dir $$@)
	$(8) $$(RUST_TARGET_BOOTSTRAP) $$(RUSTC) --crate-type lib --emit=obj --target $$($(1)_TARGET) $$(RUST_TARGET_OBJECT_FLAGS) $$(RUST_KERNEL_COMMON_FLAGS) $(7) $$< -o $$@
endef

# ---- Kernel Rust runtime staticlib (panic handler + core/compiler-builtins) ----
RUST_KERNEL_RUNTIME_SRC := kernel/rust/runtime.rs
RUST_KERNEL_RUNTIME_ARCHIVE := $(BUILD_DIR)/rust/liba20_rust_runtime.a
RUST_KERNEL_RUNTIME_TARGET := $(RUST_KERNEL_TARGET)
RUST_KERNEL_RUNTIME_CFG := $(if $(filter 1,$(RUST_RUNTIME_TEST)),--cfg a20_rust_runtime_panic_test,)
RUST_KERNEL_RUNTIME_FLAGS_STAMP := $(BUILD_DIR)/rust/.kernel-runtime-flags
$(eval $(call RUST_DEFINE_STAMP,KERNEL_RUNTIME,$(RUST_KERNEL_RUNTIME_FLAGS_STAMP),$(RUSTC) $(RUSTC_VERSION_VERBOSE) --target $(RUST_KERNEL_RUNTIME_TARGET) $(RUST_KERNEL_COMMON_FLAGS) $(RUST_KERNEL_RUNTIME_CFG) $(RUST_TARGET_BUILD_ID)))
$(RUST_KERNEL_RUNTIME_ARCHIVE): $(RUST_KERNEL_RUNTIME_SRC) $(RUST_KERNEL_RUNTIME_FLAGS_STAMP) $(RUST_TARGET_CORE_READY) | tools/mk/rust-kernel.mk
	@test -n "$(RUST_KERNEL_RUNTIME_TARGET)" || { echo "Rust kernel runtime has no target for ARCH=$(ARCH)" >&2; exit 1; }
	@mkdir -p $(dir $@)
	$(RUST_TARGET_BOOTSTRAP) $(RUSTC) --crate-name a20_rust_runtime --crate-type staticlib --target $(RUST_KERNEL_RUNTIME_TARGET) $(RUST_TARGET_OBJECT_FLAGS) $(RUST_KERNEL_COMMON_FLAGS) $(RUST_KERNEL_RUNTIME_CFG) $< -o $@

# ---- Modules with dynamic --cfg flags or explicit submodule/test invariants ----
RUST_NET_ROUTE_CFG := $(if $(filter 1,$(NET_PROFILE)),--cfg a20_net_embedded,) $(if $(and $(filter bsd,$(NET_STACK)),$(filter router,$(NET_ROLE))),--cfg a20_net_policy_v6,)
RUST_NET_ROUTE_FLAGS_STAMP := $(BUILD_DIR)/rust/.net-route-flags
$(eval $(call RUST_DEFINE_STAMP,NET_ROUTE,$(RUST_NET_ROUTE_FLAGS_STAMP),$(RUSTC) $(RUSTC_VERSION_VERBOSE) --target $(RUST_KERNEL_TARGET) $(RUST_KERNEL_COMMON_FLAGS) $(RUST_NET_ROUTE_CFG) $(RUST_TARGET_BUILD_ID)))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_ROUTE,kernel/net/control/route.rs,net_route.o,,$(RUST_ARCHES_ALL),$(RUST_NET_ROUTE_FLAGS_STAMP),$(RUST_NET_ROUTE_CFG)))

RUST_PROCFS_NODE_STATE_CFG := $(if $(filter 1,$(LOG_BOOT_REPORT)),--cfg a20_boot_report,) $(if $(filter 1,$(DIAG_BOOT)),--cfg a20_porting_report,) $(if $(filter 1,$(DIAG_TRACE)),--cfg a20_trace,)
RUST_PROCFS_NODE_STATE_FLAGS_STAMP := $(BUILD_DIR)/rust/.procfs-node-state-flags
$(eval $(call RUST_DEFINE_STAMP,PROCFS_NODE_STATE,$(RUST_PROCFS_NODE_STATE_FLAGS_STAMP),$(RUSTC) $(RUSTC_VERSION_VERBOSE) --target $(RUST_KERNEL_TARGET) $(RUST_KERNEL_COMMON_FLAGS) $(RUST_PROCFS_NODE_STATE_CFG) $(RUST_TARGET_BUILD_ID)))
$(eval $(call RUST_KERNEL_OBJ,RUST_PROCFS_NODE_STATE,kernel/fs/procfs/procfs_node_state.rs,procfs_node_state.o,kernel/include/fs/procfs_node_state.h,$(RUST_ARCHES_HOSTED),$(RUST_PROCFS_NODE_STATE_FLAGS_STAMP),$(RUST_PROCFS_NODE_STATE_CFG)))

# Preserve explicit usercopy submodule dependency lines audited by host tests.
RUST_USERCOPY_SUBMODULES := kernel/mm/usercopy_strings.rs
$(eval $(call RUST_KERNEL_OBJ,RUST_USERCOPY,kernel/mm/usercopy.rs,usercopy.o,$(RUST_USERCOPY_SUBMODULES),$(RUST_ARCHES_HOSTED)))
$(RUST_USERCOPY_OBJECT): $(RUST_USERCOPY_SRC) $(RUST_USERCOPY_SUBMODULES)

BTRFS_ENGINE_MODULES := $(wildcard kernel/fs/diskfs/btrfs/*.rs)
$(eval $(call RUST_KERNEL_OBJ,RUST_BTRFS_ENGINE,kernel/fs/diskfs/btrfs/btrfs_engine.rs,btrfs_engine.o,$(BTRFS_ENGINE_MODULES),$(RUST_ARCHES_ALL)))

# Cluster SSI state object (unified from inline Makefile rule).
$(eval $(call RUST_KERNEL_OBJ,RUST_SSI_STATE,kernel/cluster/ssi_state.rs,ssi_state.o,,x86_64))

# Shared extra-dependency constants referenced across related modules.
RUST_HANDLE_ENTRY_SRC := kernel/abi/native/handle_entry.rs
RUST_HANDLE_TABLE_STATE_HDR := kernel/abi/native/handle_table_state.h

# ---- Standard kernel Rust modules (grouped by subsystem) ----

# kernel/abi/linux
$(eval $(call RUST_KERNEL_OBJ,RUST_LINUX_MMSG_TXN,kernel/abi/linux/mmsg_transaction.rs,linux_mmsg_transaction.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_LINUX_SCM_RIGHTS,kernel/abi/linux/scm_rights.rs,linux_scm_rights.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_RLIMIT_POLICY,kernel/abi/linux/rlimit_policy.rs,rlimit_policy.o,kernel/abi/linux/rlimit_policy.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_SYS_POLICY,kernel/abi/linux/sys_policy.rs,sys_policy.o,kernel/abi/linux/sys_policy.h))
# kernel/abi/native
$(eval $(call RUST_KERNEL_OBJ,RUST_CHANNEL_RECV_TXN,kernel/abi/native/channel_recv_txn.rs,channel_recv_txn.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_HANDLE_SLOT,kernel/abi/native/handle_slot.rs,handle_slot.o,kernel/abi/native/handle_entry.rs,$(RUST_ARCHES_NO_RV32_MCU)))
$(eval $(call RUST_KERNEL_OBJ,RUST_HANDLE_TABLE_STATE,kernel/abi/native/handle_table_state.rs,handle_table_state.o,kernel/abi/native/handle_entry.rs kernel/abi/native/handle_table_state.h $(RUST_HANDLE_SLOT_OBJECT),$(RUST_ARCHES_NO_RV32_MCU)))
# kernel/core
$(eval $(call RUST_KERNEL_OBJ,RUST_COMPLETION_STATE,kernel/core/completion_state.rs,completion_state.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_MUTEX_STATE,kernel/core/mutex_state.rs,mutex_state.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_RW_MUTEX_STATE,kernel/core/rw_mutex_state.rs,rw_mutex_state.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_WAIT_QUEUE_STATE,kernel/core/wait_queue_state.rs,wait_queue_state.o,,$(RUST_ARCHES_HOSTED)))
# kernel/drivers/block
$(eval $(call RUST_KERNEL_OBJ,RUST_VIRTIO_BLK_CORE,kernel/drivers/block/virtio_blk_core.rs,virtio_blk_core.o,,$(RUST_ARCHES_VIRTIO_BLK)))
# kernel/drivers/core
$(eval $(call RUST_KERNEL_OBJ,RUST_DRIVER_REGISTRY,kernel/drivers/core/registry_state.rs,driver_registry_state.o,,$(RUST_ARCHES_HOSTED)))
# kernel/fs
$(eval $(call RUST_KERNEL_OBJ,RUST_BLOCK_CACHE_STATE,kernel/fs/block_cache_state.rs,block_cache_state.o,kernel/include/fs/block_cache.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_EVENTPOLL_STATE,kernel/fs/eventpoll_state.rs,eventpoll_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_FDTABLE_STATE,kernel/fs/fdtable_state.rs,fdtable_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_PAGE_CACHE_STATE,kernel/fs/page_cache_state.rs,page_cache_state.o,kernel/include/fs/page_cache.h,$(RUST_ARCHES_HOSTED)))
# kernel/fs/diskfs/ext4
$(eval $(call RUST_KERNEL_OBJ,RUST_EXT4_EXTENT_TXN,kernel/fs/diskfs/ext4/ext4_extent_txn.rs,ext4_extent_txn.o,kernel/fs/diskfs/ext4/ext4_mount_state.rs kernel/fs/diskfs/ext4/ext4_sync_plan.rs,$(RUST_ARCHES_HOSTED)))
# kernel/fs/procfs
$(eval $(call RUST_KERNEL_OBJ,RUST_PROCFS_STATE,kernel/fs/procfs/procfs_state.rs,procfs_state.o,kernel/include/fs/procfs_state.h,$(RUST_ARCHES_HOSTED)))
# kernel/fs/uxfs
$(eval $(call RUST_KERNEL_OBJ,RUST_UXFS_LIFETIME_STATE,kernel/fs/uxfs/lifetime_state.rs,uxfs_lifetime_state.o,kernel/include/fs/uxfs_lifetime_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_UXFS_OPS_STATE,kernel/fs/uxfs/uxfs_ops_state.rs,uxfs_ops_state.o,kernel/include/fs/uxfs_ops_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_UXFS_RPC_STATE,kernel/fs/uxfs/uxfs_state.rs,uxfs_rpc_state.o,kernel/include/fs/ufs_proto.h,$(RUST_ARCHES_HOSTED)))
# kernel/fs/vfs
$(eval $(call RUST_KERNEL_OBJ,RUST_FILE_STATE,kernel/fs/vfs/file_state.rs,vfs_file_state.o,kernel/include/fs/vfs/file_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_UXFS_VNODE_IDENTITY,kernel/fs/vfs/vnode_identity.rs,vnode_identity.o,kernel/include/fs/vfs/vnode_identity.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_DCACHE_STATE,kernel/fs/vfs/dcache_state.rs,vfs_dcache_state.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_LIFECYCLE,kernel/fs/vfs/vfs_lifecycle.rs,vfs_lifecycle.o,kernel/fs/vfs/shutdown_state.rs kernel/fs/vfs/vfile_lifecycle.rs kernel/include/fs/vfs/shutdown.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_MNTNS_STATE,kernel/fs/vfs/mntns_lifecycle.rs,vfs_mntns_lifecycle.o,kernel/include/fs/vfs/mntns_lifecycle.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_MOUNT_STATE,kernel/fs/vfs/mount_state.rs,vfs_mount_state.o,kernel/include/fs/vfs/mount_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_MUTATE_STATE,kernel/fs/vfs/mutate_state.rs,vfs_mutate_state.o,kernel/include/fs/vfs/mutate_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_PATH_STATE,kernel/fs/vfs/path_state.rs,vfs_path_state.o,kernel/include/fs/vfs/path_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VFS_PATH_WALK_STATE,kernel/fs/vfs/path_walk_state.rs,vfs_path_walk_state.o,kernel/include/fs/vfs/path_walk_state.h,$(RUST_ARCHES_HOSTED)))
# kernel/ipc
$(eval $(call RUST_KERNEL_OBJ,RUST_CHANNEL_SEND,kernel/ipc/channel_send.rs,channel_send.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_EVENT_DESCRIPTOR_STATE,kernel/ipc/event_descriptor_state.rs,event_descriptor_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_EVENT_QUEUE,kernel/ipc/event_queue.rs,event_queue.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_FUTEX_WAIT,kernel/ipc/futex_wait.rs,futex_wait.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_POSIX_MQ,kernel/ipc/posix_mq.rs,posix_mq.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_SYSV_MSG,kernel/ipc/sysv_msg.rs,sysv_msg.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_SYSV_SEM,kernel/ipc/sysv_sem.rs,sysv_sem.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_SYSV_SHM,kernel/ipc/sysv_shm.rs,sysv_shm.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_USERFAULTFD_STATE,kernel/ipc/userfaultfd_state.rs,userfaultfd_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_VMO_PAGER,kernel/ipc/pager_vmo.rs,pager_vmo.o,kernel/ipc/pager_supply.rs,$(RUST_ARCHES_HOSTED)))
# kernel/mm
$(eval $(call RUST_KERNEL_OBJ,RUST_ASLR_POLICY,kernel/mm/aslr_policy.rs,aslr_policy.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_COW_CLONE,kernel/mm/cow_clone.rs,cow_clone.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_COW_FAULT,kernel/mm/cow_fault.rs,cow_fault.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_COW_STATUS,kernel/mm/cow_status.rs,cow_status.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_DONTUNMAP_TXN,kernel/mm/mremap_dontunmap_txn.rs,mremap_dontunmap_txn.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_ELF_CORE,kernel/mm/elf_core.rs,elf_core.o,kernel/include/mm/elf_rust.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_FAULT_STATUS,kernel/mm/fault_status.rs,fault_status.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_FLAT_POLICY,kernel/mm/flat_policy.rs,flat_policy.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_MADVISE_POLICY,kernel/mm/madvise_policy.rs,madvise_policy.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_MEMPOLICY_STATE,kernel/mm/mempolicy_state.rs,mempolicy_state.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_MMAP_POLICY,kernel/mm/mmap_policy.rs,mmap_policy.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_MM_SHUTDOWN_WRITE,kernel/mm/shutdown_write.rs,mm_shutdown_write.o,kernel/include/mm/shutdown_write.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_MPROTECT_TXN,kernel/mm/mprotect_txn.rs,mprotect_txn.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_MSEAL_POLICY,kernel/mm/mseal_policy.rs,mseal_policy.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_MUNMAP_TXN,kernel/mm/munmap_txn.rs,munmap_txn.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_OOM_POLICY,kernel/mm/oom_policy.rs,oom_policy.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_PROCESS_VM,kernel/mm/process_vm.rs,process_vm.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_SWAP_SLOTS,kernel/mm/swap_slots.rs,swap_slots.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VMAR_POLICY,kernel/mm/vmar_policy.rs,vmar_policy.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VMA_REGION,kernel/mm/vma_region.rs,vma_region.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VMO_LIFECYCLE,kernel/mm/vmo_lifecycle.rs,vmo_lifecycle.o,,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_VMO_PAGE,kernel/mm/vmo_page.rs,vmo_page.o,kernel/mm/vmo_sparse.rs,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_WX_POLICY,kernel/mm/wx_policy.rs,wx_policy.o,,$(RUST_ARCHES_HOSTED)))
# kernel/net/backends/lwip
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_LWIP_STACK,kernel/net/backends/lwip/lwip_stack.rs,lwip_stack_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET,kernel/net/backends/lwip/socket_inet_accept.rs,socket_inet_accept_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_BH,kernel/net/backends/lwip/socket_inet_bh.rs,socket_inet_bh_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_BIND,kernel/net/backends/lwip/socket_inet_bind.rs,socket_inet_bind_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_CONNECT,kernel/net/backends/lwip/socket_inet_connect.rs,socket_inet_connect_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_LIFE,kernel/net/backends/lwip/socket_inet_life.rs,socket_inet_life_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_OPT,kernel/net/backends/lwip/socket_inet_opt.rs,socket_inet_opt_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_SEND,kernel/net/backends/lwip/socket_inet_send.rs,socket_inet_send_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_INET_SEND_TCP,kernel/net/backends/lwip/socket_inet_send_tcp.rs,socket_inet_send_tcp_state.o))
# kernel/net/control
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_NETLINK,kernel/net/control/socket_netlink.rs,socket_netlink_state.o))
# kernel/net/filter
$(eval $(call RUST_KERNEL_OBJ,RUST_NETFILTER,kernel/net/filter/netfilter_rewrite.rs,netfilter_rewrite.o,,$(RUST_ARCHES_NO_RV32)))
$(eval $(call RUST_KERNEL_OBJ,RUST_NETFILTER_FILTER,kernel/net/filter/netfilter_filter.rs,netfilter_filter_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NETFILTER_NAT,kernel/net/filter/netfilter_nat.rs,netfilter_nat_state.o))
# kernel/net/socket
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_PACKET,kernel/net/socket/socket_packet.rs,socket_packet_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_ACCEPT,kernel/net/socket/socket_accept.rs,socket_accept_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_FILE,kernel/net/socket/socket_file.rs,socket_file_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_OPTIONS,kernel/net/socket/socket_options.rs,socket_options_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_POLL,kernel/net/socket/socket_poll.rs,socket_poll_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_QUEUE,kernel/net/socket/socket_queue.rs,socket_queue_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_RECV,kernel/net/socket/socket_recv.rs,socket_recv_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_REGISTRY,kernel/net/socket/socket_registry.rs,socket_registry_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_SENDTO,kernel/net/socket/socket_sendto.rs,socket_sendto_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_NET_SOCKET_UNIX,kernel/net/socket/socket_unix.rs,socket_unix_state.o))
# kernel/proc
$(eval $(call RUST_KERNEL_OBJ,RUST_ALARM_TIMER,kernel/proc/alarm_timer_state.rs,alarm_timer_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_CKPT_IMAGE,kernel/proc/ckpt_image.rs,ckpt_image.o,kernel/proc/ckpt_image.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_CLONE_TXN,kernel/proc/clone_txn.rs,clone_txn.o,kernel/proc/task_construction_ops.rs kernel/proc/clone_txn.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_COREDUMP_LAYOUT,kernel/proc/coredump_layout.rs,coredump_layout.o,kernel/proc/coredump_layout.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_EEVDF_MATH,kernel/proc/eevdf_math.rs,eevdf_math.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_EXIT_REPARENT,kernel/proc/exit_reparent.rs,exit_reparent.o,kernel/proc/exit_reparent.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_PARK_WAIT,kernel/proc/park_wait_state.rs,park_wait_state.o,kernel/proc/park_wait_state.h,$(RUST_ARCHES_HOSTED)))
$(eval $(call RUST_KERNEL_OBJ,RUST_PIDNS_STATE,kernel/proc/pidns_state.rs,pidns_state.o,kernel/include/proc/pidns.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_PID_ALLOC,kernel/proc/pid_alloc.rs,pid_alloc.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_POSIX_TIMER,kernel/proc/posix_timer_state.rs,posix_timer_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_PROC_ACCOUNTING,kernel/proc/proc_accounting.rs,proc_accounting.o,kernel/proc/proc_accounting.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_PTRACE_STATE,kernel/proc/ptrace_state.rs,ptrace_state.o,kernel/proc/ptrace_state.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_RESOURCE_NS,kernel/proc/resource_ns_state.rs,resource_ns_state.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_RT_SCHED,kernel/proc/rt_sched.rs,rt_sched.o,kernel/include/proc/proc.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_SIGNAL_CORE,kernel/proc/signal_core.rs,signal_core.o,kernel/proc/signal_core.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_TASK,kernel/proc/task_object.rs,task_object.o,,$(RUST_ARCHES_NO_RV32_MCU)))
$(eval $(call RUST_KERNEL_OBJ,RUST_TASKLIST,kernel/proc/tasklist.rs,tasklist.o,kernel/proc/tasklist.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_TASK_CONSTRUCTION,kernel/proc/task_construction.rs,task_construction.o,kernel/proc/task_construction_ops.rs))
$(eval $(call RUST_KERNEL_OBJ,RUST_TASK_EXIT,kernel/proc/task_exit.rs,task_exit.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_TASK_LIFECYCLE,kernel/proc/task_lifecycle.rs,task_lifecycle.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_TASK_PLACEMENT,kernel/proc/task_placement.rs,task_placement.o,kernel/proc/task_placement.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_WAIT4,kernel/proc/wait4_state.rs,wait4_state.o,kernel/proc/wait4_state.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_WAIT_TIMER,kernel/proc/wait_timer.rs,wait_timer.o,,,,,A20_WAIT_TIMER_STORAGE_CAPACITY=$$(RUST_WAIT_TIMER_CAPACITY)))
$(eval $(call RUST_KERNEL_OBJ,RUST_XLATOR_CONFIG,kernel/proc/xlator_config.rs,xlator_config.o,kernel/proc/xlator_tmpl_types.rs kernel/proc/xlator_config.h kernel/proc/xlator_tmpl.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_XLATOR_TMPL,kernel/proc/xlator_tmpl.rs,xlator_tmpl.o,kernel/proc/xlator_tmpl_types.rs kernel/proc/xlator_tmpl.h))
# kernel/security
$(eval $(call RUST_KERNEL_OBJ,RUST_CRED_STATE,kernel/security/cred_state.rs,cred_state.o,kernel/security/cred_state.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_ENVELOPE_POLICY,kernel/security/envelope_policy.rs,envelope_policy.o,kernel/include/security/envelope_policy.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_KEYRING,kernel/security/keyring.rs,keyring.o,kernel/include/security/keyring.h))
$(eval $(call RUST_KERNEL_OBJ,RUST_LANDLOCK,kernel/security/landlock.rs,landlock.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_SECCOMP,kernel/security/seccomp.rs,seccomp.o))
$(eval $(call RUST_KERNEL_OBJ,RUST_USERNS_POLICY,kernel/security/userns_policy.rs,userns_policy.o))
