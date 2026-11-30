ifneq ($(ARCH),aarch64)
$(error BOARD=rock5b requires ARCH=aarch64)
endif
ifneq ($(NR_CPUS),1)
$(error BOARD=rock5b currently supports NR_CPUS=1 only)
endif
ifeq ($(NOMMU),1)
$(error BOARD=rock5b requires MMU)
endif
ifeq ($(COOPERATIVE_BOOT),1)
$(error BOARD=rock5b requires architectural timer IRQs)
endif

# Reuse the AArch64 linker layout at the board's fixed ARM64 Image address.
ARCH_LDFLAGS += -Wl,--defsym=PHYS_BASE=0x02080000 \
                -Wl,--defsym=VIRT_BASE=0x0000008002080000
