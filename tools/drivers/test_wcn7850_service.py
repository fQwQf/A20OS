#!/usr/bin/env python3
"""Exercise the production WCN service broker across station generations.

Host locks, user copies and transport calls are mocked; no host radio is used.
"""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "kernel/arch/aarch64/boards/surface-laptop-7"


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--out", type=Path, required=True)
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
    (headers / "klog.h").write_text('#pragma once\n#define kinfo(...) ((void)0)\n')
    (headers / "sync.h").unlink(missing_ok=True)
    binary = out / "wcn7850_service"
    with (out / "build.log").open("w") as log:
        subprocess.run(["cc", "-std=gnu11", "-O1", "-g", "-DCONFIG_SURFACE_DRIVERS", "-DCONFIG_NR_CPUS=1",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I"+str(out/"include"), "-I"+str(ROOT/"kernel/include"),
                        "-I"+str(ROOT/"kernel"), "-I"+str(BOARD),
                        "-I"+str(ROOT/"kernel/arch/aarch64/include"),
                        str(Path(__file__).parent/"tests/wcn7850_service.c"), "-o", str(binary)],
                       check=True, stdout=log, stderr=log)
    with (out / "run.log").open("w") as log:
        subprocess.run([str(binary)], check=True, stdout=log, stderr=log, timeout=20)
    print("PASS: actual service ownership, dirty close, old-owner isolation and fresh regulatory/events (ASan/UBSan)")


if __name__ == "__main__":
    main()
