#!/usr/bin/env python3
"""Check shared GCC ownership and native provider vote/refcount behavior."""
import argparse
from pathlib import Path
import platform
import re
import shlex
import subprocess

ROOT=Path(__file__).resolve().parents[2]
BOARD=ROOT/"kernel/drivers/platform/surface-laptop-7"

def host_arch_flags():
    m=platform.machine().lower()
    if m in ("aarch64","arm64"):
        return ["-DCONFIG_AARCH64","-DCONFIG_LOCK_HOST_TEST=1","-I"+str(ROOT/"kernel/arch/aarch64/include")]
    if m=="riscv64":
        return ["-DCONFIG_RISCV64","-DCONFIG_LOCK_HOST_TEST=1","-I"+str(ROOT/"kernel/arch/riscv64/include")]
    return ["-DCONFIG_X86_64","-DCONFIG_LOCK_HOST_TEST=1","-I"+str(ROOT/"kernel/arch/x86_64/include")]

def main():
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument("--out",type=Path,required=True)
    parser.add_argument("--cc",default="cc")
    args=parser.parse_args()
    # These shared resources have one provider. Even a read-only consumer
    # must use its protocol, since a duplicate MMIO claim prevents probing.
    shared=((0x152000,0x152033),(0x100000,0x10001b))
    pattern=r"\{\s*(RES_MMIO|FW_RESOURCE_MEMORY),\s*(0x[0-9a-fA-F]+),\s*(0x[0-9a-fA-F]+|[0-9]+)"
    for path in (BOARD/"machine.c",BOARD/"surface_wcn.c"):
        for kind,start,last in re.findall(pattern,path.read_text()):
            first=int(start,16)
            end=int(last,0) if kind=="RES_MMIO" else first+int(last,0)-1
            if any(first<=hi and end>=lo for lo,hi in shared):
                raise RuntimeError("consumer still declares shared GCC MMIO: "+str(path))
    print("PASS: keyboard/touchscreen/touchpad/Wi-Fi no longer declare overlapping shared GCC mappings")
    out=args.out.resolve();headers=out/"include/core";headers.mkdir(parents=True,exist_ok=True)
    (headers/"klog.h").write_text('#pragma once\n#define klog_event(...) ((void)0)\n#define kinfo(...) ((void)0)\n#define kwarn(...) ((void)0)\n')
    binary=out/"surface_clocks"
    with (out/"build.log").open("w") as log:
        subprocess.run([*shlex.split(args.cc),"-std=gnu11","-O1","-g","-pthread","-DCONFIG_NR_CPUS=1",
                        "-fsanitize=address,undefined","-fno-sanitize-recover=all",
                        "-ffunction-sections","-fdata-sections","-Wl,--gc-sections",
                        "-I"+str(out/"include"),"-I"+str(ROOT/"kernel/include"),"-I"+str(ROOT/"kernel"),
                        *host_arch_flags(),"-I"+str(BOARD),
                        str(Path(__file__).parent/"tests/surface_clocks.c"),"-o",str(binary)],
                       check=True,stdout=log,stderr=log)
    with (out/"run.log").open("w") as log:
        subprocess.run([str(binary)],check=True,stdout=log,stderr=log,timeout=30)
    print("PASS: generic clk handles share GCC votes, preserve firmware bits, retain failed writes, and read GPLL0")

if __name__=="__main__":main()
