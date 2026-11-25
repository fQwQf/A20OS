ifneq ($(ARCH):$(NOMMU):$(COOPERATIVE_BOOT),aarch64:0:0)
$(error surface-laptop-7 requires ARCH=aarch64 NOMMU=0 COOPERATIVE_BOOT=0)
endif
ifeq ($(filter $(NR_CPUS),1 2 3 4 5 6 7 8 9 10 11 12),)
$(error surface-laptop-7 supports NR_CPUS=1 through 12)
endif

# The built-in display is the only panic console during bring-up.
ARCH_CFLAGS += -DCONFIG_PANIC_HALT

# Reuse the AArch64 linker layout with the Surface's physical window.
AARCH64_UEFI_BOARD_HEADER := $(BOARD_INCLUDE_DIR)/board_boot.h
AARCH64_UEFI_LOAD_ADDRESS := $(shell awk '/^\#define SURFACE_KERNEL_BASE / {print $$3}' $(AARCH64_UEFI_BOARD_HEADER))
ARCH_LDFLAGS += -Wl,--defsym=PHYS_BASE=$(AARCH64_UEFI_LOAD_ADDRESS) \
                -Wl,--defsym=VIRT_BASE=PHYS_BASE+0x8000000000

ifneq ($(DRIVER_DEPLOYMENT),generic)
$(error surface-laptop-7 uses the generic driver deployment)
endif

# Board infrastructure used before the boot disk is mounted.
SURFACE_BOOT_DRIVER_SRCS = $(addprefix $(BOARD_DRIVER_DIR)/,surface_clocks.c surface_smmu.c surface_smmu_mmio.c surface_wcn_mmio_policy.c)
