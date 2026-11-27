ifeq ($(filter $(NR_CPUS),1 2 3 4 5 6 7 8 9 10 11 12),)
$(error surface-laptop-7 supports NR_CPUS=1 through 12)
endif

# The built-in display is the only panic console during bring-up.
ARCH_CFLAGS += -DCONFIG_PANIC_HALT

WCN7850_DIR := $(KERNEL_DIR)/drivers/net/wireless/wcn7850
ARCH_CFLAGS += -I$(WCN7850_DIR)
ARM_PC_MACHINE_SRCS := $(addprefix $(ARM_PC_MACHINE_DIR)/,machine.c surface_drvmod.c surface_clocks.c surface_smmu.c surface_smmu_mmio.c surface_wcn_mmio_policy.c)
