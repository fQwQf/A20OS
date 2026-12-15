#!/usr/bin/env python3
"""Package an .a20drv driver module into an A20OS apk (v2) package."""

from __future__ import annotations

import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


A20_DRIVER_MAGIC = 0x41323044
A20_DRIVER_VERSION = 2
SUPPORTED_ABIS = {14, 0x00010001, 0x00020001}


def read_a20drv_descriptor(mod_path: Path, objcopy: str) -> tuple[str, int, int]:
    with tempfile.TemporaryDirectory() as td:
        sec_bin = Path(td) / "desc.bin"
        subprocess.run(
            [
                objcopy,
                "-O",
                "binary",
                "--only-section=.a20drv",
                str(mod_path),
                str(sec_bin),
            ],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        raw = sec_bin.read_bytes()
        if len(raw) != 112:
            raise ValueError(f"{mod_path}: invalid .a20drv section size {len(raw)}")
        magic, version, placement, dtype, name_raw, abi = struct.unpack(
            "<IIII32sI", raw[:52]
        )
        if magic != A20_DRIVER_MAGIC or version != A20_DRIVER_VERSION:
            raise ValueError(f"{mod_path}: invalid .a20drv magic/version")
        if abi not in SUPPORTED_ABIS:
            raise ValueError(f"{mod_path}: unsupported .a20drv ABI 0x{abi:x}")
        name = name_raw.split(b"\x00", 1)[0].decode("ascii", errors="strict")
        if not name:
            raise ValueError(f"{mod_path}: empty driver name")
        return name, placement, dtype


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("module", help="path to <name>.a20drv")
    ap.add_argument("--arch", required=True)
    ap.add_argument("--version", default="1.0.0")
    ap.add_argument("--release", type=int, default=0)
    ap.add_argument("--outdir", default="")
    ap.add_argument("--objcopy", default="")
    ap.add_argument("--sign-key", default="")
    args = ap.parse_args()

    mod_path = Path(args.module).resolve()
    if not mod_path.is_file():
        print(f"error: module not found: {mod_path}", file=sys.stderr)
        return 1

    objcopy = args.objcopy or (
        "aarch64-linux-gnu-objcopy"
        if args.arch == "aarch64" and shutil.which("aarch64-linux-gnu-objcopy")
        else "objcopy"
    )
    drv_name, placement, dtype = read_a20drv_descriptor(mod_path, objcopy)
    repo_root = Path(__file__).resolve().parents[2]
    outdir = Path(args.outdir) if args.outdir else (repo_root / "build" / "packages" / args.arch)
    outdir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory() as td:
        recipe = Path(td) / "driver-pkg.toml"
        recipe.write_text(
            f'[package]\n'
            f'name = "a20-drv-{drv_name}"\n'
            f'version = "{args.version}"\n'
            f'release = {args.release}\n'
            f'description = "A20OS loadable driver module {drv_name} (placement={placement} type={dtype})"\n'
            f'license = "Apache-2.0"\n\n'
            f'[[files]]\n'
            f'src = "{mod_path}"\n'
            f'dest = "/lib/drivers/{drv_name}.a20drv"\n'
            f'mode = "0644"\n',
            encoding="utf-8",
        )
        cmd = [
            sys.executable,
            str(repo_root / "tools/packaging/mka20pkg.py"),
            "--arch",
            args.arch,
            "--outdir",
            str(outdir),
            str(recipe),
        ]
        if args.sign_key:
            cmd.extend(["--sign-key", args.sign_key])
        subprocess.run(cmd, check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
