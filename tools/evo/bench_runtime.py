#!/usr/bin/env python3
"""Reproducible x86_64 KVM runtime profiler and interleaved A/B benchmark runner.

Runs real A20OS userland workloads inside QEMU/KVM (one clean boot + scratch
disk copy per workload) and brackets every workload with /proc/a20/perf and
/proc/a20/lock_contention resets so numbers reflect only the workload window.

Usage:
  # Profile a single built image (e.g. Gen-1 baseline):
  tools/evo/docker-run.sh --kvm -- python3 tools/evo/bench_runtime.py \
      --build-dir build/evo-kvm-gen1 --smp 4 --out tools/evo/baselines/gen-1-runtime-x86_64.json

  # Interleaved paired comparison (A, B, B, A):
  tools/evo/docker-run.sh --kvm -- python3 tools/evo/bench_runtime.py \
      --compare build/evo-kvm-gen1 build/evo-kvm-gen2 --smp 4 --pairs 2
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]

WORKLOADS: Dict[str, Dict[str, str]] = {
    "mm_bench": {
        "cmd": "mm_bench",
        "marker": "MM_BENCH phase_b",
    },
    "exec_bench": {
        "cmd": "exec_bench 120 3 /bin/true",
        "marker": "EXEC_BENCH:",
    },
    "vfs_bench": {
        "cmd": "vfs_bench",
        "marker": "VFS_BENCH: phase=unlink",
    },
    "mm_stress": {
        "cmd": "mm_stress",
        "marker": "MM_STRESS: PASS",
    },
    "sched_stress": {
        "cmd": "sched_stress",
        "marker": "SCHED_STRESS: PASS",
    },
    "futex_stress": {
        "cmd": "futex_stress",
        "marker": "FUTEX_STRESS: PASS",
    },
    "vfs_concurrency": {
        "cmd": "vfs_concurrency",
        "marker": "VFS_CONC: PASS",
    },
    "signal_bench": {
        "cmd": "signal_bench",
        "marker": "SIGNAL_BENCH",
    },
    "procfs_stress": {
        "cmd": "procfs_stress",
        "marker": "PROCFS_STRESS: PASS",
    },
    "net_stress": {
        "cmd": "net_stress_test",
        "marker": "NET_STRESS_TEST: PASS",
    },
}

DEFAULT_WORKLOADS = [
    "mm_bench",
    "exec_bench",
    "vfs_bench",
    "mm_stress",
    "sched_stress",
    "futex_stress",
    "vfs_concurrency",
    "procfs_stress",
]

PANIC_MARKERS = ("Kernel panic", "PANIC:", "LOCK-STALL", "UBSAN:", "DOUBLE FAULT", "GENERAL PROTECTION")


def resolve_qemu_argv(build_dir: str, smp: int, abi: str = "linux") -> List[str]:
    cmd = [
        "make", "--no-print-directory",
        "ARCH=x86_64", f"ABI={abi}", f"NR_CPUS={smp}", "BRINGUP=0",
        f"BUILD_DIR={build_dir}", "_qemu_argv",
    ]
    out = subprocess.check_output(cmd, cwd=REPO_ROOT, text=True)
    for line in out.splitlines():
        s = line.strip()
        if "qemu-system-x86_64" in s:
            argv = shlex.split(s)
            if "-accel" in argv:
                idx = argv.index("-accel")
                if idx + 1 < len(argv) and "kvm" in argv[idx + 1] and "-cpu" not in argv:
                    argv[idx + 2:idx + 2] = ["-cpu", "host"]
            return argv
    raise RuntimeError(f"failed to resolve qemu-system-x86_64 argv from make _qemu_argv:\n{out}")


def extract_between(text: str, start_tok: str, end_tok: str) -> str:
    # Match lines starting with the token (avoid matching the echoed command string)
    m = re.search(
        r"(?:^|\n)" + re.escape(start_tok) + r"\r?\n(.*?)\r?\n" + re.escape(end_tok) + r"(?:\r?\n|$)",
        text,
        flags=re.S,
    )
    return m.group(1) if m else ""


def parse_perf(block: str) -> Dict[str, int]:
    out: Dict[str, int] = {}
    for line in block.splitlines():
        line = line.strip()
        if ":" not in line:
            continue
        k, v = line.split(":", 1)
        k = k.strip()
        v = v.strip().split()[0] if v.strip() else ""
        if v.isdigit():
            iv = int(v)
            if iv != 0:
                out[k] = iv
    return out


def parse_lock_contention(block: str) -> Dict[str, Any]:
    locks: List[Dict[str, Any]] = []
    call_sites: List[str] = []
    in_sites = False
    for raw in block.splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#") or "call site" in line.lower() or "caller" in line.lower():
            if "site" in line.lower() or "caller" in line.lower():
                in_sites = True
            continue
        if in_sites:
            call_sites.append(line)
            continue
        # Parse key=val or tabular lock lines
        kv = dict(re.findall(r"([A-Za-z0-9_]+)=([0-9]+)", line))
        if kv:
            name = line.split()[0].rstrip(":")
            contended = int(kv.get("contended", kv.get("contentions", "0")))
            acquires = int(kv.get("acquires", kv.get("acq", "0")))
            if contended > 0 or acquires > 0:
                entry: Dict[str, Any] = {"lock": name}
                for k, v in kv.items():
                    entry[k] = int(v)
                locks.append(entry)
        else:
            parts = line.split()
            if len(parts) >= 3 and parts[1].isdigit() and parts[2].isdigit():
                acq, cont = int(parts[1]), int(parts[2])
                if cont > 0 or acq > 0:
                    entry = {"lock": parts[0], "acquires": acq, "contended": cont}
                    if len(parts) >= 4 and parts[3].isdigit():
                        entry["col3"] = int(parts[3])
                    if len(parts) >= 5 and parts[4].isdigit():
                        entry["col4"] = int(parts[4])
                    locks.append(entry)
    locks.sort(key=lambda d: (d.get("contended", 0), d.get("acquires", 0)), reverse=True)
    return {
        "top_locks": locks[:15],
        "top_call_sites": call_sites[:20],
    }


def parse_guest_metrics(workload: str, output: str) -> Dict[str, Any]:
    metrics: Dict[str, Any] = {}
    for line in output.splitlines():
        s = line.strip()
        if s.startswith("MM_BENCH phase_a"):
            for k, v in re.findall(r"([a-z0-9_]+)=([0-9-]+)", s):
                metrics[f"phase_a_{k}"] = int(v)
        elif s.startswith("MM_BENCH phase_b"):
            for k, v in re.findall(r"([a-z0-9_]+)=([0-9-]+)", s):
                metrics[f"phase_b_{k}"] = int(v)
        elif s.startswith("EXEC_BENCH:"):
            for k, v in re.findall(r"([a-z0-9_]+)=([0-9-]+)", s):
                metrics[f"exec_{k}"] = int(v)
        elif s.startswith("EXEC_BENCH_ROUND:"):
            m_med = re.search(r"median_ns=([0-9]+)", s)
            if m_med:
                metrics.setdefault("round_medians_ns", []).append(int(m_med.group(1)))
        elif s.startswith("VFS_BENCH:"):
            m_phase = re.search(r"phase=([A-Za-z0-9_]+)", s)
            if m_phase:
                ph = m_phase.group(1)
                for k, v in re.findall(r"(ns_total|ns_per_op|p50|p99|max)=([0-9]+)", s):
                    metrics[f"vfs_{ph}_{k}"] = int(v)
        elif "SIGNAL_BENCH" in s:
            for k, v in re.findall(r"([a-z0-9_]+)=([0-9]+)", s):
                metrics[f"signal_{k}"] = int(v)
    if "round_medians_ns" in metrics and "exec_best_median_ns" not in metrics:
        metrics["exec_best_median_ns"] = min(metrics["round_medians_ns"])
    return metrics


def run_workload(
    build_dir: str,
    workload: str,
    smp: int,
    timeout_s: float,
    log_dir: Optional[Path] = None,
) -> Dict[str, Any]:
    spec = WORKLOADS[workload]
    argv = resolve_qemu_argv(build_dir, smp)

    # Copy fat32.img to a scratch file so each boot starts from clean disk state
    tmp_dir = Path(tempfile.mkdtemp(prefix=f"a20-bench-{workload}-"))
    try:
        patched_argv: List[str] = []
        for tok in argv:
            if tok.startswith("file=") and "fat32.img" in tok:
                m = re.match(r"file=([^,]+)(.*)", tok)
                if m:
                    src = REPO_ROOT / m.group(1)
                    dst = tmp_dir / "fat32.img"
                    shutil.copy2(src, dst)
                    tok = f"file={dst}{m.group(2)}"
            patched_argv.append(tok)

        log_path = (log_dir / f"{workload}.log") if log_dir else (tmp_dir / f"{workload}.log")
        log_path.parent.mkdir(parents=True, exist_ok=True)

        script = (
            "echo stop > /proc/a20/perf 2>/dev/null; "
            "echo start > /proc/a20/perf 2>/dev/null; "
            "echo reset > /proc/a20/lock_contention 2>/dev/null; "
            "echo @@BENCH_START@@; "
            f"{spec['cmd']}; "
            "__rc=$?; "
            "echo stop > /proc/a20/perf 2>/dev/null; "
            "echo @@BENCH_END@@ rc=$__rc; "
            "echo @@PERF_BEGIN@@; cat /proc/a20/perf 2>/dev/null; echo @@PERF_END@@; "
            "echo @@LOCK_BEGIN@@; cat /proc/a20/lock_contention 2>/dev/null; echo @@LOCK_END@@; "
            "poweroff\n"
        )

        t_boot0 = time.monotonic()
        t_cmd_sent: Optional[float] = None
        t_start_seen: Optional[float] = None
        t_end_seen: Optional[float] = None
        timed_out = False

        with log_path.open("wb") as fh:
            proc = subprocess.Popen(
                patched_argv,
                cwd=REPO_ROOT,
                stdin=subprocess.PIPE,
                stdout=fh,
                stderr=subprocess.STDOUT,
            )
            assert proc.stdin is not None
            try:
                while True:
                    now = time.monotonic()
                    if now - t_boot0 > timeout_s:
                        timed_out = True
                        proc.kill()
                        proc.wait()
                        break
                    if proc.poll() is not None:
                        break
                    time.sleep(0.02)
                    try:
                        text = log_path.read_text(errors="replace")
                    except OSError:
                        continue
                    if t_cmd_sent is None and (re.search(r"(?:^|\n)(?:/ # |# )", text)):
                        proc.stdin.write(script.encode("utf-8"))
                        proc.stdin.flush()
                        t_cmd_sent = time.monotonic()
                    if t_cmd_sent is not None and t_start_seen is None:
                        if re.search(r"(?:^|\n)@@BENCH_START@@\r?\n", text):
                            t_start_seen = time.monotonic()
                    if t_start_seen is not None and t_end_seen is None:
                        if re.search(r"(?:^|\n)@@BENCH_END@@ rc=", text):
                            t_end_seen = time.monotonic()
            finally:
                try:
                    proc.stdin.close()
                except OSError:
                    pass
                if proc.poll() is None:
                    proc.wait(timeout=10)

        text = log_path.read_text(errors="replace")
        bench_body = extract_between(text, "@@BENCH_START@@", "@@BENCH_END@@")
        # Also match @@BENCH_END@@ rc=N line
        m_body = re.search(
            r"(?:^|\n)@@BENCH_START@@\r?\n(.*?)\r?\n@@BENCH_END@@ rc=([0-9]+)",
            text,
            flags=re.S,
        )
        rc: Optional[int] = None
        if m_body:
            bench_body = m_body.group(1)
            rc = int(m_body.group(2))

        perf_block = extract_between(text, "@@PERF_BEGIN@@", "@@PERF_END@@")
        lock_block = extract_between(text, "@@LOCK_BEGIN@@", "@@LOCK_END@@")

        panics = [m for m in PANIC_MARKERS if m in text]
        marker_ok = spec["marker"] in bench_body or spec["marker"] in text
        wall_s = (
            round(t_end_seen - t_start_seen, 4)
            if (t_start_seen is not None and t_end_seen is not None)
            else None
        )
        boot_s = round(t_cmd_sent - t_boot0, 3) if t_cmd_sent is not None else None

        res: Dict[str, Any] = {
            "workload": workload,
            "cmd": spec["cmd"],
            "ok": (not timed_out) and (not panics) and marker_ok and (rc == 0),
            "rc": rc,
            "marker_seen": marker_ok,
            "timed_out": timed_out,
            "panics": panics,
            "boot_s": boot_s,
            "wall_s": wall_s,
            "guest_metrics": parse_guest_metrics(workload, bench_body),
            "perf": parse_perf(perf_block),
            "lock_contention": parse_lock_contention(lock_block),
        }
        if not res["ok"]:
            res["tail"] = text[-2000:]
        return res
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def summarize_profile(results: List[Dict[str, Any]]) -> None:
    print("\n=== A20OS KVM Runtime Profile Summary ===")
    print(f"{'Workload':<18} {'OK':<5} {'Wall(s)':>8} {'Key Guest Metrics / Top Contended Locks'}")
    print("-" * 100)
    for r in results:
        ok = "PASS" if r["ok"] else "FAIL"
        ws = f"{r['wall_s']:.3f}" if r["wall_s"] is not None else "N/A"
        gm = r["guest_metrics"]
        notes: List[str] = []
        if "phase_a_ns" in gm:
            notes.append(f"madv_128M={gm['phase_a_ns']/1e6:.1f}ms(lookups={gm.get('phase_a_lookups',0)},steps={gm.get('phase_a_lookup_steps',0)})")
        if "phase_b_mean_ns" in gm or "phase_b_best_ns" in gm:
            b = gm.get("phase_b_best_ns", gm.get("phase_b_min_ns", 0))
            notes.append(f"churn_best={b/1e6:.1f}ms")
        if "exec_best_median_ns" in gm:
            notes.append(f"exec_med={gm['exec_best_median_ns']/1e3:.1f}us")
        for ph in ("create", "read", "stat", "rename", "unlink"):
            k = f"vfs_{ph}_ns_per_op"
            if k in gm:
                notes.append(f"{ph}={gm[k]/1e3:.1f}us")
        top_locks = r["lock_contention"].get("top_locks", [])
        if top_locks:
            lk = top_locks[0]
            notes.append(f"top_lock={lk['lock']}(cont={lk.get('contended',0)}/{lk.get('acquires',0)})")
        print(f"{r['workload']:<18} {ok:<5} {ws:>8} {' | '.join(notes)}")


def compare_pairs(
    base_dir: str,
    cand_dir: str,
    workloads: List[str],
    smp: int,
    pairs: int,
    timeout_s: float,
) -> Dict[str, Any]:
    # Interleaved A, B, B, A per pair to cancel drift
    order = ["base", "cand", "cand", "base"] * pairs
    raw: Dict[str, Dict[str, List[Dict[str, Any]]]] = {
        w: {"base": [], "cand": []} for w in workloads
    }
    for w in workloads:
        for idx, side in enumerate(order):
            bdir = base_dir if side == "base" else cand_dir
            print(f"[compare] {w} run {idx + 1}/{len(order)} ({side}: {bdir})", flush=True)
            res = run_workload(bdir, w, smp, timeout_s)
            raw[w][side].append(res)
            if not res["ok"]:
                print(f"  !! FAILED: rc={res['rc']} timed_out={res['timed_out']} panics={res['panics']}", flush=True)

    summary: Dict[str, Any] = {}
    print("\n=== Paired A/B Comparison (Interleaved A,B,B,A) ===")
    print(f"{'Workload':<18} {'Base med(s)':>11} {'Cand med(s)':>11} {'Speedup':>9} {'Status'}")
    print("-" * 68)
    for w in workloads:
        b_walls = [r["wall_s"] for r in raw[w]["base"] if r["wall_s"] is not None and r["ok"]]
        c_walls = [r["wall_s"] for r in raw[w]["cand"] if r["wall_s"] is not None and r["ok"]]
        b_ok = all(r["ok"] for r in raw[w]["base"])
        c_ok = all(r["ok"] for r in raw[w]["cand"])
        b_med = statistics.median(b_walls) if b_walls else None
        c_med = statistics.median(c_walls) if c_walls else None
        speedup = (b_med / c_med) if (b_med and c_med) else None
        status = "PASS" if (b_ok and c_ok) else "FAIL"
        summary[w] = {
            "base_ok": b_ok,
            "cand_ok": c_ok,
            "base_wall_samples_s": b_walls,
            "cand_wall_samples_s": c_walls,
            "base_wall_median_s": round(b_med, 4) if b_med is not None else None,
            "cand_wall_median_s": round(c_med, 4) if c_med is not None else None,
            "speedup": round(speedup, 3) if speedup is not None else None,
            "base_runs": raw[w]["base"],
            "cand_runs": raw[w]["cand"],
        }
        bs = f"{b_med:.3f}" if b_med is not None else "N/A"
        cs = f"{c_med:.3f}" if c_med is not None else "N/A"
        sp = f"{speedup:.2f}x" if speedup is not None else "N/A"
        print(f"{w:<18} {bs:>11} {cs:>11} {sp:>9} {status}")
    return {"base_dir": base_dir, "cand_dir": cand_dir, "smp": smp, "pairs": pairs, "workloads": summary}


def main() -> int:
    ap = argparse.ArgumentParser(description="A20OS x86_64 KVM runtime profiler & paired benchmark")
    ap.add_argument("--build-dir", help="Single build directory to profile")
    ap.add_argument("--compare", nargs=2, metavar=("BASE_DIR", "CAND_DIR"), help="Interleaved A/B comparison")
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--pairs", type=int, default=1, help="Pairs of (A,B,B,A) for --compare")
    ap.add_argument("--workloads", default=",".join(DEFAULT_WORKLOADS))
    ap.add_argument("--timeout", type=float, default=180.0)
    ap.add_argument("--log-dir", help="Optional directory to persist raw guest logs")
    ap.add_argument("--out", help="Write JSON output to path")
    args = ap.parse_args()

    workloads = [w.strip() for w in args.workloads.split(",") if w.strip()]
    for w in workloads:
        if w not in WORKLOADS:
            ap.error(f"unknown workload {w!r}; valid: {', '.join(sorted(WORKLOADS))}")

    log_dir = Path(args.log_dir) if args.log_dir else None

    if args.compare:
        payload = compare_pairs(args.compare[0], args.compare[1], workloads, args.smp, args.pairs, args.timeout)
        all_ok = all(v["base_ok"] and v["cand_ok"] for v in payload["workloads"].values())
    elif args.build_dir:
        results = []
        for w in workloads:
            print(f"[profile] running {w} on {args.build_dir} (SMP={args.smp})...", flush=True)
            r = run_workload(args.build_dir, w, args.smp, args.timeout, log_dir=log_dir)
            results.append(r)
            if not r["ok"]:
                print(f"  !! FAILED: rc={r['rc']} marker={r['marker_seen']} timed_out={r['timed_out']} panics={r['panics']}", flush=True)
        summarize_profile(results)
        payload = {
            "build_dir": args.build_dir,
            "commit": subprocess.check_output(["git", "rev-parse", "--short=12", "HEAD"], cwd=REPO_ROOT, text=True).strip(),
            "smp": args.smp,
            "results": results,
        }
        all_ok = all(r["ok"] for r in results)
    else:
        ap.error("provide either --build-dir or --compare BASE CAND")

    if args.out:
        out_p = Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote runtime profile to {args.out}")

    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
