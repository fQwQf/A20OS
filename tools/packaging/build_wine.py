#!/usr/bin/env python3
"""Build Wine 10.19 for x86_64 (WoW64) and aarch64 (ARM64EC + AArch64 + WoW64).

- x86_64: built natively against Alpine 3.23 (`--enable-win64 --enable-archs=x86_64,i386`)
  inside an Alpine 3.23 container or bubblewrap chroot.
- aarch64: built with `--enable-archs=arm64ec,aarch64,i386` using official upstream
  `llvm-mingw` (for ARM64EC, AArch64, and i386 PE DLLs ready for FEX-Emu) and
  `clang --target=aarch64-alpine-linux-musl` against an `apk.static --arch aarch64`
  Alpine 3.23 musl sysroot.

All container / build steps cap parallelism to <= 50% host CPU (`--cpus` / `-j`)
by default.
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
VERSION = "10.19"
URL = f"https://dl.winehq.org/wine/source/10.x/wine-{VERSION}.tar.xz"
# Alpine 3.23-stable community/wine/APKBUILD
SOURCE_SHA512 = (
    "c927744c115ea8d9dd6eba97598721bc70beead63739bfbef913b7a86db2886"
    "3c92f18d197a9cfe5e542695aa87e6c634083997710b23b6fa3c3eaea1c271d9a"
)
ALPINE_IMAGE = os.environ.get(
    "A20_WINE_IMAGE",
    "alpine:3.23@sha256:85fe1e81d6758c208f3e1eed4338a1997e19d4be002d4dd32d3100c9a8c010a0",
)
DEBIAN_CROSS_IMAGE = os.environ.get(
    "A20_WINE_CROSS_IMAGE",
    "docker.io/library/debian:trixie-slim",
)
ALPINE_MIRROR = os.environ.get("ALPINE_MIRROR", "https://mirrors.ustc.edu.cn/alpine")

LLVM_MINGW_TAG = "20261202"
LLVM_MINGW_NAME = f"llvm-mingw-{LLVM_MINGW_TAG}-ucrt-ubuntu-22.04-x86_64"
LLVM_MINGW_URL = (
    f"https://github.com/mstorsjo/llvm-mingw/releases/download/"
    f"{LLVM_MINGW_TAG}/{LLVM_MINGW_NAME}.tar.xz"
)
LLVM_MINGW_SHA256 = "a6e2251b0e80035795726afe6b8f5be7c095826ff28434188ce18c4b82f0802b"

PLATFORMS = {"x86_64": "linux/amd64", "aarch64": "linux/arm64"}
MACHINES = {"x86_64": 62, "aarch64": 183}

PROBE_SRC = ROOT / "packages/wine/tests/win64_console_probe.c"
PATCH_COMMON_DIR = ROOT / "packages/patches/wine/common"
PATCH_WOW64_DIR = ROOT / "packages/patches/wine/wow64"
PATCH_ARM64EC_DIR = ROOT / "packages/patches/wine/arm64ec"

TARGET_LIB_DEPS = (
    "musl-dev",
    "libgcc",
    "libstdc++",
    "linux-headers",
    "gnutls-dev",
    "freetype-dev",
    "fontconfig-dev",
    "libx11-dev",
    "libxext-dev",
    "libxi-dev",
    "libxrandr-dev",
    "libxcursor-dev",
    "libxrender-dev",
    "libxfixes-dev",
    "libxinerama-dev",
    "libxcomposite-dev",
    "libxxf86vm-dev",
    "mesa-dev",
    "alsa-lib-dev",
    "pulseaudio-dev",
    "dbus-dev",
    "vulkan-loader-dev",
    "wayland-dev",
    "libxkbcommon-dev",
    "sdl2-dev",
    "eudev-dev",
    "libusb-dev",
    "ncurses-dev",
    "gstreamer-dev",
    "gst-plugins-base-dev",
    "faudio-dev",
)

COMMON_BUILD_DEPS = (
    "build-base",
    "pkgconf",
    "autoconf",
    "automake",
    "bison",
    "flex-dev",
    "xz",
    "perl",
    "clang21",
    "lld21",
    "mingw-w64-gcc",
    "mingw-w64-binutils",
) + TARGET_LIB_DEPS

WOW64_EXTRA_DEPS = ("i686-mingw-w64-gcc",)


def default_jobs() -> int:
    # Respect <= 50% host CPU budget by default (capped at 8).
    return max(1, min((os.cpu_count() or 4) // 2, 8))


def digest_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def digest_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def collect_patches(mode: str) -> list[Path]:
    patches: list[Path] = []
    if PATCH_COMMON_DIR.is_dir():
        patches.extend(sorted(PATCH_COMMON_DIR.glob("*.patch")))
    if mode in ("wow64", "arm64ec") and PATCH_WOW64_DIR.is_dir():
        patches.extend(sorted(PATCH_WOW64_DIR.glob("*.patch")))
    if mode == "arm64ec" and PATCH_ARM64EC_DIR.is_dir():
        patches.extend(sorted(PATCH_ARM64EC_DIR.glob("*.patch")))
    return patches


def patches_digest(patches: list[Path]) -> str:
    h = hashlib.sha256()
    for p in patches:
        h.update(p.name.encode("utf-8"))
        h.update(b"\0")
        h.update(p.read_bytes())
        h.update(b"\0")
    return h.hexdigest()


def source_archive() -> Path:
    dest = ROOT / f"build/downloads/wine-{VERSION}.tar.xz"
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.exists():
        print(f"build_wine: downloading {URL}", flush=True)
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
            temporary = Path(tmp.name)
            try:
                with urllib.request.urlopen(URL, timeout=180) as response:
                    shutil.copyfileobj(response, tmp)
                tmp.close()
                h = hashlib.sha512()
                with temporary.open("rb") as fh:
                    for chunk in iter(lambda: fh.read(1024 * 1024), b""):
                        h.update(chunk)
                if h.hexdigest() != SOURCE_SHA512:
                    raise RuntimeError("wine source checksum mismatch")
                temporary.replace(dest)
            finally:
                temporary.unlink(missing_ok=True)
    h = hashlib.sha512()
    with dest.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    if h.hexdigest() != SOURCE_SHA512:
        raise RuntimeError(f"wine source checksum mismatch: {dest}")
    return dest


def _extract_tar_safe(tf: tarfile.TarFile, dest: Path, label: str) -> None:
    """Extract a checksum-verified tar archive on Python 3.11.0+."""
    if hasattr(tarfile, "tar_filter"):
        tf.extractall(dest, filter="tar")
        return
    dest_root = os.path.realpath(dest)
    members = tf.getmembers()
    for member in members:
        if member.isdev() or os.path.isabs(member.name):
            raise RuntimeError(f"unsafe archive entry in {label}: {member.name}")
        target = os.path.realpath(os.path.join(dest_root, member.name))
        if os.path.commonpath([target, dest_root]) != dest_root:
            raise RuntimeError(f"unsafe archive entry in {label}: {member.name}")
        if member.issym() or member.islnk():
            if os.path.isabs(member.linkname) or target == dest_root:
                raise RuntimeError(
                    f"unsafe archive link in {label}: {member.name} -> {member.linkname}"
                )
            if member.issym():
                link_dir = os.path.dirname(member.name.rstrip("/" + os.sep))
                link_target = os.path.realpath(
                    os.path.join(dest_root, link_dir, member.linkname)
                )
            else:
                link_target = os.path.realpath(
                    os.path.join(dest_root, member.linkname)
                )
            if os.path.commonpath([link_target, dest_root]) != dest_root:
                raise RuntimeError(
                    f"unsafe archive link in {label}: {member.name} -> {member.linkname}"
                )
        if member.mode is not None:
            member.mode &= 0o755
    tf.extractall(dest, members=members)


def ensure_llvm_mingw() -> Path:
    dest_arc = ROOT / f"build/downloads/{LLVM_MINGW_NAME}.tar.xz"
    dest_arc.parent.mkdir(parents=True, exist_ok=True)
    if not dest_arc.exists():
        print(f"build_wine: downloading {LLVM_MINGW_URL}", flush=True)
        with tempfile.NamedTemporaryFile(dir=dest_arc.parent, delete=False) as tmp:
            temporary = Path(tmp.name)
            try:
                req = urllib.request.Request(LLVM_MINGW_URL, headers={"User-Agent": "A20OS-builder/1.0"})
                with urllib.request.urlopen(req, timeout=300) as response:
                    shutil.copyfileobj(response, tmp)
                tmp.close()
                if digest_file(temporary) != LLVM_MINGW_SHA256:
                    raise RuntimeError("llvm-mingw checksum mismatch")
                temporary.replace(dest_arc)
            finally:
                temporary.unlink(missing_ok=True)
    if digest_file(dest_arc) != LLVM_MINGW_SHA256:
        raise RuntimeError(f"llvm-mingw checksum mismatch: {dest_arc}")

    extracted = ROOT / "build/tools" / LLVM_MINGW_NAME
    marker = extracted / ".extracted.sha256"
    if marker.is_file() and marker.read_text(encoding="utf-8").strip() == LLVM_MINGW_SHA256:
        return extracted
    shutil.rmtree(extracted, ignore_errors=True)
    extracted.parent.mkdir(parents=True, exist_ok=True)
    print(f"build_wine: extracting {dest_arc.name}...", flush=True)
    with tarfile.open(dest_arc, "r:xz") as tf:
        _extract_tar_safe(tf, extracted.parent, dest_arc.name)
    marker.write_text(LLVM_MINGW_SHA256 + "\n", encoding="utf-8")
    return extracted


def prepare_alpine_sysroot(arch: str, dest: Path, deps: tuple[str, ...], apk_cache: Path, log) -> None:
    deps_sig = digest_bytes("\n".join(sorted(deps)).encode("utf-8"))
    marker = dest / ".sysroot-deps.sha256"
    if marker.is_file() and marker.read_text(encoding="utf-8").strip() == deps_sig:
        return

    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from mkrootfs import ensure_alpine_keys

    keys = ROOT / "build/cache/alpine-keys"
    ensure_alpine_keys(ALPINE_MIRROR, keys)
    apk = subprocess.check_output(
        [str(Path(__file__).with_name("ensure-apk-static.sh"))], text=True
    ).strip().splitlines()[-1]
    shutil.rmtree(dest, ignore_errors=True)
    dest.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            apk, "--arch", arch, "--root", str(dest), "--initdb", "--usermode",
            "--no-scripts", "--keys-dir", str(keys), "--cache-dir", str(apk_cache),
            "--cache-packages", "-X", ALPINE_MIRROR + "/v3.23/main",
            "-X", ALPINE_MIRROR + "/v3.23/community", "add", "alpine-base", *deps,
        ],
        stdout=log, stderr=subprocess.STDOUT, check=True,
    )
    marker.write_text(deps_sig + "\n", encoding="utf-8")


def compile_script_x86_64(mode: str, jobs: int) -> str:
    mode_flags = (
        "--enable-win64 --enable-archs=x86_64,i386"
        if mode == "wow64"
        else "--enable-win64"
    )
    extra_strip = ""
    if mode == "wow64":
        extra_strip = (
            'find /out/usr/lib/wine/i386-windows -maxdepth 1 -type f -name "*.dll" '
            '-exec i686-w64-mingw32-strip --strip-unneeded {} + || true\n'
        )
    extra_strip += (
        'if [ -e /out/usr/bin/wine ] && [ ! -e /out/usr/bin/wine64 ]; then\n'
        '    ln -sf wine /out/usr/bin/wine64\n'
        'elif [ -e /out/usr/bin/wine64 ] && [ ! -e /out/usr/bin/wine ]; then\n'
        '    ln -sf wine64 /out/usr/bin/wine\n'
        'fi\n'
        'if [ -e /out/usr/bin/wine-preloader ] && [ ! -e /out/usr/bin/wine64-preloader ]; then\n'
        '    ln -sf wine-preloader /out/usr/bin/wine64-preloader\n'
        'elif [ -e /out/usr/bin/wine64-preloader ] && [ ! -e /out/usr/bin/wine-preloader ]; then\n'
        '    ln -sf wine64-preloader /out/usr/bin/wine-preloader\n'
        'fi\n'
    )
    return f"""set -eu
rm -rf /build/wine-{VERSION}
mkdir -p /build /out
tar -xJf /input/wine-{VERSION}.tar.xz -C /build
cd /build/wine-{VERSION}
if [ -d /input/patches ]; then
    for p in /input/patches/*.patch; do
        [ -e "$p" ] || continue
        echo "Applying $p"
        patch -p1 < "$p"
    done
fi
sed 's|OpenCL/opencl.h|CL/opencl.h|g' -i configure*

export CFLAGS="-O2 -Wno-error=format-security"
export CXXFLAGS="-O2 -Wno-error=format-security"
export CPPFLAGS="-O2 -Wno-error=format-security"
export LDFLAGS="-Wl,-z,stack-size=2097152"

./configure \\
    --prefix=/usr \\
    --libdir=/usr/lib \\
    --sysconfdir=/etc \\
    --localstatedir=/var \\
    --with-dbus \\
    --with-mingw \\
    --with-x \\
    --with-vulkan \\
    --enable-tools \\
    --without-sane \\
    --without-gphoto \\
    --without-pcsclite \\
    --without-cups \\
    --without-v4l2 \\
    --without-opencl \\
    --without-krb5 \\
    --without-pcap \\
    --with-gstreamer \\
    {mode_flags}

make -j{jobs} tools/winedump/winedump
make -j{jobs}

rm -rf /out/usr /out/etc /out/var
make DESTDIR=/out install

find /out/usr/lib/wine/x86_64-windows -maxdepth 1 -type f -name "*.dll" \\
    -exec x86_64-w64-mingw32-strip --strip-unneeded {{}} + || true
for f in /out/usr/lib/wine/x86_64-unix/*.so; do
    [ -f "$f" ] && [ ! -L "$f" ] && strip --strip-unneeded "$f" || true
done
for f in /out/usr/bin/*; do
    [ -f "$f" ] && [ ! -L "$f" ] || continue
    case "$(basename "$f")" in
        *-preloader) continue ;;
    esac
    if readelf -h "$f" >/dev/null 2>&1; then
        strip --strip-unneeded "$f" || true
    fi
done
rm -rf /out/usr/share/man
{extra_strip}
mkdir -p /out/usr/share/a20-wine
clang-21 --target=x86_64-w64-mingw32 -fms-extensions -Xclang -fasync-exceptions -fuse-ld=lld -O2 -Wall -Wextra \\
    /input/win64_console_probe.c -o /out/usr/share/a20-wine/win64_console_probe.exe
x86_64-w64-mingw32-objdump -h /out/usr/share/a20-wine/win64_console_probe.exe | grep -q '\\.pdata'
x86_64-w64-mingw32-objdump -p /out/usr/share/a20-wine/win64_console_probe.exe | grep -q 'UNW_FLAG_EHANDLER'

find /out -type l | while IFS= read -r l; do
    target=$(readlink "$l")
    case "$target" in
        /*)
            echo "ERROR: absolute symlink $l -> $target" >&2
            exit 1
            ;;
        *)
            dir=$(dirname "$l")
            if [ ! -e "$dir/$target" ]; then
                echo "ERROR: broken symlink $l -> $target" >&2
                exit 1
            fi
            ;;
    esac
done

apk info -v > /out/build-packages.txt
"""


def compile_script_aarch64_cross(jobs: int) -> str:
    return f"""set -eu
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \\
    build-essential bison flex pkg-config xz-utils perl patch \\
    clang lld llvm libwayland-bin libfreetype-dev ca-certificates >/dev/null

if [ "${{A20_WINE_RESUME:-0}}" != "1" ] || [ ! -f /build/wine-target/Makefile ]; then
rm -rf /build/wine-{VERSION} /build/wine-tools /build/wine-target /build/bin
mkdir -p /build/bin /build/wine-tools /build/wine-target /out
tar -xJf /input/wine-{VERSION}.tar.xz -C /build
cd /build/wine-{VERSION}
if [ -d /input/patches ]; then
    for p in /input/patches/*.patch; do
        [ -e "$p" ] || continue
        echo "Applying $p"
        patch -p1 < "$p"
    done
fi
sed 's|OpenCL/opencl.h|CL/opencl.h|g' -i configure*

# Stage 1: native x86_64 Wine host build tools (widl, winebuild, wrc, makedep, ...)
cd /build/wine-tools
/build/wine-{VERSION}/configure \\
    --enable-win64 \\
    --without-x \\
    --without-mingw \\
    --without-gnutls \\
    --without-alsa \\
    --without-pulse \\
    --without-dbus \\
    --without-gstreamer \\
    --without-vulkan \\
    --without-wayland \\
    --without-udev \\
    --without-usb \\
    --without-sdl \\
    --without-sane \\
    --without-gphoto \\
    --without-pcsclite \\
    --without-cups \\
    --without-v4l2 \\
    --without-opencl \\
    --without-krb5 \\
    --without-pcap \\
    --disable-tests
make -j{jobs} __tooldeps__ nls/all
fi

# Stage 2: cross-compile aarch64-alpine-linux-musl unixlibs + arm64ec/aarch64/i386 PE DLLs
GCC_DIR=$(ls -d /sysroot/usr/lib/gcc/aarch64-alpine-linux-musl/* | head -n 1)
mkdir -p /build/bin
cat > /build/bin/aarch64-alpine-linux-musl-cc <<EOF
#!/bin/sh
exec clang --target=aarch64-alpine-linux-musl --sysroot=/sysroot -fuse-ld=lld \\
    -B"$GCC_DIR" -L"$GCC_DIR" -Qunused-arguments "\\$@"
EOF
cat > /build/bin/pkg-config-aarch64 <<EOF
#!/bin/sh
export PKG_CONFIG_SYSROOT_DIR=/sysroot
export PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig
unset PKG_CONFIG_PATH
exec /usr/bin/pkg-config "\\$@"
EOF
chmod +x /build/bin/aarch64-alpine-linux-musl-cc /build/bin/pkg-config-aarch64

export PATH="/build/bin:/llvm-mingw/bin:/usr/bin:/bin"
export CC="/build/bin/aarch64-alpine-linux-musl-cc"
export PKG_CONFIG="/build/bin/pkg-config-aarch64"
export WAYLAND_SCANNER="/usr/bin/wayland-scanner"
export LD=ld.lld
export AR=llvm-ar
export RANLIB=llvm-ranlib
export STRIP=llvm-strip
export CFLAGS="-O2 -Wno-error=format-security"
export CPPFLAGS="-O2 -Wno-error=format-security"
export LDFLAGS="-Wl,-z,stack-size=2097152"
export CROSSCFLAGS="-O2"

cd /build/wine-target
if [ "${{A20_WINE_RESUME:-0}}" != "1" ] || [ ! -f /build/wine-target/Makefile ]; then
/build/wine-{VERSION}/configure \\
    --host=aarch64-alpine-linux-musl \\
    --with-wine-tools=/build/wine-tools \\
    --prefix=/usr \\
    --libdir=/usr/lib \\
    --sysconfdir=/etc \\
    --localstatedir=/var \\
    --x-includes=/sysroot/usr/include \\
    --x-libraries=/sysroot/usr/lib \\
    --with-mingw=llvm-mingw \\
    --enable-archs=arm64ec,aarch64,i386 \\
    --with-dbus \\
    --with-x \\
    --with-vulkan \\
    --with-gstreamer \\
    --without-sane \\
    --without-gphoto \\
    --without-pcsclite \\
    --without-cups \\
    --without-v4l2 \\
    --without-opencl \\
    --without-krb5 \\
    --without-pcap \\
    --without-oss \\
    --disable-tests
else
    sed -i 's|/sysroot/usr/bin/wayland-scanner|/usr/bin/wayland-scanner|g' /build/wine-target/Makefile
    # Ensure host sfnt2fon has FreeType support when resuming
    if ! /build/wine-tools/tools/sfnt2fon/sfnt2fon --help >/dev/null 2>&1; then
        (cd /build/wine-tools && unset CC PKG_CONFIG CFLAGS CPPFLAGS LDFLAGS LD AR RANLIB STRIP && \
         /build/wine-{VERSION}/configure --enable-win64 --without-x --without-mingw --without-gnutls \
           --without-alsa --without-pulse --without-dbus --without-gstreamer --without-vulkan \
           --without-wayland --without-udev --without-usb --without-sdl --without-sane --without-gphoto \
           --without-pcsclite --without-cups --without-v4l2 --without-opencl --without-krb5 --without-pcap \
           --disable-tests && \
         make -j{jobs} tools/sfnt2fon/sfnt2fon)
    fi
fi

make -j{jobs}

rm -rf /out/usr /out/etc /out/var
make DESTDIR=/out install

find /out/usr/lib/wine/aarch64-windows /out/usr/lib/wine/i386-windows -maxdepth 1 -type f -name "*.dll" \\
    -exec llvm-strip --strip-unneeded {{}} + 2>/dev/null || true
for f in /out/usr/lib/wine/aarch64-unix/*.so; do
    [ -f "$f" ] && [ ! -L "$f" ] && llvm-strip --strip-unneeded "$f" || true
done
for f in /out/usr/bin/*; do
    [ -f "$f" ] && [ ! -L "$f" ] || continue
    case "$(basename "$f")" in
        *-preloader) continue ;;
    esac
    if readelf -h "$f" >/dev/null 2>&1; then
        llvm-strip --strip-unneeded "$f" || true
    fi
done
rm -rf /out/usr/share/man

if [ ! -e /out/usr/bin/wine ] && [ -e /out/usr/lib/wine/aarch64-unix/wine ]; then
    ln -sf ../lib/wine/aarch64-unix/wine /out/usr/bin/wine
fi
if [ -e /out/usr/bin/wine ] && [ ! -e /out/usr/bin/wine64 ]; then
    ln -sf wine /out/usr/bin/wine64
elif [ -e /out/usr/bin/wine64 ] && [ ! -e /out/usr/bin/wine ]; then
    ln -sf wine64 /out/usr/bin/wine
fi
if [ ! -e /out/usr/bin/wine-preloader ] && [ -e /out/usr/lib/wine/aarch64-unix/wine-preloader ]; then
    ln -sf ../lib/wine/aarch64-unix/wine-preloader /out/usr/bin/wine-preloader
fi
if [ -e /out/usr/bin/wine-preloader ] && [ ! -e /out/usr/bin/wine64-preloader ]; then
    ln -sf wine-preloader /out/usr/bin/wine64-preloader
elif [ -e /out/usr/bin/wine64-preloader ] && [ ! -e /out/usr/bin/wine-preloader ]; then
    ln -sf wine64-preloader /out/usr/bin/wine-preloader
fi

# Build x86_64 (FEX ARM64EC test) and i386 (FEX WoW64 test) console probes via llvm-mingw
mkdir -p /out/usr/share/a20-wine
x86_64-w64-mingw32-clang -fms-extensions -Xclang -fasync-exceptions -O2 -Wall -Wextra \\
    /input/win64_console_probe.c -o /out/usr/share/a20-wine/win64_console_probe.exe
i686-w64-mingw32-clang -fms-extensions -O2 -Wall -Wextra \\
    /input/win64_console_probe.c -o /out/usr/share/a20-wine/win32_console_probe.exe

find /out -type l | while IFS= read -r l; do
    target=$(readlink "$l")
    case "$target" in
        /*)
            echo "ERROR: absolute symlink $l -> $target" >&2
            exit 1
            ;;
        *)
            dir=$(dirname "$l")
            if [ ! -e "$dir/$target" ]; then
                echo "ERROR: broken symlink $l -> $target" >&2
                exit 1
            fi
            ;;
    esac
done
"""


def select_container_engine(prefer_image: str) -> str | None:
    engines = [t for t in ("podman", "docker") if shutil.which(t)]
    # Prefer an engine that already has prefer_image cached locally
    for eng in engines:
        r = subprocess.run([eng, "image", "exists", prefer_image],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode == 0:
            return eng
    for eng in engines:
        r = subprocess.run([eng, "info"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode == 0:
            return eng
    return None


def run_x86_64_alpine(
    mode: str,
    jobs: int,
    inputs: Path,
    build_ws: Path,
    staging: Path,
    apk_cache: Path,
    log,
) -> str:
    deps = list(COMMON_BUILD_DEPS) + (list(WOW64_EXTRA_DEPS) if mode == "wow64" else [])
    inner = compile_script_x86_64(mode, jobs)
    eng = select_container_engine(ALPINE_IMAGE)
    if eng is not None:
        outer = f"""set -eu
cleanup() {{
    chown -R "$A20_OUTPUT_UID:$A20_OUTPUT_GID" /out /build /apk-cache 2>/dev/null || true
}}
trap cleanup EXIT
test "$(apk --print-arch)" = "x86_64"
mkdir -p /apk-cache
apk --cache-dir /apk-cache add {shlex.join(deps)}
{inner}
"""
        cmd = [
            eng, "run", "--rm",
            f"--cpus={jobs}",
            "--platform", PLATFORMS["x86_64"],
        ]
        if eng == "podman":
            cmd += ["--security-opt", "label=disable"]
        cmd += [
            "--mount", f"type=bind,src={inputs},dst=/input,readonly",
            "--mount", f"type=bind,src={build_ws},dst=/build",
            "--mount", f"type=bind,src={staging},dst=/out",
            "--mount", f"type=bind,src={apk_cache},dst=/apk-cache",
            "-e", f"A20_OUTPUT_UID={os.getuid()}",
            "-e", f"A20_OUTPUT_GID={os.getgid()}",
            ALPINE_IMAGE, "sh", "-ec", outer,
        ]
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
        return eng

    if os.uname().machine != "x86_64" or not shutil.which("bwrap"):
        raise RuntimeError("x86_64 Wine builder requires podman, docker, or bwrap")
    host_root = build_ws / "alpine-root"
    prepare_alpine_sysroot("x86_64", host_root, tuple(deps), apk_cache, log)
    subprocess.run(
        [
            "bwrap", "--unshare-all", "--uid", "0", "--gid", "0", "--die-with-parent",
            "--bind", str(host_root), "/",
            "--ro-bind", str(inputs), "/input",
            "--bind", str(build_ws), "/build",
            "--bind", str(staging), "/out",
            "--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp",
            "--chdir", "/build", "--clearenv",
            "--setenv", "PATH", "/usr/bin:/bin:/usr/sbin:/sbin",
            "--setenv", "HOME", "/root",
            "--setenv", "LC_ALL", "C",
            "/bin/sh", "-ec", "/bin/busybox --install -s\n" + inner,
        ],
        stdout=log, stderr=subprocess.STDOUT, check=True,
    )
    return "bwrap"


def run_aarch64_cross(
    jobs: int,
    inputs: Path,
    build_ws: Path,
    staging: Path,
    sysroot: Path,
    llvm_mingw: Path,
    log,
) -> str:
    eng = select_container_engine(DEBIAN_CROSS_IMAGE)
    if eng is None:
        raise RuntimeError("aarch64 Wine cross-builder requires podman or docker")
    inner = compile_script_aarch64_cross(jobs)
    chown_trap = ""
    if eng == "docker":
        chown_trap = (
            'cleanup() { chown -R "$A20_OUTPUT_UID:$A20_OUTPUT_GID" /out /build 2>/dev/null || true; }\n'
            'trap cleanup EXIT\n'
        )
    cmd = [
        eng, "run", "--rm",
        f"--cpus={jobs}",
        "--platform", "linux/amd64",
    ]
    if eng == "podman":
        cmd += ["--security-opt", "label=disable"]
    cmd += [
        "--mount", f"type=bind,src={inputs},dst=/input,readonly",
        "--mount", f"type=bind,src={sysroot},dst=/sysroot,readonly",
        "--mount", f"type=bind,src={llvm_mingw},dst=/llvm-mingw,readonly",
        "--mount", f"type=bind,src={build_ws},dst=/build",
        "--mount", f"type=bind,src={staging},dst=/out",
        "-e", f"A20_OUTPUT_UID={os.getuid()}",
        "-e", f"A20_OUTPUT_GID={os.getgid()}",
        "-e", f"A20_WINE_RESUME={os.environ.get('A20_WINE_RESUME', '0')}",
        DEBIAN_CROSS_IMAGE, "bash", "-ec", chown_trap + inner,
    ]
    subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
    return eng


def verify_staging(staging: Path, arch: str, mode: str) -> tuple[str, str]:
    wine64_path = staging / "usr/bin/wine64"
    wineserver_path = staging / "usr/bin/wineserver"
    probe_exe = staging / "usr/share/a20-wine/win64_console_probe.exe"
    for p in (wine64_path, wineserver_path, probe_exe, staging / "usr/bin/wine"):
        if not p.exists():
            raise RuntimeError(f"missing expected Wine staging artifact: {p}")

    for elf in (wine64_path, wineserver_path):
        real = elf.resolve()
        header = real.read_bytes()[:20]
        if header[:6] != b"\x7fELF\x02\x01" or int.from_bytes(header[18:20], "little") != MACHINES[arch]:
            raise RuntimeError(f"wrong ELF architecture for {elf} ({real})")

    if probe_exe.read_bytes()[:2] != b"MZ":
        raise RuntimeError(f"invalid PE header in {probe_exe}")

    if arch == "x86_64":
        required = (
            ("usr/lib/wine/x86_64-windows/ntdll.dll",)
            if mode == "win64"
            else (
                "usr/lib/wine/x86_64-windows/ntdll.dll",
                "usr/lib/wine/x86_64-windows/wow64.dll",
                "usr/lib/wine/x86_64-windows/wow64cpu.dll",
                "usr/lib/wine/x86_64-windows/wow64win.dll",
                "usr/lib/wine/i386-windows/ntdll.dll",
                "usr/lib/wine/i386-windows/mscoree.dll",
                "usr/lib/wine/i386-windows/xaudio2_9.dll",
            )
        )
    else:
        required = (
            "usr/lib/wine/aarch64-windows/ntdll.dll",
            "usr/lib/wine/aarch64-windows/wow64.dll",
            "usr/lib/wine/aarch64-windows/wow64win.dll",
            "usr/lib/wine/aarch64-unix/ntdll.so",
            "usr/lib/wine/i386-windows/ntdll.dll",
            "usr/share/a20-wine/win32_console_probe.exe",
        )
    for rel in required:
        p = staging / rel
        if not p.exists():
            raise RuntimeError(f"missing expected Wine staging artifact: {p}")

    for root, _, files in os.walk(staging):
        for name in files:
            p = Path(root) / name
            if p.is_symlink():
                target = os.readlink(p)
                if os.path.isabs(target):
                    raise RuntimeError(f"absolute symlink forbidden by mka20pkg: {p} -> {target}")
                if not (p.parent / target).exists():
                    raise RuntimeError(f"broken symlink forbidden by mka20pkg: {p} -> {target}")

    return digest_file(wine64_path.resolve()), digest_file(wineserver_path.resolve())


def build(
    arch: str = "x86_64",
    mode: str | None = None,
    jobs: int | None = None,
    force: bool = False,
    output_dir: Path | None = None,
) -> Path:
    if arch not in PLATFORMS:
        raise RuntimeError(f"unsupported arch for Wine: {arch}")
    if mode is None:
        mode = "arm64ec" if arch == "aarch64" else "wow64"
    if arch == "aarch64" and mode != "arm64ec":
        raise RuntimeError(f"aarch64 Wine requires mode=arm64ec, got {mode}")
    if not PROBE_SRC.exists():
        raise RuntimeError(f"missing probe source: {PROBE_SRC}")

    jobs = jobs or default_jobs()
    archive = source_archive()
    patches = collect_patches(mode)

    staging = (output_dir or ROOT / f"build/wine-staging-{arch}").resolve()
    staging.mkdir(parents=True, exist_ok=True)
    build_ws = (ROOT / f"build/wine-build-{arch}-{mode}").resolve()
    build_ws.mkdir(parents=True, exist_ok=True)
    apk_cache = (ROOT / f"build/cache/apk/{arch}").resolve()
    apk_cache.mkdir(parents=True, exist_ok=True)

    spec_text = (
        compile_script_aarch64_cross(1)
        if arch == "aarch64"
        else compile_script_x86_64(mode, 1)
    )
    key = {
        "arch": arch,
        "mode": mode,
        "version": VERSION,
        "source_sha512": SOURCE_SHA512,
        "patches_sha256": patches_digest(patches),
        "probe_sha256": digest_file(PROBE_SRC),
        "spec_sha256": digest_bytes(spec_text.encode("utf-8")),
        "image": DEBIAN_CROSS_IMAGE if arch == "aarch64" else ALPINE_IMAGE,
        "llvm_mingw_sha256": LLVM_MINGW_SHA256 if arch == "aarch64" else "",
    }

    lock_path = build_ws / "build.lock"
    with lock_path.open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        manifest_path = staging / "manifest.json"
        stamp_path = staging / f".wine-build-{mode}.stamp"

        if not force and manifest_path.exists() and stamp_path.exists():
            try:
                old = json.loads(manifest_path.read_text(encoding="utf-8"))
                wine64_sha, wineserver_sha = verify_staging(staging, arch, mode)
                old_inputs = old.get("inputs", {})
                if (
                    old_inputs == key
                    and old.get("wine64_sha256") == wine64_sha
                    and old.get("wineserver_sha256") == wineserver_sha
                ):
                    return stamp_path
            except Exception:
                pass

        with tempfile.TemporaryDirectory(prefix=".wine-inputs-", dir=build_ws) as tmp_in:
            inputs = Path(tmp_in)
            shutil.copy2(archive, inputs / f"wine-{VERSION}.tar.xz")
            shutil.copy2(PROBE_SRC, inputs / "win64_console_probe.c")
            if patches:
                pdir = inputs / "patches"
                pdir.mkdir()
                for p in patches:
                    shutil.copy2(p, pdir / p.name)

            log_path = staging / "build.log"
            print(
                f"build_wine: building Wine {VERSION} ({mode}) for {arch} (-j{jobs})",
                flush=True,
            )
            with log_path.open("w", encoding="utf-8") as log:
                try:
                    if arch == "aarch64":
                        llvm_mingw = ensure_llvm_mingw()
                        sysroot = build_ws / "sysroot-aarch64"
                        prepare_alpine_sysroot(
                            "aarch64", sysroot, TARGET_LIB_DEPS + ("gcc", "g++"), apk_cache, log
                        )
                        engine = run_aarch64_cross(
                            jobs, inputs, build_ws, staging, sysroot, llvm_mingw, log
                        )
                    else:
                        engine = run_x86_64_alpine(
                            mode, jobs, inputs, build_ws, staging, apk_cache, log
                        )
                except subprocess.CalledProcessError as exc:
                    raise RuntimeError(f"Wine build failed; see {log_path}") from exc

        wine64_sha, wineserver_sha = verify_staging(staging, arch, mode)
        manifest = {
            "inputs": key,
            "engine": engine,
            "wine64_sha256": wine64_sha,
            "wineserver_sha256": wineserver_sha,
            "probe_sha256": digest_file(staging / "usr/share/a20-wine/win64_console_probe.exe"),
        }
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        stamp_path.write_text(f"{VERSION}:{mode}:{arch}\n", encoding="utf-8")
        return stamp_path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--arch", default="x86_64", choices=sorted(PLATFORMS))
    ap.add_argument("--mode", default=None, choices=["win64", "wow64", "arm64ec"])
    ap.add_argument("--jobs", type=int, default=None)
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--output-dir", type=Path, default=None)
    args = ap.parse_args()
    stamp = build(
        arch=args.arch,
        mode=args.mode,
        jobs=args.jobs,
        force=args.force,
        output_dir=args.output_dir,
    )
    print(stamp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
