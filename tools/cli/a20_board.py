"""Board and artifact actions for a20: hardware flashing and image packaging.

These actions cover the flows that are not QEMU runs: programming a board's
flash, GRUB/UEFI VirtualBox images, VisionFive 2 FIT SD cards, and release
artifact assembly.  Configuration comes from the instance; which programmer to
use comes from components/flash-backends.toml; the recipe itself stays in the
Makefile target the backend names.
"""

from __future__ import annotations

from typing import Final, assert_never

from a20_instance import RELEASE_ARCH_ARTIFACTS, Instance
from a20_error import A20Error
from a20_make import build_instance, exec_make
from a20_registry import FlashBackend, RegistryError, load_flash_backends

FLASH_TARGET_REACHABLE: Final = frozenset({"flash-xuanwu-openocd", "flash-para-ec-openocd", "flash-para-kvm-openocd",
                                           "flash-esp32-c3", "flash-hi3861"})


def firmware_make_args(inst: Instance) -> list[str]:
    """Keep prepare and package on the firmware selected by the instance."""
    if inst.board == "quartz64-zero" and inst.package.variant == "video":
        return ["QUARTZ64_ZERO_VIDEO=1"]
    return []


def run_flash(inst: Instance, backends: tuple[FlashBackend, ...],
              make_args: list[str], dry_run: bool) -> None:
    """Build the firmware, then program the board with the declared backend."""
    name = inst.flash.tool
    if not name:
        raise A20Error(f"{inst.source}: [flash].tool is required for 'a20 flash'")
    backend = next((b for b in backends if b.name == name), None)
    if backend is None:
        supported = ", ".join(sorted(b.name for b in backends)) or "(none)"
        raise A20Error(f"{inst.source}: flash.tool '{name}' is not a registered backend",
                         hint=f"register it in components/flash-backends.toml "
                              f"(known backends: {supported})")
    if inst.board not in backend.boards:
        raise A20Error(
            f"{inst.source}: backend '{name}' is not validated for board "
            f"'{inst.board}'; it covers {', '.join(backend.boards)}")
    mismatch = backend.geometry_mismatch(inst.stm32.flash_kb, inst.stm32.ram_kb)
    if mismatch:
        raise A20Error(
            f"{inst.source}: backend '{name}' is written for a different flash "
            f"geometry than this manifest declares ({mismatch})",
            hint="erasing with the wrong geometry runs off the end of the part, "
                 "so this is refused")
    build_instance(inst, list(make_args), dry_run)
    exec_make(inst, backend.make_target, list(make_args), dry_run)


def run_package(inst: Instance, make_args: list[str], dry_run: bool) -> None:
    """Build and assemble the artifact declared by [package].kind."""
    kind = inst.package.kind
    if kind is None:
        raise A20Error(f"{inst.source}: [package] kind is required for 'a20 package'")
    match kind:
        case "board-sdcard":
            target = {"pine-a64": "pine-a64-sdcard",
                      "licheerv-nano": "licheerv-nano-sdcard",
                      "lichee-pi-zero": "lichee-pi-zero-sdcard",
                      "quartz64-zero": "quartz64-zero-sdcard",
                      "rock5b": "rock5b-sdcard",
                      "ox64": "ox64-sdcard"}.get(inst.board)
            if target is None:
                raise A20Error(f"no SD-card packager for board {inst.board}")
            extra = [*firmware_make_args(inst), *make_args,
                     f"HANDOFF_INSTANCE={inst.source}"]
            # The instance names its deployable artifact; keep recovery and
            # interactive images distinct while sharing the prepared firmware.
            image_variable = {"pine-a64": "PINE_A64_IMAGE",
                              "lichee-pi-zero": "LICHEE_PI_ZERO_IMAGE",
                              "quartz64-zero": "QUARTZ64_ZERO_IMAGE",
                              "rock5b": "ROCK5B_IMAGE",
                              "licheerv-nano": "LICHEERV_NANO_IMAGE",
                              "ox64": "OX64_IMAGE"}.get(inst.board)
            if image_variable and inst.target.boot_media:
                extra.append(f"{image_variable}={inst.target.boot_media[0]}")
            exec_make(inst, target, extra, dry_run)
        case "grub-iso":
            # A physical PC boots the same ISO from a USB stick, so it needs the
            # artifact at a stable path an instance can name in boot_media; the
            # VirtualBox one lives in the per-build directory and is never
            # written to a device.
            if (inst.package.variant or "vbox") == "rescue-usb":
                extra = list(make_args)
                if inst.target.boot_media:
                    extra.append(f"PC_RESCUE_ISO={inst.target.boot_media[0]}")
                exec_make(inst, "pc-rescue-iso", extra, dry_run)
            else:
                exec_make(inst, "_vbox_iso_x86_64_impl", list(make_args), dry_run)
        case "grub-disk":
            # A directly bootable raw disk rather than an ISO: the same shape the
            # aarch64 VirtualBox already produces, so both architectures hand an
            # operator one disk to attach instead of optical media.  It boots via
            # GRUB, which starts from BIOS or UEFI alike.
            exec_make(inst, "pc-rescue-disk", list(make_args), dry_run)
        case "uefi-disk":
            # ESP holds BOOTX64.EFI instead of GRUB.  GRUB 2.12 does not fill
            # the multiboot ACPI tags, so a multiboot kernel booted by GRUB under
            # UEFI never gets the RSDP and cannot find MCFG; our loader reads it
            # from the firmware configuration table instead.
            #
            # The make target stages the image under build/x86_64-pc/ rather than
            # leaving it in the per-build directory, because an instance that
            # deploys this disk has to name one stable path in boot_media.
            extra = list(make_args)
            if inst.target.boot_media:
                extra.append(f"PC_UEFI_OUTPUT={inst.target.boot_media[0]}")
            extra.extend([f"DEV_MEDIA_DIR=build/dev-media/{inst.name}",
                          "PACKAGE_UEFI_OUTPUT=$(PC_UEFI_OUTPUT)"])
            exec_make(inst, "package-uefi", extra, dry_run)
        case "uefi-image":
            variant = inst.package.variant or "default"
            extra = list(make_args)
            if inst.board == "aarch64-efi":
                output_var = "AARCH64_UEFI_OUTPUT"
                if inst.target.boot_media:
                    extra.append(f"AARCH64_UEFI_OUTPUT={inst.target.boot_media[0]}")
                elif inst.machine.platform == "surface-laptop-7":
                    slug = {"text": "shell"}.get(variant, "desktop" if variant == "world" else variant)
                    extra.append(f"AARCH64_UEFI_OUTPUT=build/surface-laptop-7/a20os-surface-laptop-7-{slug}.img")
                else:
                    extra.append(f"AARCH64_UEFI_OUTPUT=build/aarch64-efi/a20os-aarch64-efi-{variant}.img")
            else:
                output_var = {"default": "VBOX_AARCH64_IMG", "text": "VBOX_AARCH64_TEXT_IMG"}[variant]
            extra.extend([f"DEV_MEDIA_DIR=build/dev-media/{inst.name}",
                          f"PACKAGE_UEFI_OUTPUT=$({output_var})"])
            exec_make(inst, "package-uefi", extra, dry_run)
        case "kernel-bundle":
            # A board with no block driver: the artifact is the kernel plus the
            # boot-chain commands to load it.  mk_kernel_bundle.sh takes the
            # load address from the ELF, so nothing about the board is restated
            # here or in the manifest.
            target = {"ls2k0300": "ls2k0300-bundle",
                      "m0sense-bl702": "m0sense-probe",
                      "esp32-c3": "esp32-c3-package",
                      "hi3861": "hi3861-package"}.get(inst.board, "kernel-bundle")
            extra = list(make_args)
            if target in {"kernel-bundle", "ls2k0300-bundle"}:
                extra.append(f"HANDOFF_INSTANCE={inst.source}")
            exec_make(inst, target, extra, dry_run)
        case "fit-sdcard":
            # VF2 image assembly (firmware check, extra partition variants)
            # is orchestrated by the vf2-* make targets; the instance carries
            # the validated board/arch identity.  a20_validate rejects any
            # variant that is not one of these targets.
            exec_make(inst, f"vf2-{inst.package.variant}", list(make_args), dry_run)
        case "release":
            default_kernel, default_disk = RELEASE_ARCH_ARTIFACTS[inst.arch]
            kernel_out = inst.package.kernel_out or default_kernel
            disk_out = inst.package.disk_out or default_disk
            extra = [*make_args, f"KERNEL_OUT={kernel_out}", f"DISK_OUT={disk_out}"]
            exec_make(inst, "_release_build", extra, dry_run)
        case unreachable:
            assert_never(unreachable)
