#!/usr/bin/env python3
"""Build pinned ROCK 5B boot firmware and package an A20OS microSD image."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import urllib.request

from pine_a64 import (
    PrepareError, ROOT, SOURCES, SOURCE_DATE_EPOCH, artifact,
    firmware_environment, regular_output, root_compatible, run, sha256,
    source_tree,
)
from rockchip_sd import SdBoot, assemble, check_firmware_image

BASE = ROOT / "build/rock5b"
DTB_NAME = "rk3588-rock-5b.dtb"
DEFCONFIG = "rock5b-rk3588_defconfig"
RKBIN_COMMIT = "3e288fe814e059dd06833495f845cab04ac20a5c"
DDR = "rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.24.bin"
BL31 = "rk3588_bl31_v1.56.elf"
BLOBS = {
    DDR: "2853a0da7ab895af43d50615af73eccf0694115dd0202483ee1c93c9071a42c3",
    BL31: "2864c2fc36333e03e7e3fe6459225d320d310850b4ac7620d1f3601efb7d4a9b",
}
BOOT = SdBoot(
    board="rock5b",
    label="Radxa ROCK 5B",
    dtb=DTB_NAME,
    load_address=0x02080000,
    fdt_address=0x0A000000,
    mmc_partition="${devnum}:${distro_bootpart}",
    source_date_epoch=SOURCE_DATE_EPOCH,
    fdt_high=0x3FFFFFFF,
)
OPTIONS = ("BOOTMETH_SCRIPT", "CMD_BOOTFLOW", "CMD_BOOTI", "CMD_CRC32",
           "CRC32_VERIFY", "CMD_FAT", "CMD_ITEST", "USE_BOOTCOMMAND")
BOOTCOMMAND = "setenv boot_targets mmc1; bootflow scan -lb"
OUTPUTS = ("u-boot-rockchip.bin", DTB_NAME, "mkimage")


def download_blob(cache: Path, name: str) -> Path:
    path = cache / name
    if not path.exists():
        url = f"https://raw.githubusercontent.com/rockchip-linux/rkbin/{RKBIN_COMMIT}/bin/rk35/{name}"
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as stream:
            temporary = Path(stream.name)
            try:
                with urllib.request.urlopen(url, timeout=60) as response:
                    shutil.copyfileobj(response, stream)
                stream.close()
                if sha256(temporary) != BLOBS[name]:
                    raise PrepareError(f"Rockchip blob digest mismatch: {name}")
                temporary.replace(path)
            finally:
                temporary.unlink(missing_ok=True)
    if path.is_symlink() or sha256(path) != BLOBS[name]:
        raise PrepareError(f"modified Rockchip blob: {path}")
    return path


def validate_payloads(firmware: Path) -> None:
    check_firmware_image((firmware / OUTPUTS[0]).read_bytes())
    compatible = root_compatible((firmware / DTB_NAME).read_bytes())
    if not {"radxa,rock-5b", "rockchip,rk3588"}.issubset(compatible):
        raise PrepareError("DTB must describe a Radxa ROCK 5B")


def prepare(args: argparse.Namespace) -> None:
    cache, work, out = (path.resolve() for path in (args.cache, args.work, args.out))
    env = firmware_environment()
    gcc = args.cross_compile + "gcc"
    for command in ("make", gcc, "bison", "flex", "swig", "openssl"):
        if not shutil.which(command):
            raise PrepareError(f"missing host tool {command}; see docs/zh/platforms/rk3588.md")
    cache.mkdir(parents=True, exist_ok=True)
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    pydeps = work / "python-deps"
    if not (pydeps / "elftools").is_dir():
        run([sys.executable, "-m", "pip", "install", "--target", str(pydeps),
             "--disable-pip-version-check", "pyelftools==0.32"])
    env["PYTHONPATH"] = str(pydeps) + os.pathsep + env.get("PYTHONPATH", "")
    uboot = source_tree("u-boot", cache)
    build = work / "u-boot"
    make = ["make", "-C", str(uboot), f"O={build}",
            f"CROSS_COMPILE={args.cross_compile}", f"PYTHON3={sys.executable}",
            f"ROCKCHIP_TPL={download_blob(cache, DDR)}", f"BL31={download_blob(cache, BL31)}"]
    run([*make, DEFCONFIG], env=env)
    config = build / ".config"
    switches = [value for option in OPTIONS for value in ("--enable", option)]
    run([str(uboot / "scripts/config"), "--file", str(config), *switches,
         "--set-str", "BOOTCOMMAND", BOOTCOMMAND], env=env)
    run([*make, "olddefconfig"], env=env)
    required = [f"CONFIG_{option}=y" for option in OPTIONS]
    required.append(f'CONFIG_BOOTCOMMAND="{BOOTCOMMAND}"')
    if not set(required).issubset(config.read_text().splitlines()):
        raise PrepareError("U-Boot rejected a required SD boot configuration option")
    run([*make, f"-j{args.jobs}"], env=env)
    sources = (build / OUTPUTS[0], build / "dts/upstream/src/arm64/rockchip" / DTB_NAME,
               build / "tools/mkimage")
    manifest_path = out / "manifest.json"
    for name in (*OUTPUTS, manifest_path.name):
        regular_output(out / name)
    with tempfile.TemporaryDirectory(dir=out, prefix=".prepare-") as directory:
        stage = Path(directory)
        for source, name in zip(sources, OUTPUTS, strict=True):
            shutil.copy2(source, stage / name)
        validate_payloads(stage)
        manifest = {
            "format": "a20os-rock5b-firmware-v1",
            "board": BOOT.board,
            "hardware_validated": False,
            "sources": {"u-boot": SOURCES["u-boot"]},
            "rkbin_commit": RKBIN_COMMIT,
            "rkbin_files": BLOBS,
            "defconfig": DEFCONFIG,
            "config_overrides": required,
            "source_date_epoch": SOURCE_DATE_EPOCH,
            "compiler": run([gcc, "--version"], capture=True).splitlines()[0],
            "files": {name: artifact(stage / name) for name in OUTPUTS},
        }
        (stage / manifest_path.name).write_text(json.dumps(manifest, indent=2) + "\n")
        for name in (*OUTPUTS, manifest_path.name):
            (stage / name).replace(out / name)
    print(f"ROCK 5B firmware ready: {out}")


def sdcard(args: argparse.Namespace) -> None:
    firmware = args.firmware.resolve()
    manifest_path = firmware / "manifest.json"
    if not manifest_path.is_file():
        raise PrepareError("firmware is missing; run tools/a20 prepare rk3588")
    manifest = json.loads(manifest_path.read_text())
    if manifest.get("format") != "a20os-rock5b-firmware-v1" or manifest.get("board") != BOOT.board:
        raise PrepareError("firmware manifest must be for ROCK 5B")
    for name in OUTPUTS:
        if manifest["files"].get(name) != artifact(firmware / name):
            raise PrepareError(f"modified firmware artifact: {name}")
    validate_payloads(firmware)
    assemble(BOOT, firmware, manifest, args.bundle.resolve(), args.output.absolute(),
             args.size_mib)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(required=True)
    build = sub.add_parser("prepare", help="build the ROCK 5B DDR/SPL/BL31/U-Boot chain")
    build.add_argument("--cache", type=Path, default=BASE / "source-cache")
    build.add_argument("--work", type=Path, default=BASE / "firmware-build")
    build.add_argument("--out", type=Path, default=BASE / "firmware")
    build.add_argument("--cross-compile", default="aarch64-linux-gnu-")
    build.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    build.set_defaults(func=prepare)
    image = sub.add_parser("sdcard", help="assemble a complete image as a regular file")
    image.add_argument("--firmware", type=Path, default=BASE / "firmware")
    image.add_argument("--bundle", type=Path, default=BASE / "handoff")
    image.add_argument("--output", type=Path, default=BASE / "a20os-rock5b-sdcard.img")
    image.add_argument("--size-mib", type=int, default=128)
    image.set_defaults(func=sdcard)
    args = parser.parse_args()
    try:
        args.func(args)
    except (PrepareError, OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"rock5b: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
