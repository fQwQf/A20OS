#!/usr/bin/env python3
"""Test Surface WCN platform sequencing and real QEMU SMMUv3 DMA isolation.

These tests do not boot the Surface or establish a radio/network connection.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "kernel/drivers/platform/surface-laptop-7"
CHIP = ROOT / "kernel/drivers/net/wireless/wcn7850"
TESTS = Path(__file__).resolve().parent / "tests"


def verify_linux(source):
    phy = source / "drivers/phy/qualcomm"
    text = (phy / "phy-qcom-qmp-pcie.c").read_text()
    macros = {}
    for header in phy.glob("phy-qcom-qmp*.h"):
        for key, value in re.findall(r"^#define\s+(\w+)\s+(0x[0-9a-fA-F]+)\s*(?:/\*.*)?$",
                                     header.read_text(), re.M):
            if key in macros and macros[key] != int(value, 16):
                raise ValueError("conflicting Linux register definition: " + key)
            macros[key] = int(value, 16)
    want = []
    for name, base in (("serdes", 0), ("tx", 0xe00), ("rx", 0x1000),
                       ("tx", 0x1600), ("rx", 0x1800), ("pcs", 0x200), ("pcs_misc", 0x600)):
        body = re.search(r"static const struct qmp_phy_init_tbl sm8550_qmp_gen3x2_pcie_" +
                         name + r"_tbl\[\] = \{(.*?)\n\};", text, re.S).group(1)
        want.extend((base + macros[reg], int(value, 16)) for reg, value in
                    re.findall(r"QMP_PHY_INIT_CFG\((\w+), (0x[0-9a-f]+)\)", body))
    actual = [(int(a, 16), int(b, 16)) for a, b in re.findall(
        r"\{(0x[0-9a-f]+), (0x[0-9a-f]+)\}", (ROOT / "kernel/drivers/platform/surface-laptop-7/pcie_phy_table.h").read_text())]
    if actual != want:
        raise ValueError("Surface PHY table differs from the selected Linux gen3x2 table")
    print(f"PASS: {len(actual)} PHY register writes match Linux gen3x2 tables in both-lane order")


def verify_reo_linux(source):
    ath = source / "drivers/net/wireless/ath/ath12k"
    desc = (ath/"wifi7/hal_desc.h").read_text()
    for name, value in (("HAL_REO_UPDATE_RX_REO_QUEUE",339),("HAL_REO_UPDATE_RX_REO_QUEUE_STATUS",172)):
        if not re.search(r"\b"+name+r"\s*=\s*"+str(value)+r"\b",desc):
            raise ValueError("Linux REO tag changed: "+name)
    for name, bit in (("HAL_REO_CMD_HDR_INFO0_STATUS_REQUIRED",16),
                      ("HAL_REO_UPD_RX_QUEUE_INFO0_UPD_BA_WINDOW_SIZE",18),
                      ("HAL_REO_UPD_RX_QUEUE_INFO0_UPD_SSN",26)):
        if not re.search(r"#define\s+"+name+r"\s+BIT\("+str(bit)+r"\)",desc):
            raise ValueError("Linux REO field changed: "+name)
    for name, high, low in (("HAL_REO_UPD_RX_QUEUE_INFO2_BA_WINDOW_SIZE",9,0),
                            ("HAL_REO_UPD_RX_QUEUE_INFO2_SSN",24,13),
                            ("HAL_REO_STATUS_HDR_INFO0_EXEC_STATUS",27,26)):
        if not re.search(r"#define\s+"+name+r"\s+GENMASK\("+str(high)+r",\s*"+str(low)+r"\)",desc):
            raise ValueError("Linux REO mask changed: "+name)
    body = re.search(r"struct hal_reo_update_rx_queue \{(.*?)\} __packed;",desc,re.S).group(1)
    if len(re.findall(r"__le32\s+\w+;",body))!=4 or "pn[4]" not in body or "struct hal_reo_cmd_hdr cmd;" not in body:
        raise ValueError("Linux REO update descriptor layout changed")
    print("PASS: REO TLV tags, window/SSN/status bitfields and command layout match Linux wifi7 HAL")


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--linux-source", type=Path, required=True)
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--case", action="append", choices=("platform","smmuv3","pcie_root","chip_reset","mhi_boot","qmi_boot","ce_msi","bringup","cookie","htc","htt","reo_queue","rx_scatter","init_stage"))
    args = parser.parse_args()
    verify_linux(args.linux_source.resolve())
    if not args.case or "reo_queue" in args.case:
        verify_reo_linux(args.linux_source.resolve())
    out = args.out.resolve()
    includes = out / "include"
    files = {
        "core/klog.h": '#pragma once\n#define KLOG_INFO 1\n#define KLOG_WARN 0\n#ifndef _STDIO_H\nvoid printf(const char*,...);\n#endif\nvoid klog(int,const char*,...);\n#define klog_event(level, facility, ...) klog(level,__VA_ARGS__)\n#define kinfo(...) klog(1,__VA_ARGS__)\n#define kwarn(...) klog(0,__VA_ARGS__)\n',
        "core/string.h": '#include <string.h>\n',
        "core/timer.h": '#pragma once\n#include "core/types.h"\n#define MS_TO_TICKS(ms) ((uint64_t)(ms))\n#define TICKS_PER_SEC 1000\nuint64_t timer_get_ticks(void);\n',
        "proc/proc.h": '#pragma once\n#include "core/types.h"\nvoid proc_sleep_until(uint64_t wake_time);\n',
        "drivers/bus/platform_bus.h": '#pragma once\n#include "core/types.h"\ntypedef struct platform_device platform_device_t;\n',
        "drivers/core/driver_hwapi.h": '#pragma once\n#include "core/types.h"\n#include "drivers/dma/dma_buffer.h"\n#include "core/defs.h"\n#define ALIGNED(n) __attribute__((aligned(n)))\n#define DMA_MASK_32BIT 0xffffffffULL\nint dma_set_mask(struct device*,uint64_t);\nvoid dma_sync_for_device(void*,size_t);\nvoid dma_sync_for_cpu(void*,size_t);\nvoid udelay(unsigned);\n',
    }
    for filename, content in files.items():
        path = includes / filename
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    common = [args.cc, "-std=gnu11", "-g", "-O1",
              "-I" + str(includes), "-I" + str(BOARD), "-I" + str(CHIP), "-I" + str(ROOT / "kernel/include"),
              "-I" + str(ROOT / "kernel"),
              "-I" + str(ROOT / "kernel/arch/aarch64/include"),
              "-DCONFIG_AARCH64", "-DCONFIG_NR_CPUS=1"]
    for name, units in (("platform", ("surface_wcn_mmio_policy", "surface_wcn_power", "surface_wcn_platform")),
                        ("smmuv3", ("surface_wcn_mmio_policy", "surface_pcie_smmu")),
                        ("pcie_root", ("surface_wcn_pcie",)),
                        ("chip_reset", ("wcn7850_reset", "wcn7850_hal")),
                        ("mhi_boot", ("wcn7850_mhi",)),
                        ("qmi_boot", ("wcn7850_qmi", "wcn7850_qrtr", "wcn7850_ce")),
                        ("ce_msi", ("wcn7850_ce",)),
                        ("bringup", ("wcn7850_dp", "wcn7850_wmi")),
                        ("cookie", ("wcn7850_cc", "wcn7850_hal")),
                        ("htc", ("wcn7850_htc",)),
                        ("htt", ("wcn7850_htc", "wcn7850_htt")),
                        ("reo_queue", ("wcn7850_reo",)),
                        ("rx_scatter", ())):
        if args.case and name not in args.case:
            continue
        binary = out / ("wcn7850_" + name)
        with (out / (name + "-build.log")).open("w") as log:
            subprocess.run([*common, "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                            str(TESTS / ("wcn7850_" + name + ".c")),
                            *([] if name == "ce_msi" else [str(BOARD / "wcn7850_bus.c")]),
                            *[str((CHIP if unit.startswith("wcn7850_") else BOARD) / (unit + ".c")) for unit in units],
                            "-o", str(binary)], stdout=log, stderr=log, check=True)
        command = [str(binary)]
        if name == "smmuv3":
            bios = out / "wait.bin"
            bios.write_bytes(bytes.fromhex("7f2003d5ffffff17"))  # WFI; B -4
            command.append(str(bios))
        with (out / (name + "-run.log")).open("w") as log:
            subprocess.run(command, stdout=log, stderr=log, check=True, timeout=60)
        print("PASS: " + name + " (ASan/UBSan)")

    if args.case and "init_stage" not in args.case:
        return
    binary=out/"wcn7850_init_stage"
    wrappers=("access","open","mkdir","mount","chdir","chroot","symlink","execve","reboot")
    with (out/"init-stage-build.log").open("w") as log:
        subprocess.run([args.cc,"-std=gnu11","-O1","-g","-ffunction-sections","-fdata-sections",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all","-I"+str(ROOT/"user/init_common"),
                        str(TESTS/"wcn7850_init_stage.c"),"-Wl,--gc-sections",
                        *["-Wl,--wrap="+name for name in wrappers],"-o",str(binary)],
                       check=True,stdout=log,stderr=log)
    for radio in ("wcn7850d","rtw89d"):
        with tempfile.TemporaryDirectory(prefix="a20-init-stage-") as fixture:
            with (out/("init-stage-"+radio+"-run.log")).open("w") as log:
                subprocess.run([str(binary),fixture,radio],check=True,stdout=log,stderr=log,timeout=10)
    print("PASS: actual PID1 stages WCN and Legion services before distro init (ASan/UBSan)")


if __name__ == "__main__":
    main()
