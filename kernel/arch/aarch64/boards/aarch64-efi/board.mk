ifneq ($(ARCH):$(NOMMU):$(COOPERATIVE_BOOT),aarch64:0:0)
$(error aarch64-efi requires ARCH=aarch64 NOMMU=0 COOPERATIVE_BOOT=0)
endif
ifneq ($(DRIVER_DEPLOYMENT),generic)
$(error aarch64-efi requires generic driver deployment)
endif

ifeq ($(MACHINE_PROFILE),surface-laptop-7)
# A profile supplies the physical boot layout; devices and resources still
# come from the runtime machine_profile.  Keep the load window agreement
# explicit because the UEFI loader embeds the linked kernel image.
AARCH64_UEFI_BOARD_HEADER := $(SURFACE_PLATFORM_DIR)/surface_machine_boot.h
AARCH64_UEFI_LOAD_ADDRESS := 0xa0200000
ARCH_CFLAGS += -DCONFIG_MACHINE_SURFACE_LAPTOP_7 \
               -DCONFIG_PANIC_HALT \
               -I$(SURFACE_PLATFORM_DIR) -I$(WCN7850_DIR)
else
AARCH64_UEFI_BOARD_HEADER := $(KERNEL_DIR)/arch/aarch64/boards/aarch64-efi/board_boot.h
AARCH64_UEFI_LOAD_ADDRESS := 0x40200000
endif

ARCH_LDFLAGS += -Wl,--defsym=PHYS_BASE=$(AARCH64_UEFI_LOAD_ADDRESS) \
                -Wl,--defsym=VIRT_BASE=PHYS_BASE+0x8000000000
