#!/usr/bin/env python3
"""Exercise the production WCN service broker across station generations.

Host locks, user copies and transport calls are mocked; no host radio is used.
"""
import argparse
from pathlib import Path
import platform
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
CHIP = ROOT / "kernel/drivers/net/wireless/wcn7850"


def host_arch_include():
    m = platform.machine().lower()
    if m in ("aarch64", "arm64"):
        return ROOT / "kernel/arch/aarch64/include"
    if m == "riscv64":
        return ROOT / "kernel/arch/riscv64/include"
    return ROOT / "kernel/arch/x86_64/include"


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--cc", default="cc")
    args = parser.parse_args()
    out = args.out.resolve()
    headers = out / "include/core"
    headers.mkdir(parents=True, exist_ok=True)
    (headers / "lock.h").write_text('''#pragma once
#include "core/types.h"
typedef struct { int locked; } spinlock_t;
#define SPINLOCK_INIT {0}
uint64_t spin_lock_irqsave(spinlock_t *);
void spin_unlock_irqrestore(spinlock_t *, uint64_t);
''')
    (headers / "klog.h").write_text('#pragma once\n#define klog_event(...) ((void)0)\n#define kinfo(...) ((void)0)\n')
    (headers / "sync.h").unlink(missing_ok=True)
    binary = out / "wcn7850_service"
    with (out / "build.log").open("w") as log:
        subprocess.run([*shlex.split(args.cc), "-std=gnu11", "-O1", "-g", "-DCONFIG_NR_CPUS=1",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I"+str(out/"include"), "-I"+str(ROOT/"kernel/include"),
                        "-I"+str(ROOT/"kernel"), "-I"+str(CHIP),
                        "-I"+str(host_arch_include()),
                        str(Path(__file__).parent/"tests/wcn7850_service.c"), "-o", str(binary)],
                       check=True, stdout=log, stderr=log)
    with (out / "run.log").open("w") as log:
        subprocess.run([str(binary)], check=True, stdout=log, stderr=log, timeout=20)
    print("PASS: actual service ownership, dirty close, old-owner isolation and fresh regulatory/events (ASan/UBSan)")


if __name__ == "__main__":
    main()
