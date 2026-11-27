ifneq ($(ARCH):$(NOMMU):$(COOPERATIVE_BOOT),aarch64:0:0)
$(error arm-pc requires ARCH=aarch64 NOMMU=0 COOPERATIVE_BOOT=0)
endif
ifneq ($(DRIVER_DEPLOYMENT),generic)
$(error arm-pc requires generic driver deployment)
endif

ifneq ($(ARM_PC_MACHINE),surface-laptop-7)
$(error Unsupported ARM_PC_MACHINE '$(ARM_PC_MACHINE)')
endif
ARM_PC_MACHINE_DIR := $(KERNEL_DIR)/drivers/platform/$(ARM_PC_MACHINE)
include $(ARM_PC_MACHINE_DIR)/machine.mk
ARCH_CFLAGS += -I$(ARM_PC_MACHINE_DIR)

AARCH64_UEFI_BOARD_HEADER := $(ARM_PC_MACHINE_DIR)/arm_pc_machine_boot.h
AARCH64_UEFI_LOAD_ADDRESS := $(shell awk '/^\#define ARM_PC_KERNEL_BASE / {print $$3}' $(AARCH64_UEFI_BOARD_HEADER))
ARCH_LDFLAGS += -Wl,--defsym=PHYS_BASE=$(AARCH64_UEFI_LOAD_ADDRESS) \
                -Wl,--defsym=VIRT_BASE=PHYS_BASE+0x8000000000
