#!/usr/bin/env python3
"""Package/image orchestration that used to live in tools/mk/targets-pkg.mk.

The Makefile owned three things that are not compilation: iterating the recipe
list, deciding which optional arguments mka20pkg/mkrootfs get, and sequencing
package -> repo -> image.  All of it is now here, so the make targets are one
line each and make is left with building.

Every value the makefile used to compute is still asked of make, never
re-derived here -- the same rule a20_make.query_make documents.  `--from-make`
prints them; the makefile passes them in.
"""

from __future__ import annotations

import argparse
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# pkg.py lives in tools/ while mkrootfs.py lives in tools/packaging/; relying on
# the caller's PYTHONPATH made `make image-world` fail from a clean shell.
sys.path.insert(0, str(Path(__file__).resolve().parent / "packaging"))
from mkrootfs import ELF_MACHINES, elf_machine

REPO = Path(__file__).resolve().parent.parent


def _media_ignore(src: Path, arch: str, dropped: list[str]):
    """copytree ignore callback dropping ELFs built for another architecture.

    Media is data, except the Mojang natives/: they are ELF, Mojang publishes
    them for x86_64 (arm64 on newer versions) and never for riscv64, and
    mkrootfs' overlay check would (rightly) refuse an image that ships them.
    Dropping them here keeps the data (jars, assets) -- which is
    arch-independent -- and turns a build failure into a log line.  With no
    known --arch nothing is filtered.
    """
    want = ELF_MACHINES.get(arch)
    if want is None:
        return None

    def ignore(directory: str, names: list[str]) -> list[str]:
        skip: list[str] = []
        for n in names:
            p = Path(directory) / n
            if p.is_symlink() or not p.is_file():
                continue
            machine = elf_machine(p)
            if machine is not None and machine != want:
                dropped.append(str(Path(directory).relative_to(src) / n))
                skip.append(n)
        return skip

    return ignore


_FORTIFY_CC = {
    "x86_64": "x86_64-linux-gnu-gcc",
    "aarch64": "aarch64-linux-gnu-gcc",
    "riscv64": "riscv64-linux-gnu-gcc",
    "loongarch64": "loongarch64-linux-gnu-gcc",
}


def _stage_fortify_shim(ov: Path, arch: str) -> None:
    """Build the glibc-fortify compat shim for this arch into the overlay.

    Only riscv64's libjnidispatch.so (JNA 5.17.0) imports __*_chk
    @GLIBC_2.27, which musl does not export; the first fortified call then
    jumps into the PLT lazy-binding stub and dies.  See tools/packaging/a20-fortify.c.
    The overlay copy is per-arch ELF, so it is compiled here rather than
    committed under packages/overlay/ (mkrootfs refuses a mismatched
    e_machine).
    """
    cc = _FORTIFY_CC.get(arch)
    if cc is None:
        return
    dst = ov / "usr" / "lib" / "a20"
    dst.mkdir(parents=True, exist_ok=True)
    out = dst / "liba20-fortify.so"
    run([cc, "-shared", "-fPIC", "-O2",
         "-Wl,--version-script=tools/packaging/a20-fortify.map",
         "-o", str(out), "tools/packaging/a20-fortify.c"])


def run(cmd: list[str], **kw) -> None:
    print(f"+ {shlex.join(cmd)}", flush=True)
    r = subprocess.run(cmd, cwd=REPO, check=False, **kw)
    if r.returncode != 0:
        raise SystemExit(r.returncode)


def recipes(a) -> list[str]:
    out = []
    for name in a.recipes.split():
        p = REPO / "packages" / "recipes" / f"{name}.toml"
        if not p.exists():
            raise SystemExit(f"[PKG] unknown recipe: {name}")
        out.append(str(p))
    return out


def cmd_pkg_key(a) -> int:
    """Local development signing key: generated here, never committed.

    The release key comes from a CI secret instead (docs/zh/packaging/repository.md).
    """
    key = REPO / a.sign_key
    if key.exists():
        return 0
    key.parent.mkdir(parents=True, exist_ok=True)
    run(["openssl", "genrsa", "-out", str(key), "2048"])
    run(["openssl", "rsa", "-in", str(key), "-pubout",
         "-out", str(REPO / a.keys_dir / a.key_name)])
    print(f"[PKG] generated development signing key: {a.sign_key}")
    return 0


def cmd_pkgs_check(a) -> int:
    """Validate recipes and artifact paths without writing packages."""
    for r in recipes(a):
        run([sys.executable, "tools/packaging/mka20pkg.py", r, "--arch", a.arch,
             "--variant", a.variant, "--kernel-build-dir", a.build_dir, "--check"])
    return 0


def cmd_pkgs(a) -> int:
    for r in recipes(a):
        cmd = [sys.executable, "tools/packaging/mka20pkg.py", r, "--arch", a.arch,
               "--variant", a.variant, "--kernel-build-dir", a.build_dir]
        if a.sign_key:
            cmd += ["--sign-key", str((REPO / a.sign_key).resolve()),
                    "--key-name", a.key_name]
        cmd += ["-o", a.out_dir]
        run(cmd)
    return 0


def cmd_pkg_repo(a) -> int:
    dest = Path(a.repo_dir) / a.arch
    dest.mkdir(parents=True, exist_ok=True)
    has_wine = "a20-wine" in a.recipes.split()
    wine_prefixes = ("a20-wine-", "a20-mesa-venus-", "a20-dxvk-", "a20-fex-wine-")
    if not has_wine:
        for stale in list(dest.glob("*.apk")):
            if stale.name.startswith(wine_prefixes):
                stale.unlink()
    for apk in sorted(Path(a.out_dir).glob("*.apk")):
        if not has_wine and apk.name.startswith(wine_prefixes):
            continue
        shutil.copy2(apk, dest)
    cmd = ["tools/packaging/mka20repo.sh"]
    if a.sign_key:
        cmd += ["--sign-key", a.sign_key, "--key-name", a.key_name]
    run(cmd + [str(dest)])
    return 0


def cmd_media_overlay(a) -> int:
    """Stage GUI media into a throwaway overlay that mkrootfs merges."""
    ov = Path(a.media_overlay)
    if ov.exists():
        shutil.rmtree(ov)
    (ov / a.media_dir.lstrip("/")).mkdir(parents=True, exist_ok=True)
    (ov / "root" / "Desktop").mkdir(parents=True, exist_ok=True)
    for m in a.media.split():
        src = Path(m)
        if not src.exists():
            raise SystemExit(f"[PKG] GUI_MEDIA not found: {m}")
        dst = ov / a.media_dir.lstrip("/") / src.name
        want = ELF_MACHINES.get(a.arch)
        dropped: list[str] = []
        if src.is_dir():
            shutil.copytree(src, dst, dirs_exist_ok=True,
                            ignore=_media_ignore(src, a.arch, dropped))
            # copytree materialises every directory it walks, so one whose
            # files were all dropped above survives as an empty husk.  Remove
            # it: an empty natives/ would let the guest launcher sail past its
            # own presence check and die later in dlopen with no explanation.
            for d in sorted(dst.rglob("*"), reverse=True):
                if d.is_dir() and not any(d.iterdir()):
                    d.rmdir()
        elif want is not None and elf_machine(src) not in (None, want):
            # A single-file media entry for another architecture: same rule as
            # a directory, just without the copytree traversal.
            dropped.append(src.name)
        else:
            shutil.copy2(src, dst)
        if dropped:
            shown = ", ".join(dropped[:3])
            if len(dropped) > 3:
                shown += f", ... ({len(dropped)} files)"
            print(f"[PKG] media: dropped {len(dropped)} ELF file(s) built for "
                  f"another architecture (target {a.arch or 'unspecified'}): "
                  f"{shown}", flush=True)
        print(f"[PKG] media: {m} -> {a.media_dir}/{src.name}")
    link = ov / "root" / "Desktop" / "a20-media"
    if link.is_symlink() or link.exists():
        link.unlink()
    link.symlink_to(a.media_dir)
    _stage_fortify_shim(ov, a.arch)
    return 0


def cmd_image_world(a, output=None, pass_fds=(), installed_packages=None) -> int:
    cmd = [sys.executable, "tools/packaging/mkrootfs.py", "--arch", a.arch,
           "--world", f"packages/world/{a.world}.world"]
    for addon in (a.world_addon.split() if getattr(a, "world_addon", "") else []):
        cmd += ["--world", addon]
    cmd += ["--repo", str((REPO / a.repo_dir).resolve())]
    from world_cache import world_overlays
    for overlay in world_overlays(REPO, a):
        cmd += ["--overlay", str(overlay)]
    if a.media:
        cmd += ["--overlay", str((REPO / a.media_overlay).resolve())]
    cmd += ["--keys-dir", a.keys_dir] if a.sign_key else ["--allow-untrusted"]
    if a.alpine == "0":
        cmd += ["--no-alpine"]
    if a.embedded_drivers:
        cmd += ["--embedded-drivers"]
    for pk in (a.ssh_pubkey.split() if a.ssh_pubkey else []):
        cmd += ["--ssh-pubkey", pk]
    for d in (a.drivers.split() if a.drivers else []):
        cmd += ["--driver", d]
    if hasattr(__import__("os"), "getuid") and __import__("os").getuid() != 0:
        cmd += ["--usermode"]
    # A world image is a deliverable root filesystem, not a crash-test
    # fixture: give it a journal so an unclean power-off replays instead of
    # leaving the distro to orphan recovery (which can refuse to mount).
    if installed_packages is not None:
        cmd += ["--installed-packages", str(installed_packages)]
    cmd += ["--journal"]
    cmd += ["--output", str(output or f"{a.image_dir}/{a.world}-{a.arch}.img"),
            "--size-mb", a.size_mb]
    run(cmd, pass_fds=pass_fds)
    return 0


def cached_base(a, on_build_selection=None):
    from world_cache import acquire_base, image_key

    def key():
        if a.sign_key:
            cmd_pkg_key(a)
        return image_key(REPO, a)

    def prepare():
        if a.sign_key:
            cmd_pkg_key(a)
        cmd_pkgs(a)
        cmd_pkg_repo(a)
        if a.media:
            cmd_media_overlay(a)

    def build(output, lock_fd):
        if not a.publish_repo:
            prepare()
        with tempfile.TemporaryDirectory(dir=output.parent) as work:
            selection = Path(work)/'installed.json'
            cmd_image_world(a, output, (lock_fd,), selection)
            installed = json.loads(selection.read_bytes())
            if on_build_selection is not None:
                on_build_selection(installed)
            return installed

    try:
        return acquire_base(REPO/'build/cache/world-images', key, build,
                            int(a.size_mb) << 20, a.cache_max_mib << 20, a.cache_max_images,
                            REPO/'build/tmp/world-run', prepare if a.publish_repo else None,
                            retain_allowed=not getattr(a, 'no_base_cache', False))
    except (ValueError, OSError) as error:
        raise SystemExit(f'[world-cache] {error}') from error


def cmd_cached_image(a, finish):
    output = Path(a.image_dir) / f'{a.world}-{a.arch}.img'
    output.parent.mkdir(parents=True, exist_ok=True)
    with cached_base(a) as base, tempfile.TemporaryDirectory(dir=output.parent) as work:
        image = Path(work)/output.name
        image.touch()  # writable with the caller's umask, independent of the base
        fd = base.fileno()
        run(['cp', '--reflink=auto', '--sparse=always', f'/proc/self/fd/{fd}', str(image)],
            pass_fds=(fd,))
        if finish:
            run([str(image) if arg == '@WORLD_IMAGE@' else arg for arg in finish])
        image.replace(output)
    print(f'[world-cache] exported {output}')
    return 0


def cmd_cached_run(a, qemu):
    with cached_base(a) as base:
        fd = base.fileno()
        os.set_inheritable(fd, True)
        if base.writable():
            # An explicit file node opens the anonymous disk read-write immediately.
            # The legacy -drive interface also probes with O_RDONLY on the fdset.
            drive = ['-blockdev', 'driver=file,filename=/dev/fdset/900,node-name=worldfile,read-only=off',
                     '-blockdev', 'driver=raw,file=worldfile,node-name=xworld,read-only=off']
        else:
            filename = str(base.name).replace(',', ',,')
            drive = ['-drive', f'file={filename},if=none,format=raw,snapshot=on,id=xworld']
        index = qemu.index('@WORLD_DRIVE@')
        qemu[index:index + 1] = drive
        os.execvp(qemu[0], [*qemu, '-add-fd', f'fd={fd},set=900,opaque=world-cache-lease'])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("command",
                    choices=["pkg-key", "pkgs-check", "pkgs", "pkg-repo",
                             "media-overlay", "image-world", "cached-run", "cached-image", "dev-uefi"])
    # Values the Makefile owns; passed in rather than re-derived.
    for f, d in (("recipes", "space-separated recipe names"),
                 ("arch", "target arch"), ("variant", "user build variant"),
                 ("build-dir", "kernel build dir"), ("out-dir", "package out dir"),
                 ("repo-dir", "local repo dir"), ("image-dir", "image out dir"),
                 ("keys-dir", "key dir"), ("sign-key", "signing key path"),
                 ("key-name", "public key name"), ("world", "world name"),
                 ("world-addon", "space-separated extra world addon files"),
                 ("size-mb", "image size in MiB"), ("alpine", "1 or 0"),
                 ("media", "GUI_MEDIA paths"), ("media-dir", "media dir in image"),
                 ("media-overlay", "media overlay dir"),
                 ("extra-overlay", "space-separated extra overlay dirs"),
                 ("drivers", "space-separated .a20drv paths for /lib/drivers"),
                 ("ssh-pubkey", "space-separated public key files")):
        ap.add_argument(f"--{f}", default="")
    ap.add_argument("--embedded-drivers", action="store_true",
                    help="omit the separate runtime DriverStore package")
    ap.add_argument("--publish-repo", action="store_true")
    ap.add_argument("--cache-max-mib", type=int)
    ap.add_argument("--cache-max-images", type=int)
    ap.add_argument("--split", action="store_true")
    ap.add_argument("--dev-dir", type=Path)
    ap.add_argument("--output", type=Path, help="publish a complete incremental UEFI disk")
    ap.add_argument("--board-manifest-output", type=Path)
    ap.add_argument("--efi", type=Path)
    ap.add_argument("--fat-root", type=Path)
    ap.add_argument("--with-world", action="store_true")
    ap.add_argument("--no-base-cache", action="store_true")
    ap.add_argument("--prebuilt", type=Path)
    ap.add_argument("--log-mb", type=int, default=0)
    ap.add_argument("--log-session", type=int, default=1)
    ap.add_argument("--data-input", type=Path, action="append", default=[])
    args = sys.argv[1:]
    qemu = []
    if "--" in args:
        cut = args.index("--")
        args, qemu = args[:cut], args[cut + 1:]
    a = ap.parse_args(args)
    if a.command == "dev-uefi":
        sys.path.insert(0, str(REPO/"tools/boot"))
        from dev_uefi import build_media
        from world_cache import image_key
        try:
            return build_media(a, qemu, cached_base, image_key)
        except (ValueError, OSError, subprocess.CalledProcessError) as exc:
            raise SystemExit(f"[dev-media] {exc}") from exc
    if a.command in ("cached-image", "cached-run"):
        if a.cache_max_mib is None or a.cache_max_images is None:
            ap.error("cached image operations need both cache limits")
        if a.command == "cached-image":
            return cmd_cached_image(a, qemu)
        if not qemu:
            ap.error("cached-run needs a QEMU command after --")
        return cmd_cached_run(a, qemu)
    if qemu:
        ap.error("unexpected command after --")
    # Root detection: a leading 0 means "we are root", so usermode is off.
    if a.alpine == "":
        a.alpine = "0" if os.getuid() == 0 else "1"
    return {
        "pkg-key": cmd_pkg_key, "pkgs-check": cmd_pkgs_check, "pkgs": cmd_pkgs,
        "pkg-repo": cmd_pkg_repo, "media-overlay": cmd_media_overlay,
        "image-world": cmd_image_world,
    }[a.command](a)


if __name__ == "__main__":
    raise SystemExit(main())
