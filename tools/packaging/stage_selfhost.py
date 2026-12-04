#!/usr/bin/env python3
"""Stage build/overlay-selfhost-x86_64/ for the A20OS x86_64 selfhost world."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
RUST_CACHE = REPO / "build" / "cache" / "rust-1.96.0"
RUSTC_TAR = RUST_CACHE / "rustc-1.96.0-x86_64-unknown-linux-musl.tar.xz"
STD_TAR = RUST_CACHE / "rust-std-1.96.0-x86_64-unknown-none.tar.xz"
OUT = REPO / "build" / "overlay-selfhost-x86_64"

CROSS_TOOLS = (
    "gcc", "g++", "ld", "ar", "objcopy", "objdump",
    "readelf", "nm", "strip", "as", "ranlib", "size",
)

RUSTC_SKIP_PREFIXES = (
    "share/doc/",
    "share/man/",
    "bin/rustdoc",
    "bin/rust-gdb",
    "bin/rust-lldb",
    "lib/rustlib/x86_64-unknown-linux-musl/bin/wasm-component-ld",
    "lib/rustlib/x86_64-unknown-linux-musl/bin/gcc-ld/wasm-ld",
    "lib/rustlib/x86_64-unknown-linux-musl/bin/gcc-ld/ld64.lld",
)


def extract_stripped_tar(tar_path: Path, strip_prefix: str, dest_dir: Path,
                         skip_prefixes: tuple[str, ...] = ()) -> int:
    count = 0
    dest_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, "r:xz") as tf:
        for member in tf.getmembers():
            if not member.name.startswith(strip_prefix):
                continue
            rel = member.name[len(strip_prefix):].lstrip("/")
            if not rel:
                continue
            if any(rel == s or rel.startswith(s) for s in skip_prefixes):
                continue
            target = dest_dir / rel
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            if member.issym():
                if target.is_symlink() or target.exists():
                    target.unlink()
                target.symlink_to(member.linkname)
            elif member.islnk():
                if not member.linkname.startswith(strip_prefix):
                    continue
                link_rel = member.linkname[len(strip_prefix):].lstrip("/")
                link_src = dest_dir / link_rel
                if target.is_symlink() or target.exists():
                    target.unlink()
                if link_src.exists():
                    os.link(link_src, target)
            elif member.isfile():
                src_f = tf.extractfile(member)
                if src_f is None:
                    continue
                with src_f, target.open("wb") as out_f:
                    shutil.copyfileobj(src_f, out_f, length=256 * 1024)
                mode = 0o755 if (member.mode & 0o111) else 0o644
                os.chmod(target, mode)
            count += 1
    return count


def stage_cross_symlinks(bin_dir: Path) -> None:
    bin_dir.mkdir(parents=True, exist_ok=True)
    for tool in CROSS_TOOLS:
        link = bin_dir / f"x86_64-linux-gnu-{tool}"
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(f"/usr/bin/{tool}")


def stage_source_tree(src_dst: Path) -> int:
    raw = subprocess.check_output(
        ["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
        cwd=REPO,
    )
    entries = [p.decode("utf-8") for p in raw.split(b"\0") if p]
    copied = 0
    for rel in entries:
        if (rel.startswith("build/") or rel.startswith(".kernel-build/") or
                rel.startswith("user/build/") or rel == ".git" or
                rel.startswith(".git/")):
            continue
        src = REPO / rel
        if not src.exists() and not src.is_symlink():
            continue
        if src.is_dir() and not src.is_symlink():
            # Skip unexpanded gitlink submodule dirs cleanly if any
            continue
        dst = src_dst / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if src.is_symlink():
            if dst.is_symlink() or dst.exists():
                dst.unlink()
            dst.symlink_to(os.readlink(src))
        else:
            shutil.copy2(src, dst)
        copied += 1
    return copied


def stage_user_tools(bin_dir: Path) -> None:
    bin_dir.mkdir(parents=True, exist_ok=True)
    for name in ("kexec", "svcctl"):
        src = REPO / "build" / "user" / "x86_64" / name
        if not src.is_file():
            raise FileNotFoundError(f"stage_selfhost: missing rebuilt user tool {src}")
        dst = bin_dir / name
        shutil.copy2(src, dst)
        os.chmod(dst, 0o755)


def dir_size_bytes(path: Path) -> int:
    total = 0
    for root, _, files in os.walk(path):
        for fn in files:
            p = Path(root) / fn
            if not p.is_symlink():
                total += p.stat().st_size
    return total


def stage_bare_git_repo(src_tree: Path, bare_dst: Path) -> int:
    if bare_dst.exists():
        shutil.rmtree(bare_dst)
    bare_dst.parent.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.update({
        "GIT_AUTHOR_NAME": "A20OS",
        "GIT_AUTHOR_EMAIL": "a20os@local",
        "GIT_COMMITTER_NAME": "A20OS",
        "GIT_COMMITTER_EMAIL": "a20os@local",
    })
    with tempfile.TemporaryDirectory(prefix="a20os-git-stage-") as tmp:
        work = Path(tmp) / "repo"
        shutil.copytree(src_tree, work, symlinks=True)
        subprocess.run(["git", "init", "-q", "-b", "main"], cwd=work, check=True, env=env)
        subprocess.run(["git", "add", "-A"], cwd=work, check=True, env=env)
        subprocess.run(
            ["git", "commit", "-q", "-m", "A20OS selfhost source snapshot"],
            cwd=work, check=True, env=env,
        )
        subprocess.run(
            ["git", "clone", "-q", "--bare", str(work), str(bare_dst)],
            check=True, env=env,
        )
        subprocess.run(
            ["git", "-C", str(bare_dst), "gc", "-q", "--prune=now"],
            check=True, env=env,
        )
        subprocess.run(
            ["git", "-C", str(bare_dst), "update-server-info"],
            check=True, env=env,
        )
    return dir_size_bytes(bare_dst)


def main() -> int:
    for p in (RUSTC_TAR, STD_TAR):
        if not p.is_file():
            print(
                f"stage_selfhost: missing cached tarball {p}\n"
                f"  download from https://static.rust-lang.org/dist/{p.name}",
                file=sys.stderr,
            )
            return 1

    if OUT.exists():
        shutil.rmtree(OUT)
    OUT.mkdir(parents=True)

    stage_cross_symlinks(OUT / "usr" / "local" / "bin")
    stage_user_tools(OUT / "usr" / "local" / "bin")
    n_rustc = extract_stripped_tar(
        RUSTC_TAR,
        "rustc-1.96.0-x86_64-unknown-linux-musl/rustc/",
        OUT / "usr" / "local",
        skip_prefixes=RUSTC_SKIP_PREFIXES,
    )
    n_std = extract_stripped_tar(
        STD_TAR,
        "rust-std-1.96.0-x86_64-unknown-none/rust-std-x86_64-unknown-none/lib/rustlib/x86_64-unknown-none/",
        OUT / "usr" / "local" / "lib" / "rustlib" / "x86_64-unknown-none",
    )
    n_src = stage_source_tree(OUT / "src" / "a20os")
    git_bytes = stage_bare_git_repo(OUT / "src" / "a20os", OUT / "srv" / "a20os.git")
    print(
        f"stage_selfhost: staged {OUT} "
        f"(rustc={n_rustc} entries, rust-std={n_std} entries, src={n_src} files, "
        f"git_bare={git_bytes // (1024 * 1024)} MiB)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
