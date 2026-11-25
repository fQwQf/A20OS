#!/usr/bin/env python3
"""Exercise the actual AArch64 station service against a simulated WCN/AP.

This verifies host protocol integration, not real PCIe, RF or Internet access.
Build with build_wifi_station.py --radio wcn7850 before running this tool.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
TESTS = Path(__file__).resolve().parent / "tests"


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--qemu", default="qemu-aarch64")
    parser.add_argument("--host-cc", default="cc")
    args = parser.parse_args()
    build, out = args.build_dir.resolve(), args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    manifest = json.loads((build / "build.json").read_text())
    if manifest["arch"] != "aarch64" or manifest.get("scope") != "WCN7850 station service":
        parser.error("build-dir must contain an AArch64 WCN7850 station service build")
    required = ("wcn7850_station", "wcn7850_protocol", "wcn7850_frame",
                "wcn7850_regulatory", "wcn7850_transport", "runtime")
    for name in required:
        filename = name + ".o"
        actual = hashlib.sha256((build / filename).read_bytes()).hexdigest()
        if actual != manifest["objects_sha256"].get(filename):
            parser.error(f"{filename} differs from the linked station service; rebuild first")
    if hashlib.sha256((build / "liba20_wifi_station.a").read_bytes()).hexdigest() != manifest["archive_sha256"]:
        parser.error("station library differs from the build manifest")
    if hashlib.sha256((build / "wcn7850d").read_bytes()).hexdigest() != manifest["daemon_sha256"]:
        parser.error("station executable differs from the build manifest")
    command = next(c for c in manifest["commands"] if "wcn7850d.c" in Path(c[c.index("-c") + 1]).name)
    compile_flags = command[:command.index("-c")] + ["-I" + str(ROOT / "user/external/rtw89/src/compat_rtw89")]
    libc = Path(manifest["musl_build"]) / "lib"
    for mode in ("open", "wpa2", "ht20", "vht", "he", "wpa2_pmf", "wpa3", "wpa3_h2e", "6ghz", "frames"):
        flags = compile_flags
        if mode == "frames":
            station_command = next(c for c in manifest["commands"]
                                   if Path(c[c.index("-c") + 1]).name == "wcn7850_station.c")
            flags = station_command[:station_command.index("-c")]
        elif mode == "wpa2":
            flags = [*compile_flags, "-DWCN_TEST_TRANSPORT_STALL"]
        name = "wcn7850_station_" + mode
        obj, binary = out / (name + ".o"), out / name
        with (out / (name + "-build.log")).open("w") as log:
            subprocess.run([*flags, "-c", str(TESTS / (name + ".c")), "-o", str(obj)],
                           stdout=log, stderr=log, check=True, cwd=ROOT)
            subprocess.run([*manifest["compiler"], "-nostdlib", "-static", "-no-pie", "-Wl,--gc-sections",
                            *([] if mode == "frames" else ["-Wl,--wrap=open", "-Wl,--wrap=ioctl"]),
                            *(["-Wl,--wrap=write"] if mode == "wpa2" else []),
                            str(libc / "crt1.o"), str(libc / "crti.o"),
                            str(obj), *[str(build / (unit + ".o")) for unit in required],
                            str(build / "liba20_wifi_station.a"), "-Wl,--start-group", str(libc / "libc.a"),
                            "-lgcc", "-Wl,--end-group", str(libc / "crtn.o"), "-o", str(binary)],
                           stdout=log, stderr=log, check=True, cwd=ROOT)
        for width in (20, 40, 80) if mode in ("vht", "he", "6ghz") else (0,):
            label = f"{name}-{width}" if width else name
            with (out / (label + "-run.log")).open("w") as log:
                options = [str(width)] if width else []
                subprocess.run([args.qemu, str(binary), *options], stdout=log, stderr=log, timeout=30, check=True)
            print(f"PASS: {mode}{width or ''} station integration (simulated firmware/AP)")
        if mode == "wpa3":
            with (out / (name + "-no-igtk-run.log")).open("w") as log:
                subprocess.run([args.qemu, str(binary), "no-igtk"],
                               stdout=log, stderr=log, timeout=20, check=True)
            print("PASS: PMF association refuses missing IGTK (simulated firmware/AP)")
        if mode == "6ghz":
            with (out / (name + "-no-h2e-run.log")).open("w") as log:
                subprocess.run([args.qemu, str(binary), "no-h2e"],
                               stdout=log, stderr=log, timeout=20, check=True)
            print("PASS: 6 GHz association refuses missing H2E (simulated firmware/AP)")
    binary = out / "wcn7850_regulatory"
    with (out / "wcn7850_regulatory-build.log").open("w") as log:
        subprocess.run([*shlex.split(args.host_cc), "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-fno-omit-frame-pointer", "-I" + str(ROOT / "user/wifi"),
                        str(TESTS / "wcn7850_regulatory.c"), str(ROOT / "user/wifi/wcn7850_regulatory.c"),
                        str(ROOT / "user/wifi/wcn7850_protocol.c"), "-o", str(binary)],
                       stdout=log, stderr=log, check=True)
    with (out / "wcn7850_regulatory-run.log").open("w") as log:
        subprocess.run([str(binary)], stdout=log, stderr=log, timeout=30, check=True)
    print("PASS: firmware regulatory domains and association wire layout (ASan/UBSan)")
    binary = out / "wcn7850_bip"
    crypto = ROOT / "user/external/rtw89/src/compat_rtw89"
    compat = ROOT / "user/wifi/compat"
    with (out / "wcn7850_bip-build.log").open("w") as log:
        subprocess.run([*shlex.split(args.host_cc), "-O1", "-g", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I"+str(compat), "-I"+str(crypto),
                        str(TESTS/"wcn7850_bip.c"), str(compat/"wcn_bip.c"),
                        str(crypto/"rtw89_crypto.c"), "-o", str(binary)],
                       stdout=log, stderr=log, check=True)
    with (out / "wcn7850_bip-run.log").open("w") as log:
        subprocess.run([str(binary)], stdout=log, stderr=log, timeout=10, check=True)
    print("PASS: BIP-CMAC known vector and IGTK replay lifecycle (ASan/UBSan)")
    binary = out / "wcn7850_daemon"
    with (out / "wcn7850_daemon-build.log").open("w") as log:
        subprocess.run([*shlex.split(args.host_cc), "-std=gnu11", "-O1", "-g", "-pthread",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                        "-I"+str(ROOT/"user/wifi"), "-I"+str(ROOT/"kernel/include"),
                        str(TESTS/"wcn7850_daemon.c"), str(ROOT/"user/wifi/wcn7850_regulatory.c"),
                        "-o", str(binary)],
                       stdout=log, stderr=log, check=True)
    with (out / "wcn7850_daemon-run.log").open("w") as log:
        subprocess.run([str(binary)], stdout=log, stderr=log, timeout=10, check=True)
    print("PASS: production daemon fatal-error recovery and authentication retry (ASan/UBSan)")


if __name__ == "__main__":
    main()
