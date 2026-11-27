#!/usr/bin/env python3
"""Build Legion's existing station/crypto stack for another A20OS radio.

The archive contains the portable cfg80211/mac80211/MLME/data implementation,
not the Realtek PCI driver. The radio adapter supplies ieee80211_ops and the
daemon supplies the existing POSIX runtime and network/control integration.
GPL objects stay in the separate userspace driver, outside the kernel.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
PIN = "90b6cfc5a69c271688fad188857cfaeb58053dc5"


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--arch", choices=("x86_64", "aarch64"), required=True)
    parser.add_argument("--cc", required=True)
    parser.add_argument("--ar", required=True)
    parser.add_argument("--musl-build", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--radio", choices=("wcn7850",), help="also link the WCN7850 station service")
    args = parser.parse_args()
    source = ROOT / "user/external/rtw89"
    revision = subprocess.check_output(["git", "-C", str(source), "rev-parse", "HEAD"], text=True).strip()
    if revision != PIN or subprocess.check_output(["git", "-C", str(source), "status", "--porcelain"]).strip():
        parser.error(f"station source must be the unmodified pinned revision {PIN}")
    musl_build = args.musl_build.resolve()
    musl = ROOT / "user/external/musl"
    if not (musl_build / "obj/include/bits/alltypes.h").is_file():
        parser.error("the selected musl build is not ready")
    config = (musl_build / "config.mak").read_text()
    if f"ARCH = {args.arch}" not in config:
        parser.error("musl architecture does not match --arch")
    compiler = shlex.split(args.cc)
    macros = subprocess.check_output([*compiler, "-dM", "-E", "-x", "c", "-"], input="", text=True)
    if f"#define __{args.arch}__ 1" not in macros:
        parser.error("compiler target does not match --arch")
    compiler_headers = subprocess.check_output([*compiler, "-print-file-name=include"], text=True).strip()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    base = ["-O2", "-g", "-fno-pie", "-fno-strict-aliasing", "-fwrapv",
            "-fno-delete-null-pointer-checks", "-ffunction-sections", "-fdata-sections",
            "-nostdinc", "-pthread", "-std=gnu11"]
    for folder in (musl_build / "obj/include", musl / "include", musl / f"arch/{args.arch}", musl / "arch/generic"):
        base += ["-isystem", str(folder)]
    base += ["-idirafter", compiler_headers]
    compat = source / "src/compat"
    wireless = source / "src/compat_rtw89"
    port = ROOT / "user/wifi"
    flags = ["-DRTW89_MACOS=1", "-DRTW88_MACOS=1", "-D__KERNEL__", "-Wno-address-of-packed-member"]
    for folder in (port / "compat", wireless, source / "third_party/linux-include",
                   source / "third_party/linux-include/uapi", compat, compat / "linux"):
        flags += ["-I" + str(folder)]
    flags += ["-include", str(wireless / "rtw89_compat.h")]
    units = [(compat / f"{name}.c", flags) for name in ("rtw88_compat", "rtw88_thread_call")]
    units += [(wireless / f"{name}.c", flags) for name in
              ("rtw89_compat", "rtw89_cfg80211", "rtw89_cfg80211_bitrate", "rtw89_mac80211",
               "rtw89_mlme", "rtw89_data", "rtw89_awdl")]
    mlme_patch = None
    if args.radio == "wcn7850":
        mlme_patch = port / "compat/rtw89_mlme_bip.patch"
        patched_source = out / "station-source" / "rtw89_mlme.c"
        patched_source.parent.mkdir(exist_ok=True)
        # Keep the pinned Legion tree unchanged. Apply the MLME integration
        # to the WCN build only, with exact context required.
        subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-o", str(patched_source),
                        str(wireless / "rtw89_mlme.c"), str(mlme_patch)], check=True)
        units = [(patched_source if path.name == "rtw89_mlme.c" else path, extra)
                 for path, extra in units]
        units.append((port / "compat/wcn_bip.c", ["-I" + str(wireless)]))
    hostap = source / "third_party/hostap"
    mbedtls = source / "third_party/mbedtls"
    crypto = ['-DMBEDTLS_CONFIG_FILE="rtw89_mbedtls_config.h"',
              "-include", str(port / "compat/runtime_decls.h")]
    for folder in (wireless / "hostap", hostap / "src", hostap / "src/utils", hostap / "src/common",
                   mbedtls / "include", mbedtls / "library", wireless):
        crypto += ["-I" + str(folder)]
    units += [(hostap / f"src/common/{name}.c", crypto) for name in ("sae", "dragonfly")]
    units += [(mbedtls / f"library/{name}.c", crypto) for name in
              ("bignum", "bignum_core", "ecp", "ecp_curves", "constant_time", "platform_util")]
    units += [(wireless / f"{name}.c", crypto) for name in
              ("rtw89_wpabuf", "rtw89_hostap", "rtw89_sae", "rtw89_crypto")]

    def compile_unit(unit):
        path, extra = unit
        target = out / (path.stem + ".o")
        command = [*compiler, *base, *extra, "-c", str(path), "-o", str(target)]
        result = subprocess.run(command, capture_output=True, text=True)
        (out / (path.stem + ".log")).write_text(result.stdout + result.stderr)
        if result.returncode:
            raise RuntimeError(f"{path.name} failed: {out / (path.stem + '.log')}")
        return target, command

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(compile_unit, units))
    library = out / "liba20_wifi_station.a"
    library.unlink(missing_ok=True)
    subprocess.run([*shlex.split(args.ar), "rcsD", str(library), *[str(obj) for obj, _ in results]], check=True)
    daemon = None
    if args.radio == "wcn7850":
        radio_units = [(port / "wcn7850_station.c", flags)]
        radio_units += [(port / f"{name}.c", []) for name in
                        ("wcn7850_protocol", "wcn7850_frame", "wcn7850_regulatory",
                         "wcn7850_transport", "runtime", "station_network", "wcn7850d")]
        extra = ["-I" + str(port), "-I" + str(ROOT / "kernel/include")]
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            radio_results = list(pool.map(compile_unit, [(src, opts + extra) for src, opts in radio_units]))
        libc = musl_build / "lib"
        daemon = out / "wcn7850d"
        command = [*compiler, "-nostdlib", "-static", "-no-pie", "-Wl,--gc-sections",
                   str(libc / "crt1.o"), str(libc / "crti.o"),
                   *[str(obj) for obj, _ in radio_results], str(library),
                   "-Wl,--start-group", str(libc / "libc.a"), "-lgcc", "-Wl,--end-group",
                   str(libc / "crtn.o"), "-o", str(daemon)]
        linked = subprocess.run(command, capture_output=True, text=True)
        (out / "wcn7850d-link.log").write_text(linked.stdout + linked.stderr)
        if linked.returncode:
            raise RuntimeError(f"station service link failed: {out / 'wcn7850d-link.log'}")
        results += radio_results
    (out / "build.json").write_text(json.dumps({
        "upstream_commit": PIN, "arch": args.arch,
        "mlme_extension_sha256": hashlib.sha256(mlme_patch.read_bytes()).hexdigest() if mlme_patch else None,
        "compiler": compiler, "musl_build": str(musl_build),
        "commands": [cmd for _, cmd in results],
        "archive_sha256": hashlib.sha256(library.read_bytes()).hexdigest(),
        "scope": "WCN7850 station service" if daemon else "station/crypto archive; radio adapter and daemon must still be linked",
        "daemon_sha256": hashlib.sha256(daemon.read_bytes()).hexdigest() if daemon else None,
        "objects_sha256": {obj.name: hashlib.sha256(obj.read_bytes()).hexdigest() for obj, _ in results},
    }, indent=2) + "\n")
    print(library)
    if daemon:
        print(daemon)


if __name__ == "__main__":
    main()
