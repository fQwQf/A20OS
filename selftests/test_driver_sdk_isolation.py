#!/usr/bin/env python3
"""Verify Driver SDK isolation, out-of-tree compilation, and external drop-in discovery."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[1]


class DriverSdkIsolationTests(unittest.TestCase):
    def test_scan_external_drivers_discovers_sdk_char_probe(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_mk = Path(td) / "ext.mk"
            subprocess.run(
                [
                    "python3",
                    str(REPO_ROOT / "tools/drivers/scan_external_drivers.py"),
                    "--arch",
                    "aarch64",
                    "--root",
                    str(REPO_ROOT / "drivers/external"),
                    "--out",
                    str(out_mk),
                ],
                check=True,
            )
            text = out_mk.read_text(encoding="utf-8")
            self.assertIn("EXTERNAL_DRVMOD_MODULES += sdk-char-probe.a20drv", text)
            self.assertIn("$(DRVMOD_SDK_CFLAGS)", text)
            self.assertNotIn("-Ikernel ", text)

    def test_out_of_tree_sdk_build_and_header_isolation(self) -> None:
        if not shutil.which("aarch64-linux-gnu-gcc"):
            self.skipTest("aarch64-linux-gnu-gcc not installed")

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            sdk_dir = tmp / "sdk"
            drv_dir = tmp / "ext-drv"
            drv_dir.mkdir()

            subprocess.run(
                [
                    "python3",
                    str(REPO_ROOT / "tools/drivers/export_driver_sdk.py"),
                    "--arch",
                    "aarch64",
                    "--src",
                    str(REPO_ROOT / "kernel/include/driver-sdk"),
                    "--out",
                    str(sdk_dir),
                ],
                check=True,
            )

            shutil.copy2(
                REPO_ROOT / "drivers/external/sdk-char-probe/sdk_char_probe.c",
                drv_dir / "sdk_char_probe.c",
            )
            (drv_dir / "Makefile").write_text(
                "DRIVER_NAME := sdk-char-probe\n"
                "DRIVER_SRCS := sdk_char_probe.c\n"
                "include $(DRIVER_SDK)/a20drv.mk\n",
                encoding="utf-8",
            )

            subprocess.run(
                ["make", "-C", str(drv_dir), f"DRIVER_SDK={sdk_dir}"],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )

            mod = drv_dir / "sdk-char-probe.a20drv"
            self.assertTrue(mod.is_file())

            # Verify .a20drv ELF section descriptor fields.
            sec_bin = tmp / "a20drv.sec"
            subprocess.run(
                [
                    "aarch64-linux-gnu-objcopy",
                    "-O",
                    "binary",
                    "--only-section=.a20drv",
                    str(mod),
                    str(sec_bin),
                ],
                check=True,
            )
            raw = sec_bin.read_bytes()
            self.assertEqual(len(raw), 112)
            magic, version, placement, dtype, name_raw, abi = struct.unpack(
                "<IIII32sI", raw[:52]
            )
            self.assertEqual(magic, 0x41323044)
            self.assertEqual(version, 2)
            self.assertEqual(placement, 1)
            self.assertEqual(dtype, 9)
            self.assertEqual(name_raw.split(b"\x00", 1)[0], b"sdk-char-probe")
            self.assertEqual(abi, 0x00010001)

            # Negative isolation check: kernel-internal headers must NOT be reachable.
            bad_c = drv_dir / "bad_driver.c"
            bad_c.write_text('#include "drivers/core/driver_core.h"\n', encoding="utf-8")
            bad_res = subprocess.run(
                [
                    "aarch64-linux-gnu-gcc",
                    "-std=gnu99",
                    "-ffreestanding",
                    "-nostdlib",
                    f"-I{sdk_dir / 'include'}",
                    "-c",
                    str(bad_c),
                    "-o",
                    str(tmp / "bad.o"),
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertNotEqual(bad_res.returncode, 0)

            # Package the out-of-tree .a20drv into a valid apk v2 archive.
            apk_dir = tmp / "apks"
            subprocess.run(
                [
                    "python3",
                    str(REPO_ROOT / "tools/drivers/package_driver_apk.py"),
                    str(mod),
                    "--arch",
                    "aarch64",
                    "--version",
                    "1.2.3",
                    "--outdir",
                    str(apk_dir),
                ],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            apk = apk_dir / "a20-drv-sdk-char-probe-1.2.3-r0.apk"
            self.assertTrue(apk.is_file())

    def test_sdk_v1_block_and_input_ops_compile(self) -> None:
        if not shutil.which("aarch64-linux-gnu-gcc"):
            self.skipTest("aarch64-linux-gnu-gcc not installed")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            src = tmp / "blk_input_sdk.c"
            src.write_text(
                '#include "a20_drv_sdk.h"\n'
                "static uint64_t cap(a20_sdk_dev_t d) { (void)d; return 16; }\n"
                "static int rd(a20_sdk_dev_t d, void *b, size_t c) { (void)d;(void)b;(void)c; return 0; }\n"
                "static const a20_sdk_block_ops_v1_t blk = { .struct_size = sizeof(blk), .capacity = cap };\n"
                "static const a20_sdk_input_ops_v1_t inp = { .struct_size = sizeof(inp), .read = rd };\n"
                "const a20_sdk_driver_v1_t d1 = { .struct_size = sizeof(d1), .sdk_abi = A20_DRIVER_ABI_SDK_V1, .name = \"b\", .class_type = A20_SDK_CLASS_BLOCK, .block_ops = &blk };\n"
                "const a20_sdk_driver_v1_t d2 = { .struct_size = sizeof(d2), .sdk_abi = A20_DRIVER_ABI_SDK_V1, .name = \"i\", .class_type = A20_SDK_CLASS_INPUT, .input_ops = &inp };\n",
                encoding="utf-8",
            )
            subprocess.run(
                [
                    "aarch64-linux-gnu-gcc",
                    "-std=gnu99",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-ffreestanding",
                    "-nostdlib",
                    f"-I{REPO_ROOT / 'kernel/include/driver-sdk'}",
                    "-c",
                    str(src),
                    "-o",
                    str(tmp / "blk_input_sdk.o"),
                ],
                check=True,
            )


if __name__ == "__main__":
    unittest.main()
