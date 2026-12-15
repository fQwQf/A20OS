#!/usr/bin/env python3
"""Stage official DXVK 2.4.1 Windows PE DLLs (x64 + x32) for A20OS Wine (x86_64 & aarch64)."""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import shutil
import struct
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
VERSION = "2.4.1"
URL = f"https://github.com/doitsujin/dxvk/releases/download/v{VERSION}/dxvk-{VERSION}.tar.gz"
SOURCE_SHA256 = "7b23db4e1386b5d9a3ec0d83daa8b06096b758639185c11a673373a5ae478d54"
ARCHS = ("x86_64", "aarch64")
DLL_NAMES = (
    "d3d8.dll",
    "d3d9.dll",
    "d3d10core.dll",
    "d3d11.dll",
    "dxgi.dll",
)


def digest_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_pe(path: Path, expected_arch: str) -> None:
    data = path.read_bytes()
    if len(data) < 128 or data[:2] != b"MZ":
        raise RuntimeError(f"invalid MZ header in {path}")
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if lfanew + 26 > len(data) or data[lfanew : lfanew + 4] != b"PE\x00\x00":
        raise RuntimeError(f"invalid PE signature in {path}")
    machine = struct.unpack_from("<H", data, lfanew + 4)[0]
    magic = struct.unpack_from("<H", data, lfanew + 24)[0]
    if expected_arch == "x64" and (machine != 0x8664 or magic != 0x020B):
        raise RuntimeError(f"expected PE32+ in {path}, got {machine:#x}/{magic:#x}")
    if expected_arch == "x32" and (machine != 0x014C or magic != 0x010B):
        raise RuntimeError(f"expected PE32 in {path}, got {machine:#x}/{magic:#x}")


def source_archive() -> Path:
    dest = ROOT / f"build/downloads/dxvk-{VERSION}.tar.gz"
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.exists():
        print(f"fetch_dxvk: downloading {URL}", flush=True)
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
            temporary = Path(tmp.name)
            try:
                req = urllib.request.Request(URL, headers={"User-Agent": "A20OS-builder/1.0"})
                with urllib.request.urlopen(req, timeout=180) as response:
                    shutil.copyfileobj(response, tmp)
                tmp.close()
                if digest_file(temporary) != SOURCE_SHA256:
                    raise RuntimeError("dxvk archive checksum mismatch")
                temporary.replace(dest)
            finally:
                temporary.unlink(missing_ok=True)
    if digest_file(dest) != SOURCE_SHA256:
        raise RuntimeError(f"dxvk archive checksum mismatch: {dest}")
    return dest


def verify_staging(staging: Path) -> dict[str, str]:
    digests: dict[str, str] = {}
    for sub in ("x64", "x32"):
        for dll in DLL_NAMES:
            p = staging / "usr/share/a20-dxvk" / sub / dll
            if not p.is_file():
                raise RuntimeError(f"missing staged DXVK DLL: {p}")
            verify_pe(p, sub)
            digests[f"{sub}/{dll}"] = digest_file(p)
    return digests


def stage(arch: str = "x86_64", force: bool = False, output_dir: Path | None = None) -> Path:
    if arch not in ARCHS:
        raise RuntimeError(f"unsupported arch for DXVK: {arch}")

    archive = source_archive()
    staging = (output_dir or ROOT / f"build/dxvk-staging-{arch}").resolve()
    staging.mkdir(parents=True, exist_ok=True)

    key = {
        "arch": arch,
        "version": VERSION,
        "source_sha256": SOURCE_SHA256,
        "dlls": list(DLL_NAMES),
    }

    lock_path = staging / ".dxvk.lock"
    with lock_path.open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        manifest_path = staging / "manifest.json"
        stamp_path = staging / ".dxvk-stage.stamp"

        if not force and manifest_path.exists() and stamp_path.exists():
            try:
                old = json.loads(manifest_path.read_text(encoding="utf-8"))
                digests = verify_staging(staging)
                if old.get("inputs") == key and old.get("dlls") == digests:
                    return stamp_path
            except Exception:
                pass

        out_base = staging / "usr/share/a20-dxvk"
        if out_base.exists():
            shutil.rmtree(out_base)
        for sub in ("x64", "x32"):
            (out_base / sub).mkdir(parents=True, exist_ok=True)

        prefix = f"dxvk-{VERSION}/"
        with tarfile.open(archive, "r:gz") as tf:
            for sub in ("x64", "x32"):
                for dll in DLL_NAMES:
                    member_name = f"{prefix}{sub}/{dll}"
                    member = tf.getmember(member_name)
                    src = tf.extractfile(member)
                    if src is None:
                        raise RuntimeError(f"unable to extract {member_name}")
                    dst = out_base / sub / dll
                    with src, dst.open("wb") as out_fh:
                        shutil.copyfileobj(src, out_fh)
                    dst.chmod(0o644)

        digests = verify_staging(staging)
        manifest = {"inputs": key, "dlls": digests}
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        stamp_path.write_text(f"{VERSION}:{arch}\n", encoding="utf-8")
        return stamp_path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--arch", default="x86_64", choices=ARCHS)
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--output-dir", type=Path, default=None)
    args = ap.parse_args()
    stamp = stage(arch=args.arch, force=args.force, output_dir=args.output_dir)
    print(stamp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
