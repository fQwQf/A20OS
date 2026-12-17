#!/usr/bin/env python3
"""Build Mesa 25.2.7 VirtIO-GPU Venus Vulkan ICD (libvulkan_virtio.so) for x86_64 & aarch64.

Alpine 3.23's upstream mesa package omits `-Dvulkan-drivers=virtio`. This script
builds ONLY `libvulkan_virtio.so` + its Vulkan ICD JSON (patched with
`VK_EXT_map_memory_placed` for Wine WoW64 / ARM64EC) against Alpine 3.23 headers
and libraries.

On native hosts (`arch == uname -m`) it builds directly in an Alpine 3.23
container or bubblewrap chroot. When cross-compiling `aarch64` on an `x86_64`
host it builds natively at full x86_64 speed using `clang --target=aarch64-alpine-linux-musl`
against an `apk.static --arch aarch64` Alpine 3.23 sysroot (no qemu-user needed).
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
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
VERSION = "25.2.7"
URLS = (
    f"https://archive.mesa3d.org/mesa-{VERSION}.tar.xz",
    f"https://mesa.freedesktop.org/archive/mesa-{VERSION}.tar.xz",
)
SOURCE_SHA256 = "b40232a642011820211aab5a9cdf754e106b0bce15044bc4496b0ac9615892ad"
IMAGE = os.environ.get(
    "A20_MESA_VENUS_IMAGE",
    "alpine:3.23@sha256:85fe1e81d6758c208f3e1eed4338a1997e19d4be002d4dd32d3100c9a8c010a0",
)
ALPINE_MIRROR = os.environ.get("ALPINE_MIRROR", "https://mirrors.ustc.edu.cn/alpine")
PLATFORMS = {"x86_64": "linux/amd64", "aarch64": "linux/arm64"}
MACHINES = {"x86_64": 62, "aarch64": 183}

TARGET_DEV_DEPS = (
    "musl-dev",
    "libgcc",
    "libstdc++",
    "linux-headers",
    "expat-dev",
    "libdrm-dev",
    "zlib-dev",
    "zstd-dev",
    "wayland-dev",
    "wayland-protocols",
    "libx11-dev",
    "libxcb-dev",
    "libxext-dev",
    "libxfixes-dev",
    "libxdamage-dev",
    "libxshmfence-dev",
    "libxxf86vm-dev",
    "libxrandr-dev",
    "xorgproto",
    "vulkan-headers",
    "vulkan-loader-dev",
    "libxml2-dev",
    "eudev-dev",
)

HOST_TOOLS_DEPS = (
    "build-base",
    "meson",
    "samurai",
    "pkgconf",
    "python3",
    "py3-mako",
    "py3-yaml",
    "py3-packaging",
    "bison",
    "flex",
    "xz",
    "wayland-dev",
    "wayland-protocols",
)

CROSS_HOST_EXTRA_DEPS = (
    "clang21",
    "lld21",
    "llvm21",
)

BUILD_DEPS = HOST_TOOLS_DEPS + TARGET_DEV_DEPS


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


def source_archive() -> Path:
    dest = ROOT / f"build/downloads/mesa-{VERSION}.tar.xz"
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.exists():
        last_err: Exception | None = None
        for url in URLS:
            print(f"build_mesa_venus: downloading {url}", flush=True)
            with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
                temporary = Path(tmp.name)
                try:
                    req = urllib.request.Request(url, headers={"User-Agent": "A20OS-builder/1.0"})
                    with urllib.request.urlopen(req, timeout=180) as response:
                        shutil.copyfileobj(response, tmp)
                    tmp.close()
                    if digest_file(temporary) != SOURCE_SHA256:
                        raise RuntimeError(f"mesa source checksum mismatch from {url}")
                    temporary.replace(dest)
                    last_err = None
                    break
                except Exception as exc:
                    last_err = exc
                finally:
                    temporary.unlink(missing_ok=True)
        if last_err is not None:
            raise RuntimeError(f"failed to download mesa-{VERSION}.tar.xz: {last_err}") from last_err
    if digest_file(dest) != SOURCE_SHA256:
        raise RuntimeError(f"mesa source checksum mismatch: {dest}")
    return dest


def venus_patch_python() -> str:
    return r"""
from pathlib import Path

def replace_once(path: str, old: str, new: str) -> None:
    p = Path(path)
    text = p.read_text(encoding="utf-8")
    count = text.count(old)
    if count != 1:
        raise RuntimeError(f"{path}: expected 1 match, got {count} for:\n{old}")
    p.write_text(text.replace(old, new, 1), encoding="utf-8")

# 1. vn_renderer.h: add map_placed BO op for VK_EXT_map_memory_placed (Wine WoW64/ARM64EC)
replace_once(
    "src/virtio/vulkan/vn_renderer.h",
    "   /* map is not thread-safe */\n   void *(*map)(struct vn_renderer *renderer, struct vn_renderer_bo *bo);\n",
    "   /* map is not thread-safe */\n   void *(*map)(struct vn_renderer *renderer, struct vn_renderer_bo *bo);\n"
    "   void *(*map_placed)(struct vn_renderer *renderer,\n"
    "                       struct vn_renderer_bo *bo,\n"
    "                       void *placed_addr);\n",
)
replace_once(
    "src/virtio/vulkan/vn_renderer.h",
    "static inline void *\nvn_renderer_bo_map(struct vn_renderer *renderer, struct vn_renderer_bo *bo)\n{\n   return renderer->bo_ops.map(renderer, bo);\n}\n",
    "static inline void *\nvn_renderer_bo_map(struct vn_renderer *renderer, struct vn_renderer_bo *bo)\n{\n   return renderer->bo_ops.map(renderer, bo);\n}\n\n"
    "static inline void *\nvn_renderer_bo_map_placed(struct vn_renderer *renderer,\n"
    "                          struct vn_renderer_bo *bo,\n"
    "                          void *placed_addr)\n{\n"
    "   return renderer->bo_ops.map_placed\n"
    "             ? renderer->bo_ops.map_placed(renderer, bo, placed_addr)\n"
    "             : NULL;\n}\n",
)

# 2. vn_renderer_virtgpu.c: implement MAP_SHARED | MAP_FIXED placed BO mapping
replace_once(
    "src/virtio/vulkan/vn_renderer_virtgpu.c",
    "static void *\nvirtgpu_ioctl_map(struct virtgpu *gpu, uint32_t gem_handle, size_t size)\n{\n"
    "   struct drm_virtgpu_map args = {\n      .handle = gem_handle,\n   };\n\n"
    "   if (virtgpu_ioctl(gpu, DRM_IOCTL_VIRTGPU_MAP, &args))\n      return NULL;\n\n"
    "   void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, gpu->fd,\n"
    "                    args.offset);\n"
    "   if (ptr == MAP_FAILED)\n      return NULL;\n\n   return ptr;\n}\n",
    "static void *\nvirtgpu_ioctl_map(struct virtgpu *gpu, uint32_t gem_handle, size_t size)\n{\n"
    "   struct drm_virtgpu_map args = {\n      .handle = gem_handle,\n   };\n\n"
    "   if (virtgpu_ioctl(gpu, DRM_IOCTL_VIRTGPU_MAP, &args))\n      return NULL;\n\n"
    "   void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, gpu->fd,\n"
    "                    args.offset);\n"
    "   if (ptr == MAP_FAILED)\n      return NULL;\n\n   return ptr;\n}\n\n"
    "static void *\nvirtgpu_ioctl_map_placed(struct virtgpu *gpu,\n"
    "                         uint32_t gem_handle,\n"
    "                         size_t size,\n"
    "                         void *placed_addr)\n{\n"
    "   struct drm_virtgpu_map args = {\n      .handle = gem_handle,\n   };\n\n"
    "   if (virtgpu_ioctl(gpu, DRM_IOCTL_VIRTGPU_MAP, &args))\n      return NULL;\n\n"
    "   size_t map_size = align64(size, 4096);\n"
    "   void *ptr = mmap(placed_addr, map_size, PROT_READ | PROT_WRITE,\n"
    "                    MAP_SHARED | MAP_FIXED, gpu->fd, args.offset);\n"
    "   if (ptr == MAP_FAILED)\n      return NULL;\n\n   return ptr;\n}\n",
)
replace_once(
    "src/virtio/vulkan/vn_renderer_virtgpu.c",
    "static void *\nvirtgpu_bo_map(struct vn_renderer *renderer, struct vn_renderer_bo *_bo)\n{\n"
    "   struct virtgpu *gpu = (struct virtgpu *)renderer;\n"
    "   struct virtgpu_bo *bo = (struct virtgpu_bo *)_bo;\n"
    "   const bool mappable = bo->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE;\n\n"
    "   /* not thread-safe but is fine */\n"
    "   if (!bo->base.mmap_ptr && mappable) {\n"
    "      bo->base.mmap_ptr =\n"
    "         virtgpu_ioctl_map(gpu, bo->gem_handle, bo->base.mmap_size);\n"
    "   }\n\n   return bo->base.mmap_ptr;\n}\n",
    "static void *\nvirtgpu_bo_map(struct vn_renderer *renderer, struct vn_renderer_bo *_bo)\n{\n"
    "   struct virtgpu *gpu = (struct virtgpu *)renderer;\n"
    "   struct virtgpu_bo *bo = (struct virtgpu_bo *)_bo;\n"
    "   const bool mappable = bo->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE;\n\n"
    "   /* not thread-safe but is fine */\n"
    "   if (!bo->base.mmap_ptr && mappable) {\n"
    "      bo->base.mmap_ptr =\n"
    "         virtgpu_ioctl_map(gpu, bo->gem_handle, bo->base.mmap_size);\n"
    "   }\n\n   return bo->base.mmap_ptr;\n}\n\n"
    "static void *\nvirtgpu_bo_map_placed(struct vn_renderer *renderer,\n"
    "                      struct vn_renderer_bo *_bo,\n"
    "                      void *placed_addr)\n{\n"
    "   struct virtgpu *gpu = (struct virtgpu *)renderer;\n"
    "   struct virtgpu_bo *bo = (struct virtgpu_bo *)_bo;\n"
    "   const bool mappable = bo->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE;\n\n"
    "   if (!mappable || !placed_addr)\n      return NULL;\n\n"
    "   return virtgpu_ioctl_map_placed(gpu, bo->gem_handle, bo->base.mmap_size,\n"
    "                                   placed_addr);\n}\n",
)
replace_once(
    "src/virtio/vulkan/vn_renderer_virtgpu.c",
    "   gpu->base.bo_ops.map = virtgpu_bo_map;\n",
    "   gpu->base.bo_ops.map = virtgpu_bo_map;\n"
    "   gpu->base.bo_ops.map_placed = virtgpu_bo_map_placed;\n",
)

# 3. vn_device_memory.h & vn_device_memory.c: track and unmap/reserve placed mappings
replace_once(
    "src/virtio/vulkan/vn_device_memory.h",
    "   VkDeviceSize map_end;\n};",
    "   VkDeviceSize map_end;\n   void *placed_map;\n   size_t placed_map_size;\n};",
)
replace_once(
    "src/virtio/vulkan/vn_device_memory.c",
    '#include "vn_device_memory.h"\n',
    '#include "vn_device_memory.h"\n\n#include <sys/mman.h>\n',
)
replace_once(
    "src/virtio/vulkan/vn_device_memory.c",
    "   /* ensure renderer side import still sees the resource */\n   vn_device_memory_bo_fini(dev, mem);\n",
    "   if (mem->placed_map) {\n"
    "      munmap(mem->placed_map, mem->placed_map_size);\n"
    "      mem->placed_map = NULL;\n"
    "      mem->placed_map_size = 0;\n"
    "   }\n\n"
    "   /* ensure renderer side import still sees the resource */\n   vn_device_memory_bo_fini(dev, mem);\n",
)
replace_once(
    "src/virtio/vulkan/vn_device_memory.c",
    "   ptr = vn_renderer_bo_map(dev->renderer, mem->base_bo);\n",
    "   void *placed_addr = NULL;\n"
    "   if (pMemoryMapInfo->flags & VK_MEMORY_MAP_PLACED_BIT_EXT) {\n"
    "      const VkMemoryMapPlacedInfoEXT *placed_info =\n"
    "         vk_find_struct_const(pMemoryMapInfo->pNext,\n"
    "                              MEMORY_MAP_PLACED_INFO_EXT);\n"
    "      if (!placed_info || !placed_info->pPlacedAddress)\n"
    "         return vn_error(dev->instance, VK_ERROR_MEMORY_MAP_FAILED);\n"
    "      placed_addr = placed_info->pPlacedAddress;\n"
    "   }\n\n"
    "   if (placed_addr) {\n"
    "      ptr = vn_renderer_bo_map_placed(dev->renderer, mem->base_bo, placed_addr);\n"
    "      if (ptr) {\n"
    "         mem->placed_map = ptr;\n"
    "         mem->placed_map_size = align64(mem->base_bo->mmap_size, 4096);\n"
    "      }\n"
    "   } else {\n"
    "      ptr = vn_renderer_bo_map(dev->renderer, mem->base_bo);\n"
    "   }\n",
)
replace_once(
    "src/virtio/vulkan/vn_device_memory.c",
    "VkResult\nvn_UnmapMemory2(VkDevice device, const VkMemoryUnmapInfo *pMemoryUnmapInfo)\n{\n   return VK_SUCCESS;\n}\n",
    "VkResult\nvn_UnmapMemory2(VkDevice device, const VkMemoryUnmapInfo *pMemoryUnmapInfo)\n{\n"
    "   struct vn_device_memory *mem =\n"
    "      vn_device_memory_from_handle(pMemoryUnmapInfo->memory);\n"
    "   if (mem && mem->placed_map) {\n"
    "      if (pMemoryUnmapInfo->flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT) {\n"
    "         void *res = mmap(mem->placed_map, mem->placed_map_size, PROT_NONE,\n"
    "                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);\n"
    "         if (res == MAP_FAILED)\n"
    "            return VK_ERROR_MEMORY_MAP_FAILED;\n"
    "      } else {\n"
    "         munmap(mem->placed_map, mem->placed_map_size);\n"
    "      }\n"
    "      mem->placed_map = NULL;\n"
    "      mem->placed_map_size = 0;\n"
    "   }\n"
    "   return VK_SUCCESS;\n}\n",
)

# 4. vn_physical_device.c: advertise VK_EXT_map_memory_placed + features + properties
replace_once(
    "src/virtio/vulkan/vn_physical_device.c",
    "#include <stdio.h>\n",
    "#include <stdio.h>\n#include <unistd.h>\n",
)
replace_once(
    "src/virtio/vulkan/vn_physical_device.c",
    "   feats->deviceMemoryReport = true;\n",
    "   feats->deviceMemoryReport = true;\n"
    "   if (physical_dev->instance->renderer->bo_ops.map_placed) {\n"
    "      feats->memoryMapPlaced = true;\n"
    "      feats->memoryMapRangePlaced = false;\n"
    "      feats->memoryUnmapReserve = true;\n"
    "   }\n",
)
replace_once(
    "src/virtio/vulkan/vn_physical_device.c",
    "   /* VK_EXT_physical_device_drm */\n   VN_SET_VK_PROPS(props, &renderer_info->drm.props);\n",
    "   /* VK_EXT_physical_device_drm */\n   VN_SET_VK_PROPS(props, &renderer_info->drm.props);\n\n"
    "   /* VK_EXT_map_memory_placed */\n"
    "   if (physical_dev->instance->renderer->bo_ops.map_placed) {\n"
    "      long page_size = sysconf(_SC_PAGESIZE);\n"
    "      props->minPlacedMemoryMapAlignment = page_size > 0 ? (uint64_t)page_size : 4096ULL;\n"
    "   }\n",
)
replace_once(
    "src/virtio/vulkan/vn_physical_device.c",
    "   exts->KHR_map_memory2 = true;\n",
    "   exts->KHR_map_memory2 = true;\n"
    "   exts->EXT_map_memory_placed =\n"
    "      physical_dev->instance->renderer->bo_ops.map_placed != NULL;\n",
)

# 5. vn_device.c: block client-side VK_EXT_map_memory_placed from host vkCreateDevice
replace_once(
    "src/virtio/vulkan/vn_device.c",
    "   if (app_exts->KHR_map_memory2) {\n"
    "      /* see vn_physical_device_get_native_extensions */\n"
    "      block_exts[block_count++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;\n   }\n",
    "   if (app_exts->KHR_map_memory2) {\n"
    "      /* see vn_physical_device_get_native_extensions */\n"
    "      block_exts[block_count++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;\n   }\n\n"
    "   if (app_exts->EXT_map_memory_placed) {\n"
    "      /* see vn_physical_device_get_native_extensions */\n"
    "      block_exts[block_count++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;\n   }\n",
)
print("Applied VK_EXT_map_memory_placed patch for Mesa Venus successfully.")
"""


def compile_script(arch: str, jobs: int, cross: bool) -> str:
    patch_py = venus_patch_python()
    cross_setup = ""
    meson_extra = ""
    strip_cmd = "strip --strip-unneeded /out/usr/lib/libvulkan_virtio.so || true"
    if cross:
        cross_setup = r"""
GCC_DIR=$(ls -d /sysroot/usr/lib/gcc/aarch64-alpine-linux-musl/* | head -n 1)
LLVM_BIN=/usr/lib/llvm21/bin
export PATH="$LLVM_BIN:$PATH"
cat > /build/cc-target <<EOF
#!/bin/sh
exec clang-21 --target=aarch64-alpine-linux-musl --sysroot=/sysroot \
    -B"$GCC_DIR" "\$@" -Qunused-arguments
EOF
cat > /build/cxx-target <<EOF
#!/bin/sh
exec clang++-21 --target=aarch64-alpine-linux-musl --sysroot=/sysroot \
    -B"$GCC_DIR" "\$@" -Qunused-arguments
EOF
cat > /build/pkg-config-target <<EOF
#!/bin/sh
export PKG_CONFIG_SYSROOT_DIR=/sysroot
export PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig
unset PKG_CONFIG_PATH
exec pkg-config "\$@"
EOF
chmod +x /build/cc-target /build/cxx-target /build/pkg-config-target

cat > /build/cross-aarch64.ini <<EOF
[binaries]
c = '/build/cc-target'
cpp = '/build/cxx-target'
ar = '$LLVM_BIN/llvm-ar'
strip = '$LLVM_BIN/llvm-strip'
pkg-config = '/build/pkg-config-target'
wayland-scanner = '/usr/bin/wayland-scanner'

[built-in options]
c_link_args = ['-fuse-ld=lld', '-L$GCC_DIR']
cpp_link_args = ['-fuse-ld=lld', '-L$GCC_DIR']

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF
"""
        meson_extra = "    --cross-file /build/cross-aarch64.ini \\\n"
        strip_cmd = "/usr/lib/llvm21/bin/llvm-strip --strip-unneeded /out/usr/lib/libvulkan_virtio.so || true"

    return f"""set -eu
rm -rf /build/mesa-{VERSION} /build/meson-build /build/destdir
mkdir -p /build /out
tar -xJf /input/mesa-{VERSION}.tar.xz -C /build
cd /build/mesa-{VERSION}
python3 - <<'PYEOF'
{patch_py}
PYEOF
{cross_setup}
meson setup /build/meson-build \\
{meson_extra}    --prefix=/usr \\
    --libdir=lib \\
    --buildtype=release \\
    -Doptimization=2 \\
    -Dc_args=-fno-strict-aliasing \\
    -Dcpp_args=-fno-strict-aliasing \\
    -Dplatforms=x11,wayland \\
    -Dgallium-drivers= \\
    -Dvulkan-drivers=virtio \\
    -Dglx=disabled \\
    -Degl=disabled \\
    -Dgbm=disabled \\
    -Dgles1=disabled \\
    -Dgles2=disabled \\
    -Dopengl=false \\
    -Dllvm=disabled \\
    -Dvalgrind=disabled \\
    -Dlibunwind=disabled \\
    -Dzstd=enabled \\
    -Dvideo-codecs= \\
    -Dbuild-tests=false

ninja -C /build/meson-build -j{jobs}
DESTDIR=/build/destdir ninja -C /build/meson-build install

rm -rf /out/usr
mkdir -p /out/usr/lib /out/usr/share/vulkan/icd.d
cp -f /build/destdir/usr/lib/libvulkan_virtio.so /out/usr/lib/libvulkan_virtio.so
{strip_cmd}
cp -f /build/destdir/usr/share/vulkan/icd.d/virtio_icd.{arch}.json /out/usr/share/vulkan/icd.d/virtio_icd.{arch}.json
apk info -v > /out/build-packages.txt
"""


def prepare_alpine_sysroot(arch: str, dest: Path, deps: tuple[str, ...], apk_cache: Path, log) -> None:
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


def container_engine() -> str | None:
    for tool in ("docker", "podman"):
        if shutil.which(tool):
            r = subprocess.run([tool, "info"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode == 0:
                return tool
    return None


def run_container(
    engine: str,
    arch: str,
    cross: bool,
    jobs: int,
    inputs: Path,
    build_ws: Path,
    staging: Path,
    apk_cache: Path,
    sysroot: Path | None,
    log,
) -> None:
    host_arch = os.uname().machine
    platform = PLATFORMS[host_arch] if cross else PLATFORMS[arch]
    deps = (HOST_TOOLS_DEPS + CROSS_HOST_EXTRA_DEPS) if cross else BUILD_DEPS
    inner = compile_script(arch, jobs, cross=cross)
    outer = f"""set -eu
cleanup() {{
    chown -R "$A20_OUTPUT_UID:$A20_OUTPUT_GID" /out /build /apk-cache 2>/dev/null || true
}}
trap cleanup EXIT
mkdir -p /apk-cache
apk --cache-dir /apk-cache add {shlex.join(deps)}
{inner}
"""
    cmd = [
        engine, "run", "--rm",
        f"--cpus={jobs}",
        "--platform", platform,
    ]
    if engine == "podman":
        cmd += ["--security-opt", "label=disable"]
    cmd += [
        "--mount", f"type=bind,src={inputs},dst=/input,readonly",
        "--mount", f"type=bind,src={build_ws},dst=/build",
        "--mount", f"type=bind,src={staging},dst=/out",
        "--mount", f"type=bind,src={apk_cache},dst=/apk-cache",
        "-e", f"A20_OUTPUT_UID={os.getuid()}",
        "-e", f"A20_OUTPUT_GID={os.getgid()}",
    ]
    if sysroot is not None:
        cmd += ["--mount", f"type=bind,src={sysroot},dst=/sysroot,readonly"]
    cmd += [IMAGE, "sh", "-ec", outer]
    subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)


def run_bwrap(
    arch: str,
    cross: bool,
    jobs: int,
    inputs: Path,
    build_ws: Path,
    staging: Path,
    apk_cache: Path,
    sysroot: Path | None,
    log,
) -> None:
    host_arch = os.uname().machine
    if (not cross and host_arch != arch) or not shutil.which("bwrap"):
        raise RuntimeError(f"Mesa Venus builder requires container engine or bwrap on {host_arch}")
    deps = (HOST_TOOLS_DEPS + CROSS_HOST_EXTRA_DEPS) if cross else BUILD_DEPS
    host_root = build_ws / "alpine-root"
    prepare_alpine_sysroot(host_arch, host_root, deps, apk_cache, log)
    inner = "/bin/busybox --install -s\n" + compile_script(arch, jobs, cross=cross)
    cmd = [
        "bwrap", "--unshare-all", "--uid", "0", "--gid", "0", "--die-with-parent",
        "--bind", str(host_root), "/",
        "--ro-bind", str(inputs), "/input",
        "--bind", str(build_ws), "/build",
        "--bind", str(staging), "/out",
    ]
    if sysroot is not None:
        cmd += ["--ro-bind", str(sysroot), "/sysroot"]
    cmd += [
        "--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp",
        "--chdir", "/build", "--clearenv",
        "--setenv", "PATH", "/usr/bin:/bin:/usr/sbin:/sbin",
        "--setenv", "HOME", "/root",
        "--setenv", "LC_ALL", "C",
        "/bin/sh", "-ec", inner,
    ]
    subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)


def verify_staging(staging: Path, arch: str) -> tuple[str, str]:
    so_path = staging / "usr/lib/libvulkan_virtio.so"
    icd_path = staging / f"usr/share/vulkan/icd.d/virtio_icd.{arch}.json"
    for p in (so_path, icd_path):
        if not p.is_file():
            raise RuntimeError(f"missing expected Mesa Venus artifact: {p}")

    header = so_path.read_bytes()[:20]
    if header[:6] != b"\x7fELF\x02\x01" or int.from_bytes(header[18:20], "little") != MACHINES[arch]:
        raise RuntimeError(f"wrong ELF architecture for {so_path} (want {MACHINES[arch]})")

    icd = json.loads(icd_path.read_text(encoding="utf-8"))
    lib_path = icd.get("ICD", {}).get("library_path", "")
    if "libvulkan_virtio.so" not in lib_path:
        raise RuntimeError(f"unexpected ICD library_path in {icd_path}: {lib_path!r}")

    return digest_file(so_path), digest_file(icd_path)


def build(
    arch: str = "x86_64",
    jobs: int | None = None,
    force: bool = False,
    output_dir: Path | None = None,
) -> Path:
    if arch not in PLATFORMS:
        raise RuntimeError(f"unsupported arch for Mesa Venus: {arch}")

    jobs = jobs or default_jobs()
    host_arch = os.uname().machine
    cross = host_arch != arch
    if cross and (host_arch, arch) != ("x86_64", "aarch64"):
        raise RuntimeError(
            f"unsupported Mesa Venus cross-build host/target pair: {host_arch} -> {arch} "
            "(supported: native x86_64/aarch64 or x86_64 -> aarch64)"
        )
    archive = source_archive()

    staging = (output_dir or ROOT / f"build/mesa-venus-staging-{arch}").resolve()
    staging.mkdir(parents=True, exist_ok=True)
    build_ws = (ROOT / f"build/mesa-venus-build-{arch}").resolve()
    build_ws.mkdir(parents=True, exist_ok=True)
    host_apk_cache = (ROOT / f"build/cache/apk/{host_arch if cross else arch}").resolve()
    host_apk_cache.mkdir(parents=True, exist_ok=True)

    key = {
        "arch": arch,
        "version": VERSION,
        "source_sha256": SOURCE_SHA256,
        "spec_sha256": digest_bytes(compile_script(arch, 1, cross=cross).encode("utf-8")),
        "image": IMAGE,
    }

    lock_path = build_ws / "build.lock"
    with lock_path.open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        manifest_path = staging / "manifest.json"
        stamp_path = staging / ".mesa-venus-build.stamp"

        if not force and manifest_path.exists() and stamp_path.exists():
            try:
                old = json.loads(manifest_path.read_text(encoding="utf-8"))
                so_sha, icd_sha = verify_staging(staging, arch)
                if (
                    old.get("inputs") == key
                    and old.get("libvulkan_virtio_sha256") == so_sha
                    and old.get("icd_json_sha256") == icd_sha
                ):
                    return stamp_path
            except Exception:
                pass

        with tempfile.TemporaryDirectory(prefix=".mesa-inputs-", dir=build_ws) as tmp_in:
            inputs = Path(tmp_in)
            shutil.copy2(archive, inputs / f"mesa-{VERSION}.tar.xz")

            sysroot: Path | None = None
            log_path = staging / "build.log"
            # Prefer bwrap when available (fast, rootless, uses local apk cache directly).
            use_bwrap = shutil.which("bwrap") is not None and (host_arch in PLATFORMS)
            eng = None if use_bwrap else container_engine()
            engine_name = "bwrap" if use_bwrap else (eng or "none")
            if engine_name == "none":
                raise RuntimeError("Mesa Venus builder requires bwrap, docker, or podman")

            mode_desc = f"cross ({host_arch} -> {arch})" if cross else f"native ({arch})"
            print(
                f"build_mesa_venus: building Mesa {VERSION} VirtIO Venus ICD {mode_desc} via {engine_name} (-j{jobs})",
                flush=True,
            )
            with log_path.open("w", encoding="utf-8") as log:
                try:
                    if cross:
                        target_apk_cache = (ROOT / f"build/cache/apk/{arch}").resolve()
                        target_apk_cache.mkdir(parents=True, exist_ok=True)
                        sysroot = build_ws / f"sysroot-{arch}"
                        prepare_alpine_sysroot(
                            arch, sysroot, TARGET_DEV_DEPS + ("gcc", "g++"), target_apk_cache, log
                        )
                    if use_bwrap:
                        run_bwrap(arch, cross, jobs, inputs, build_ws, staging, host_apk_cache, sysroot, log)
                    else:
                        assert eng is not None
                        run_container(eng, arch, cross, jobs, inputs, build_ws, staging, host_apk_cache, sysroot, log)
                except subprocess.CalledProcessError as exc:
                    raise RuntimeError(f"Mesa Venus build failed; see {log_path}") from exc

        so_sha, icd_sha = verify_staging(staging, arch)
        manifest = {
            "inputs": key,
            "engine": engine_name,
            "cross": cross,
            "libvulkan_virtio_sha256": so_sha,
            "icd_json_sha256": icd_sha,
        }
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        stamp_path.write_text(f"{VERSION}:{arch}\n", encoding="utf-8")
        return stamp_path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--arch", default="x86_64", choices=sorted(PLATFORMS))
    ap.add_argument("--jobs", type=int, default=None)
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--output-dir", type=Path, default=None)
    args = ap.parse_args()
    stamp = build(arch=args.arch, jobs=args.jobs, force=args.force, output_dir=args.output_dir)
    print(stamp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
