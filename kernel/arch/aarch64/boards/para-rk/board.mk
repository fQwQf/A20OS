ifneq ($(ARCH),aarch64)
$(error BOARD=para-rk requires ARCH=aarch64)
endif
ifeq ($(NOMMU),1)
$(error BOARD=para-rk requires MMU)
endif
ifeq ($(COOPERATIVE_BOOT),1)
$(error BOARD=para-rk requires architectural timer IRQs)
endif

# Rockchip ARM64 Image entry address (shared across RK3572 and RK3588 U-Boot FIT)
ARCH_LDFLAGS += -Wl,--defsym=PHYS_BASE=0x02080000                 -Wl,--defsym=VIRT_BASE=0x0000008002080000
