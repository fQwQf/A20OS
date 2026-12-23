# GENERATED from components/drivers.toml by `make regen-driver-fragment`.
# Do not edit by hand: edit the TOML and regenerate.  `make
# check-component-registry` fails if this file is stale.

DRVMOD_MODULES_riscv64 := rtc.a20drv virtio-blk.a20drv virtio-scsi.a20drv dw-sdio.a20drv sdhci.a20drv virtio-net.a20drv virtio-gpu.a20drv virtio-snd.a20drv sg2002-audio.a20drv vinput.a20drv vinput-probe.a20drv abi-probe.a20drv hda.a20drv virtio-console.a20drv virtio-rng.a20drv usb-cdc-ncm.a20drv
EARLY_DRVMOD_MODULES_riscv64 := rtc.a20drv virtio-blk.a20drv virtio-scsi.a20drv dw-sdio.a20drv sdhci.a20drv
DRVMOD_MODULES_x86_64 := virtio-blk.a20drv virtio-scsi.a20drv ahci.a20drv pc-spkr.a20drv cmos-rtc.a20drv virtio-net.a20drv virtio-gpu.a20drv virtio-snd.a20drv vinput.a20drv hda.a20drv nvme.a20drv ps2.a20drv tpm.a20drv e1000.a20drv vmsvga.a20drv virtio-console.a20drv virtio-rng.a20drv xhci.a20drv usb-hid.a20drv usb-storage.a20drv usb-hub.a20drv r8169.a20drv rtl8139.a20drv i2c-designware.a20drv i2c-hid.a20drv rtw89-pci.a20drv usb-cdc-ncm.a20drv
EARLY_DRVMOD_MODULES_x86_64 := virtio-blk.a20drv virtio-scsi.a20drv ahci.a20drv pc-spkr.a20drv cmos-rtc.a20drv
DRVMOD_MODULES_aarch64 := rtc.a20drv virtio-blk.a20drv virtio-scsi.a20drv dw-sdio.a20drv sunxi-mmc.a20drv sdhci.a20drv ahci.a20drv virtio-net.a20drv virtio-gpu.a20drv virtio-snd.a20drv sunxi-codec.a20drv rk817-codec.a20drv vinput.a20drv vinput-probe.a20drv hda.a20drv nvme.a20drv virtio-console.a20drv xhci.a20drv xhci-platform.a20drv usb-hid.a20drv usb-storage.a20drv usb-hub.a20drv r8169.a20drv surface-keyboard.a20drv surface-lid.a20drv surface-usb.a20drv surface-touchpad.a20drv surface-geni-i2c.a20drv surface-i2c-hid.a20drv surface-wcn7850.a20drv i2c-designware.a20drv i2c-hid.a20drv rtw89-pci.a20drv dwmac-rk.a20drv aic8800-sdio.a20drv usb-cdc-ncm.a20drv es8388-codec.a20drv para-pmu-ec.a20drv ufshcd.a20drv lt6911uxc-csi.a20drv tca8418-keypad.a20drv iqs7211e-tp.a20drv lis2dw12-imu.a20drv
EARLY_DRVMOD_MODULES_aarch64 := rtc.a20drv virtio-blk.a20drv virtio-scsi.a20drv dw-sdio.a20drv sunxi-mmc.a20drv sdhci.a20drv ahci.a20drv nvme.a20drv
DRVMOD_MODULES_loongarch64 := rtc.a20drv virtio-blk.a20drv virtio-scsi.a20drv virtio-net.a20drv virtio-gpu.a20drv virtio-snd.a20drv vinput.a20drv hda.a20drv nvme.a20drv virtio-console.a20drv xhci.a20drv usb-hid.a20drv usb-storage.a20drv usb-hub.a20drv usb-cdc-ncm.a20drv
EARLY_DRVMOD_MODULES_loongarch64 := rtc.a20drv virtio-blk.a20drv virtio-scsi.a20drv

# Unset for any other ARCH, matching the previous explicit empty
# assignment: undefined and empty are equivalent for every consumer.
DRVMOD_MODULES := $(DRVMOD_MODULES_$(ARCH))
EARLY_DRVMOD_MODULES := $(EARLY_DRVMOD_MODULES_$(ARCH))
