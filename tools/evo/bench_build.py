#!/usr/bin/env python3
"""Measure A20OS build-system latency and ELF footprint reproducibly.

Runs inside the A20OS build container (via tools/evo/docker-run.sh) and records:
  - clean kernel-only build wall time (with CCACHE_DISABLE=1 for true compile cost)
  - no-op `make kernel-only` wall time (median of N runs, exposes Makefile parse/shell/stamp bloat)
  - single C-file incremental rebuild time
  - single Rust-file incremental rebuild time
  - ELF section sizes (.text, .rodata, .data, .bss) for built kernel
  - per-arch parse time (`make -n ARCH=<arch> kernel-only`) across x86_64, aarch64, riscv64
"""

from __future__ import annotations

import argparse
import json
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, List

REPO_ROOT = Path(__file__).resolve().parents[2]


def run_timed(cmd: List[str], env: Dict[str, str]) -> float:
    t0 = time.perf_counter()
    p = subprocess.run(cmd, cwd=REPO_ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    dt = time.perf_counter() - t0
    if p.returncode != 0:
        sys.stderr.write(f"FAILED ({p.returncode}): {' '.join(cmd)}\n")
        sys.stderr.write(p.stdout[-4000:] + "\n")
        raise RuntimeError(f"command failed: {' '.join(cmd)}")
    return dt


def read_elf_sections(elf_path: Path) -> Dict[str, int]:
    out = subprocess.check_output(["readelf", "-S", "-W", str(elf_path)], text=True)
    sections: Dict[str, int] = {}
    for ln in out.splitlines():
        parts = ln.split()
        # Format: [Nr] Name Type Addr Off Size ES Flg Lk Inf Al
        if len(parts) >= 7 and parts[0].startswith("[") and parts[0].endswith("]"):
            name = parts[1]
            if name in {".text", ".rodata", ".data", ".bss", ".init.text"}:
                sections[name] = int(parts[5], 16)
        elif len(parts) >= 8 and parts[0] == "[" and parts[1].endswith("]"):
            name = parts[2]
            if name in {".text", ".rodata", ".data", ".bss", ".init.text"}:
                sections[name] = int(parts[6], 16)
    sections["file_bytes"] = elf_path.stat().st_size
    return sections


def main() -> int:
    ap = argparse.ArgumentParser(description="Benchmark A20OS build timings and ELF footprint")
    ap.add_argument("--arch", default="x86_64")
    ap.add_argument("--jobs", type=int, default=int(os.environ.get("A20_BUILD_JOBS", "3")))
    ap.add_argument("--noop-runs", type=int, default=5)
    ap.add_argument("--build-dir", default="build/evo-bench-x86_64")
    ap.add_argument("--skip-clean", action="store_true")
    ap.add_argument("--make-var", action="append", default=[], help="Extra KEY=VAL passed to make")
    ap.add_argument("--out", help="Write JSON output path")
    args = ap.parse_args()

    env = os.environ.copy()
    env["LC_ALL"] = "C"

    base_args = [
        "make",
        f"ARCH={args.arch}",
        f"BUILD_DIR={args.build_dir}",
        f"-j{args.jobs}",
    ] + args.make_var

    result: Dict[str, object] = {
        "arch": args.arch,
        "jobs": args.jobs,
        "build_dir": args.build_dir,
        "commit": subprocess.check_output(["git", "rev-parse", "--short=12", "HEAD"], cwd=REPO_ROOT, text=True).strip(),
    }

    # 1. Dry-run parse latency across core architectures (measures Makefile parse + $(shell ...) overhead)
    parse_times: Dict[str, Dict[str, float]] = {}
    for a in ("x86_64", "aarch64", "riscv64"):
        samples = []
        for _ in range(3):
            dt = run_timed(["make", "-n", f"ARCH={a}", f"BUILD_DIR={args.build_dir}-{a}", "kernel-only"], env)
            samples.append(round(dt, 4))
        parse_times[a] = {
            "samples_s": samples,
            "median_s": round(statistics.median(samples), 4),
        }
    result["make_dryrun_parse"] = parse_times

    # 2. Clean kernel-only build (ccache disabled for true uncached baseline)
    bdir = REPO_ROOT / args.build_dir
    if not args.skip_clean:
        subprocess.run(["rm", "-rf", str(bdir)], check=True)
        uncached_env = env.copy()
        uncached_env["CCACHE_DISABLE"] = "1"
        clean_s = run_timed(base_args + ["kernel-only"], uncached_env)
        result["clean_kernel_only_s"] = round(clean_s, 3)

    # 3. No-op incremental `make kernel-only` (measures stamp/shell overhead)
    noop_samples = []
    for _ in range(args.noop_runs):
        noop_samples.append(round(run_timed(base_args + ["kernel-only"], env), 4))
    result["noop_kernel_only"] = {
        "samples_s": noop_samples,
        "median_s": round(statistics.median(noop_samples), 4),
    }

    # 4. Single C-file incremental rebuild (touch kernel/main.c mtime via os.utime and restore)
    c_target = REPO_ROOT / "kernel/main.c"
    c_stat = c_target.stat()
    try:
        os.utime(c_target, None)
        inc_c_s = run_timed(base_args + ["kernel-only"], env)
    finally:
        os.utime(c_target, (c_stat.st_atime, c_stat.st_mtime))
    result["incr_single_c_s"] = round(inc_c_s, 3)

    # 5. Single Rust-file incremental rebuild (touch kernel/security/landlock.rs and restore)
    rs_target = REPO_ROOT / "kernel/security/landlock.rs"
    rs_stat = rs_target.stat()
    try:
        os.utime(rs_target, None)
        inc_rs_s = run_timed(base_args + ["kernel-only"], env)
    finally:
        os.utime(rs_target, (rs_stat.st_atime, rs_stat.st_mtime))
    result["incr_single_rs_s"] = round(inc_rs_s, 3)

    # 6. ELF footprint
    elf_path = bdir / "kernel.elf"
    if elf_path.is_file():
        result["elf_sections"] = read_elf_sections(elf_path)

    text = json.dumps(result, indent=2)
    print(text)
    if args.out:
        out_p = Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(text + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
