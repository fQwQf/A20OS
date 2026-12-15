#!/usr/bin/env python3
"""Stage official FEX-Emu ARM64EC & WoW64 PE DLLs for A20OS aarch64 Wine.

Fetches the official FEX-Emu Ubuntu PPA `fex-emu-wine` package, verifies its
SHA-256 digest, and stages ONLY the self-contained Windows PE DLLs
(`libarm64ecfex.dll` and `libwow64fex.dll`) into `/usr/lib/wine/aarch64-windows/`.
The optional glibc-linked `aarch64-unix/*.so` helpers are intentionally omitted
so the package carries zero glibc dependency on musl (FEX checks
`FEX::Windows::UnixLib::Available()` at runtime and runs cleanly without them).

Upstream source: https://github.com/FEX-Emu/FEX (MIT license).
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
VERSION = "2612.1"
DEB_NAME = f"fex-emu-wine_{VERSION}-1~n_arm64.deb"
URL = f"https://ppa.launchpadcontent.net/fex-emu/fex/ubuntu/pool/main/f/fex-emu-wine/{DEB_NAME}"
SOURCE_SHA256 = "316b86d2d02f517759a1ac8b12092933bd5f9281a9b0cfb5a730ad121d1e31e2"

EXPECTED_DLLS = {
    "libarm64ecfex.dll": 0x8664,  # ARM64EC PE32+ (AMD64 machine type)
    "libwow64fex.dll": 0xAA64,    # ARM64 PE32+ (WoW64 x86-32 emulator)
}


def digest_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_pe64(path: Path, expected_machine: int) -> None:
    data = path.read_bytes()
    if len(data) < 128 or data[:2] != b"MZ":
        raise RuntimeError(f"invalid MZ header in {path}")
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if lfanew + 26 > len(data) or data[lfanew : lfanew + 4] != b"PE\x00\x00":
        raise RuntimeError(f"invalid PE signature in {path}")
    machine = struct.unpack_from("<H", data, lfanew + 4)[0]
    magic = struct.unpack_from("<H", data, lfanew + 24)[0]
    if machine != expected_machine or magic != 0x020B:
        raise RuntimeError(
            f"unexpected PE header in {path}: machine={machine:#x} (want {expected_machine:#x}), magic={magic:#x}"
        )


def source_archive() -> Path:
    dest = ROOT / f"build/downloads/{DEB_NAME}"
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.exists():
        print(f"fetch_fex: downloading {URL}", flush=True)
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
            temporary = Path(tmp.name)
            try:
                req = urllib.request.Request(URL, headers={"User-Agent": "A20OS-builder/1.0"})
                with urllib.request.urlopen(req, timeout=180) as response:
                    shutil.copyfileobj(response, tmp)
                tmp.close()
                if digest_file(temporary) != SOURCE_SHA256:
                    raise RuntimeError("fex-emu-wine deb checksum mismatch")
                temporary.replace(dest)
            finally:
                temporary.unlink(missing_ok=True)
    if digest_file(dest) != SOURCE_SHA256:
        raise RuntimeError(f"fex-emu-wine deb checksum mismatch: {dest}")
    return dest


def verify_staging(staging: Path) -> dict[str, str]:
    digests: dict[str, str] = {}
    for dll, expected_machine in EXPECTED_DLLS.items():
        p = staging / "usr/lib/wine/aarch64-windows" / dll
        if not p.is_file():
            raise RuntimeError(f"missing staged FEX DLL: {p}")
        verify_pe64(p, expected_machine)
        digests[dll] = digest_file(p)
    return digests


def stage(arch: str = "aarch64", force: bool = False, output_dir: Path | None = None) -> Path:
    if arch != "aarch64":
        raise RuntimeError(f"FEX-Emu Wine DLLs are only applicable to aarch64, not {arch}")

    archive = source_archive()
    staging = (output_dir or ROOT / f"build/fex-wine-staging-{arch}").resolve()
    staging.mkdir(parents=True, exist_ok=True)

    key = {
        "arch": arch,
        "version": VERSION,
        "source_sha256": SOURCE_SHA256,
        "dlls": sorted(EXPECTED_DLLS),
    }

    lock_path = staging / ".fex.lock"
    with lock_path.open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        manifest_path = staging / "manifest.json"
        stamp_path = staging / ".fex-stage.stamp"

        if not force and manifest_path.exists() and stamp_path.exists():
            try:
                old = json.loads(manifest_path.read_text(encoding="utf-8"))
                digests = verify_staging(staging)
                if old.get("inputs") == key and old.get("dlls") == digests:
                    return stamp_path
            except Exception:
                pass

        with tempfile.TemporaryDirectory(prefix="fex-extract-") as td_str:
            td = Path(td_str)
            subprocess.run(["ar", "x", str(archive)], cwd=td, check=True)
            data_tar = next(td.glob("data.tar.*"), None)
            if data_tar is None:
                raise RuntimeError(f"missing data.tar.* inside {archive}")
            subprocess.run(["tar", "-xf", str(data_tar)], cwd=td, check=True)

            out_win = staging / "usr/lib/wine/aarch64-windows"
            out_doc = staging / "usr/share/doc/a20-fex-wine"
            if (staging / "usr").exists():
                shutil.rmtree(staging / "usr")
            out_win.mkdir(parents=True, exist_ok=True)
            out_doc.mkdir(parents=True, exist_ok=True)

            for dll in EXPECTED_DLLS:
                src = td / "usr/lib/wine/aarch64-windows" / dll
                if not src.is_file():
                    raise RuntimeError(f"missing {dll} inside {archive}")
                dst = out_win / dll
                shutil.copy2(src, dst)
                dst.chmod(0o644)

            copyright_src = td / "usr/share/doc/fex-emu-wine/copyright"
            if copyright_src.is_file():
                dst = out_doc / "copyright"
                shutil.copy2(copyright_src, dst)
                dst.chmod(0o644)

        digests = verify_staging(staging)
        manifest = {"inputs": key, "dlls": digests}
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        stamp_path.write_text(f"{VERSION}:{arch}\n", encoding="utf-8")
        return stamp_path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--arch", default="aarch64", choices=["aarch64"])
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--output-dir", type=Path, default=None)
    args = ap.parse_args()
    stamp = stage(arch=args.arch, force=args.force, output_dir=args.output_dir)
    print(stamp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
