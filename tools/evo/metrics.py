#!/usr/bin/env python3
"""Static structural complexity and gate comparator for A20OS generational evolution.

Measures objective complexity, conciseness, and build-system bloat metrics
directly from a git revision or the current working tree, using only Python's
standard library.

Usage:
  python3 tools/evo/metrics.py --ref gen-0 --out tools/evo/baselines/gen-0-static.json
  python3 tools/evo/metrics.py --working-tree --out /tmp/cand.json
  python3 tools/evo/metrics.py --compare tools/evo/baselines/gen-0-static.json /tmp/cand.json
  python3 tools/evo/metrics.py --compare base.json cand.json --gate-strict
"""

from __future__ import annotations

import argparse
import collections
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]

C_EXTS = {".c", ".h"}
RS_EXTS = {".rs"}
ASM_EXTS = {".S", ".s"}
CODE_EXTS = C_EXTS | RS_EXTS | ASM_EXTS

# Strip C/Rust comments for SLOC & branch counting without choking on strings.
COMMENT_RE = re.compile(
    r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*[\s\S]*?\*/'
)
BRANCH_RE = re.compile(
    r"\b(?:if|for|while|case|match|catch)\b|&&|\|\||\?(?!\s*:|\s*\.)"
)
IMPL_VAR_RE = re.compile(r"\b([A-Z0-9_]+_IMPL)\b")
RUST_EXTERN_C_RE = re.compile(r'extern\s+"C"\s+fn\s+([A-Za-z_][A-Za-z0-9_]*)')
RUST_NO_MANGLE_RE = re.compile(r"#\[\s*(?:unsafe\(\s*)?no_mangle(?:\s*\))?\s*\]")
MK_ASSIGN_RE = re.compile(r"^([A-Z0-9_]+)\s*(:?=|\+=|\?=)\s*(.*)$")


def strip_comments_preserve_newlines(src: str) -> str:
    def repl(m: re.Match) -> str:
        tok = m.group(0)
        if tok.startswith('"') or tok.startswith("'"):
            return '""'
        return "\n" * tok.count("\n")

    return COMMENT_RE.sub(repl, src)


def count_sloc_code(src: str) -> int:
    cleaned = strip_comments_preserve_newlines(src)
    return sum(1 for ln in cleaned.splitlines() if ln.strip())


def count_sloc_makefile(src: str) -> int:
    n = 0
    for ln in src.splitlines():
        s = ln.strip()
        if s and not s.startswith("#"):
            n += 1
    return n


def analyze_functions(src: str, is_rust: bool) -> Dict[str, object]:
    """Lightweight top-level brace-block function analyzer for C and Rust."""
    cleaned = strip_comments_preserve_newlines(src)
    lines = cleaned.splitlines()
    depth = 0
    max_depth = 0
    in_fn = False
    fn_start_line = 0
    fn_sloc = 0
    fn_cc = 1
    fn_name = ""
    fn_body_depth = 0

    fn_count = 0
    fn_over_100 = 0
    fn_cc_over_25 = 0
    max_fn_sloc = 0
    max_fn_cc = 0
    max_fn_name = ""
    max_cc_fn_name = ""

    prev_sig = ""
    rust_fn_re = re.compile(r"\bfn\s+([A-Za-z_][A-Za-z0-9_]*)")
    c_fn_re = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)\s*\([^;]*$")

    for idx, ln in enumerate(lines, 1):
        stripped = ln.strip()
        opens = ln.count("{")
        closes = ln.count("}")

        if not in_fn:
            if depth == 0 or (is_rust and depth == 1):
                if opens > 0:
                    header = (prev_sig + " " + stripped.split("{", 1)[0]).strip()
                    matched_name = None
                    if is_rust:
                        m = rust_fn_re.search(header)
                        if m and not header.startswith(("struct ", "enum ", "union ", "mod ")):
                            matched_name = m.group(1)
                    else:
                        if (
                            "(" in header
                            and not header.startswith(
                                ("if", "for", "while", "switch", "struct", "enum", "union", "typedef", "#")
                            )
                            and "=" not in header.split("(", 1)[0]
                        ):
                            m = c_fn_re.search(header)
                            if m:
                                matched_name = m.group(1)
                    if matched_name:
                        in_fn = True
                        fn_start_line = idx
                        fn_sloc = 1
                        fn_cc = 1 + len(BRANCH_RE.findall(stripped))
                        fn_name = matched_name
                        fn_body_depth = depth
                elif stripped and not stripped.startswith("#"):
                    prev_sig = (prev_sig + " " + stripped)[-200:]
                else:
                    prev_sig = ""
        else:
            if stripped:
                fn_sloc += 1
                fn_cc += len(BRANCH_RE.findall(stripped))

        # Track line-level nesting depth cleanly.
        cur = depth
        for ch in ln:
            if ch == "{":
                cur += 1
                if cur > max_depth:
                    max_depth = cur
            elif ch == "}":
                cur = max(0, cur - 1)
        depth = cur

        if in_fn and depth <= fn_body_depth:
            fn_count += 1
            if fn_sloc > 100:
                fn_over_100 += 1
            if fn_cc > 25:
                fn_cc_over_25 += 1
            if fn_sloc > max_fn_sloc:
                max_fn_sloc = fn_sloc
                max_fn_name = f"{fn_name}@L{fn_start_line}"
            if fn_cc > max_fn_cc:
                max_fn_cc = fn_cc
                max_cc_fn_name = f"{fn_name}@L{fn_start_line}"
            in_fn = False
            prev_sig = ""

    return {
        "fn_count": fn_count,
        "fn_over_100_sloc": fn_over_100,
        "fn_cc_over_25": fn_cc_over_25,
        "max_fn_sloc": max_fn_sloc,
        "max_fn_name": max_fn_name,
        "max_fn_cc": max_fn_cc,
        "max_cc_fn_name": max_cc_fn_name,
        "max_brace_depth": max_depth,
    }


def analyze_makefile_redundancy(src: str) -> Dict[str, object]:
    """Detect obvious duplicate `:=` overwrites at top level and recipe counts."""
    lines = src.splitlines()
    sloc = count_sloc_makefile(src)
    rustc_refs = len(re.findall(r"\$\(RUSTC\)|\brustc\s", src))
    defines = len(re.findall(r"^define\s+\S+", src, re.M))
    impl_vars = sorted(set(IMPL_VAR_RE.findall(src)))

    # Detect unconditional top-level `VAR := ...` overwritten later at depth 0
    # (heuristic for stale copy/merge leftovers like RUST_AARCH64_SELECTED).
    cond_depth = 0
    seen_top_assign: Dict[str, int] = {}
    duplicate_top_assigns: List[str] = []
    for lineno, ln in enumerate(lines, 1):
        s = ln.strip()
        if re.match(r"^(?:ifeq|ifneq|ifdef|ifndef|define)\b", s):
            cond_depth += 1
            continue
        if re.match(r"^(?:endif|endef)\b", s):
            cond_depth = max(0, cond_depth - 1)
            continue
        if cond_depth == 0:
            m = MK_ASSIGN_RE.match(ln)
            if m and m.group(2) == ":=":
                var = m.group(1)
                rhs = m.group(3)
                # Self-referencing (`VAR := ... $(VAR) ...`) is legitimate transformation.
                if var in seen_top_assign and f"$({var})" not in rhs and f"${{{var}}}" not in rhs:
                    duplicate_top_assigns.append(f"{var}@L{seen_top_assign[var]}->L{lineno}")
                seen_top_assign[var] = lineno

    return {
        "lines": len(lines),
        "sloc": sloc,
        "rustc_refs": rustc_refs,
        "define_macros": defines,
        "impl_var_count": len(impl_vars),
        "duplicate_top_assigns": duplicate_top_assigns,
    }


class SourceProvider:
    def __init__(self, ref: Optional[str]):
        self.ref = ref
        self._git_files: Optional[List[str]] = None

    def list_files(self) -> List[str]:
        if self.ref:
            out = subprocess.check_output(
                ["git", "ls-tree", "-r", "--name-only", self.ref],
                cwd=REPO_ROOT,
                text=True,
            )
            return [p for p in out.splitlines() if p]
        out = subprocess.check_output(
            ["git", "ls-files"],
            cwd=REPO_ROOT,
            text=True,
        )
        return [p for p in out.splitlines() if p and (REPO_ROOT / p).is_file()]

    def read_text(self, rel: str) -> Optional[str]:
        if self.ref:
            try:
                raw = subprocess.check_output(
                    ["git", "show", f"{self.ref}:{rel}"],
                    cwd=REPO_ROOT,
                    stderr=subprocess.DEVNULL,
                )
                return raw.decode("utf-8", errors="replace")
            except subprocess.CalledProcessError:
                return None
        p = REPO_ROOT / rel
        if not p.is_file():
            return None
        return p.read_text(encoding="utf-8", errors="replace")

    def resolve_commit(self) -> str:
        target = self.ref if self.ref else "HEAD"
        return subprocess.check_output(
            ["git", "rev-parse", "--short=12", f"{target}^{{commit}}"],
            cwd=REPO_ROOT,
            text=True,
        ).strip()


def collect_metrics(ref: Optional[str]) -> Dict[str, object]:
    provider = SourceProvider(ref)
    files = provider.list_files()

    # Build system metrics
    mk_makefile = analyze_makefile_redundancy(provider.read_text("Makefile") or "")
    mk_rust_kernel = analyze_makefile_redundancy(
        provider.read_text("tools/mk/rust-kernel.mk") or ""
    )
    mk_all_lines = mk_makefile["lines"]
    mk_all_sloc = mk_makefile["sloc"]
    mk_file_count = 1
    all_impl_vars = set()
    for path in files:
        if path == "Makefile" or (path.startswith("tools/mk/") and path.endswith(".mk")):
            txt = provider.read_text(path) or ""
            all_impl_vars.update(IMPL_VAR_RE.findall(txt))
            if path != "Makefile":
                mk_file_count += 1
                mk_all_lines += len(txt.splitlines())
                mk_all_sloc += count_sloc_makefile(txt)

    # Kernel metrics (excluding kernel/external/)
    subsystems: Dict[str, Dict[str, object]] = {}
    kernel_files_ranked: List[Tuple[int, str, int, int]] = []
    kernel_totals = collections.Counter()
    kernel_max_fn_sloc = 0
    kernel_max_fn_ref = ""
    kernel_max_fn_cc = 0
    kernel_max_cc_ref = ""
    kernel_max_depth = 0
    ffi_extern_c_fns = 0
    ffi_no_mangle = 0

    def ensure_sub(sub: str) -> Dict[str, object]:
        if sub not in subsystems:
            subsystems[sub] = {
                "files": 0,
                "c_files": 0,
                "h_files": 0,
                "rs_files": 0,
                "asm_files": 0,
                "sloc": 0,
                "files_over_1000_sloc": 0,
                "files_over_2000_sloc": 0,
                "max_file_sloc": 0,
                "max_file": "",
                "fn_count": 0,
                "fn_over_100_sloc": 0,
                "fn_cc_over_25": 0,
                "max_fn_sloc": 0,
                "max_fn_cc": 0,
                "ffi_extern_c_fns": 0,
            }
        return subsystems[sub]

    for path in files:
        if not path.startswith("kernel/") or path.startswith("kernel/external/"):
            continue
        ext = os.path.splitext(path)[1]
        if ext not in CODE_EXTS:
            continue
        txt = provider.read_text(path)
        if txt is None:
            continue

        parts = path.split("/")
        sub = f"kernel/{parts[1]}" if len(parts) > 2 else "kernel/root"
        st = ensure_sub(sub)
        sloc = count_sloc_code(txt)
        st["files"] += 1
        st["sloc"] += sloc
        kernel_totals["files"] += 1
        kernel_totals["sloc"] += sloc

        if ext == ".c":
            st["c_files"] += 1
            kernel_totals["c_files"] += 1
        elif ext == ".h":
            st["h_files"] += 1
            kernel_totals["h_files"] += 1
        elif ext == ".rs":
            st["rs_files"] += 1
            kernel_totals["rs_files"] += 1
            n_ext = len(RUST_EXTERN_C_RE.findall(txt))
            n_nm = len(RUST_NO_MANGLE_RE.findall(txt))
            ffi_extern_c_fns += n_ext
            ffi_no_mangle += n_nm
            st["ffi_extern_c_fns"] += n_ext
        elif ext in ASM_EXTS:
            st["asm_files"] += 1
            kernel_totals["asm_files"] += 1

        if sloc > 1000:
            st["files_over_1000_sloc"] += 1
            kernel_totals["files_over_1000_sloc"] += 1
        if sloc > 2000:
            st["files_over_2000_sloc"] += 1
            kernel_totals["files_over_2000_sloc"] += 1
        if sloc > st["max_file_sloc"]:
            st["max_file_sloc"] = sloc
            st["max_file"] = path

        fn_max_cc = 0
        fn_max_sloc = 0
        if ext in {".c", ".rs"}:
            fa = analyze_functions(txt, is_rust=(ext == ".rs"))
            st["fn_count"] += fa["fn_count"]
            st["fn_over_100_sloc"] += fa["fn_over_100_sloc"]
            st["fn_cc_over_25"] += fa["fn_cc_over_25"]
            kernel_totals["fn_count"] += fa["fn_count"]
            kernel_totals["fn_over_100_sloc"] += fa["fn_over_100_sloc"]
            kernel_totals["fn_cc_over_25"] += fa["fn_cc_over_25"]
            fn_max_sloc = fa["max_fn_sloc"]
            fn_max_cc = fa["max_fn_cc"]
            if fn_max_sloc > st["max_fn_sloc"]:
                st["max_fn_sloc"] = fn_max_sloc
            if fn_max_cc > st["max_fn_cc"]:
                st["max_fn_cc"] = fn_max_cc
            if fn_max_sloc > kernel_max_fn_sloc:
                kernel_max_fn_sloc = fn_max_sloc
                kernel_max_fn_ref = f"{path}:{fa['max_fn_name']}"
            if fn_max_cc > kernel_max_fn_cc:
                kernel_max_fn_cc = fn_max_cc
                kernel_max_cc_ref = f"{path}:{fa['max_cc_fn_name']}"
            if fa["max_brace_depth"] > kernel_max_depth:
                kernel_max_depth = fa["max_brace_depth"]

        kernel_files_ranked.append((sloc, path, fn_max_sloc, fn_max_cc))

    kernel_files_ranked.sort(reverse=True)

    # Tools metrics (Python + Shell)
    tools_py_files = 0
    tools_py_sloc = 0
    tools_over_500 = 0
    for path in files:
        if not path.startswith("tools/"):
            continue
        if path.endswith(".py"):
            txt = provider.read_text(path) or ""
            sloc = count_sloc_makefile(txt)
            tools_py_files += 1
            tools_py_sloc += sloc
            if sloc > 500:
                tools_over_500 += 1

    return {
        "schema_version": 1,
        "ref": ref if ref else "working-tree",
        "commit": provider.resolve_commit(),
        "build_system": {
            "makefile_lines": mk_makefile["lines"],
            "makefile_sloc": mk_makefile["sloc"],
            "makefile_dup_assigns": mk_makefile["duplicate_top_assigns"],
            "rust_kernel_mk_lines": mk_rust_kernel["lines"],
            "rust_kernel_mk_sloc": mk_rust_kernel["sloc"],
            "rust_kernel_mk_rustc_refs": mk_rust_kernel["rustc_refs"],
            "rust_kernel_mk_define_macros": mk_rust_kernel["define_macros"],
            "rust_kernel_mk_dup_assigns": mk_rust_kernel["duplicate_top_assigns"],
            "all_mk_files": mk_file_count,
            "all_mk_lines": mk_all_lines,
            "all_mk_sloc": mk_all_sloc,
            "impl_selector_count": len(all_impl_vars),
            "impl_selectors": sorted(all_impl_vars),
        },
        "kernel_summary": {
            "files": kernel_totals["files"],
            "c_files": kernel_totals["c_files"],
            "h_files": kernel_totals["h_files"],
            "rs_files": kernel_totals["rs_files"],
            "asm_files": kernel_totals["asm_files"],
            "sloc": kernel_totals["sloc"],
            "files_over_1000_sloc": kernel_totals["files_over_1000_sloc"],
            "files_over_2000_sloc": kernel_totals["files_over_2000_sloc"],
            "fn_count": kernel_totals["fn_count"],
            "fn_over_100_sloc": kernel_totals["fn_over_100_sloc"],
            "fn_cc_over_25": kernel_totals["fn_cc_over_25"],
            "max_fn_sloc": kernel_max_fn_sloc,
            "max_fn_ref": kernel_max_fn_ref,
            "max_fn_cc": kernel_max_fn_cc,
            "max_cc_ref": kernel_max_cc_ref,
            "max_brace_depth": kernel_max_depth,
            "ffi_extern_c_fns": ffi_extern_c_fns,
            "ffi_no_mangle": ffi_no_mangle,
        },
        "kernel_subsystems": dict(sorted(subsystems.items())),
        "kernel_top20_files": [
            {"path": p, "sloc": s, "max_fn_sloc": ms, "max_fn_cc": mc}
            for s, p, ms, mc in kernel_files_ranked[:20]
        ],
        "tools_summary": {
            "py_files": tools_py_files,
            "py_sloc": tools_py_sloc,
            "py_files_over_500_sloc": tools_over_500,
        },
    }


def compare_reports(base: Dict[str, object], cand: Dict[str, object], strict: bool) -> int:
    print(f"=== A20OS Structural Evolution Diff: {base['ref']} ({base['commit']}) -> {cand['ref']} ({cand['commit']}) ===")
    rows = [
        ("build.makefile_lines", base["build_system"]["makefile_lines"], cand["build_system"]["makefile_lines"], "lower"),
        ("build.makefile_sloc", base["build_system"]["makefile_sloc"], cand["build_system"]["makefile_sloc"], "lower"),
        ("build.rust_kernel_mk_lines", base["build_system"]["rust_kernel_mk_lines"], cand["build_system"]["rust_kernel_mk_lines"], "lower"),
        ("build.rust_kernel_mk_sloc", base["build_system"]["rust_kernel_mk_sloc"], cand["build_system"]["rust_kernel_mk_sloc"], "lower"),
        ("build.rust_kernel_mk_rustc_refs", base["build_system"]["rust_kernel_mk_rustc_refs"], cand["build_system"]["rust_kernel_mk_rustc_refs"], "lower"),
        ("build.all_mk_sloc", base["build_system"]["all_mk_sloc"], cand["build_system"]["all_mk_sloc"], "lower"),
        ("build.dup_top_assigns", len(base["build_system"]["makefile_dup_assigns"]) + len(base["build_system"]["rust_kernel_mk_dup_assigns"]), len(cand["build_system"]["makefile_dup_assigns"]) + len(cand["build_system"]["rust_kernel_mk_dup_assigns"]), "lower"),
        ("build.impl_selector_count", base["build_system"]["impl_selector_count"], cand["build_system"]["impl_selector_count"], "keep"),
        ("kernel.sloc", base["kernel_summary"]["sloc"], cand["kernel_summary"]["sloc"], "lower"),
        ("kernel.files_over_1000_sloc", base["kernel_summary"]["files_over_1000_sloc"], cand["kernel_summary"]["files_over_1000_sloc"], "lower"),
        ("kernel.files_over_2000_sloc", base["kernel_summary"]["files_over_2000_sloc"], cand["kernel_summary"]["files_over_2000_sloc"], "lower"),
        ("kernel.fn_over_100_sloc", base["kernel_summary"]["fn_over_100_sloc"], cand["kernel_summary"]["fn_over_100_sloc"], "lower"),
        ("kernel.fn_cc_over_25", base["kernel_summary"]["fn_cc_over_25"], cand["kernel_summary"]["fn_cc_over_25"], "lower"),
        ("kernel.max_fn_sloc", base["kernel_summary"]["max_fn_sloc"], cand["kernel_summary"]["max_fn_sloc"], "lower"),
        ("kernel.max_fn_cc", base["kernel_summary"]["max_fn_cc"], cand["kernel_summary"]["max_fn_cc"], "lower"),
        ("kernel.ffi_extern_c_fns", base["kernel_summary"]["ffi_extern_c_fns"], cand["kernel_summary"]["ffi_extern_c_fns"], "lower"),
    ]
    regressions = []
    print(f"{'Metric':<34} {'Base':>10} {'Cand':>10} {'Delta':>10} {'Status':>10}")
    print("-" * 78)
    for name, b, c, direction in rows:
        delta = c - b
        if direction == "keep":
            status = "OK" if c >= b else "REGRESS"
        elif delta < 0:
            status = "BETTER"
        elif delta == 0:
            status = "SAME"
        else:
            status = "REGRESS"
        if status == "REGRESS":
            regressions.append((name, b, c, delta))
        print(f"{name:<34} {b:>10} {c:>10} {delta:>+10} {status:>10}")

    if regressions:
        print(f"\nRegressions detected ({len(regressions)}):")
        for name, b, c, d in regressions:
            print(f"  - {name}: {b} -> {c} ({d:+d})")
        return 1 if strict else 0
    print("\nNo structural regressions detected.")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="A20OS generational structural metrics & gate tool")
    ap.add_argument("--ref", help="Git ref/tag/commit to inspect (default: working tree)")
    ap.add_argument("--working-tree", action="store_true", help="Inspect current working tree")
    ap.add_argument("--out", help="Write JSON report to this path")
    ap.add_argument("--compare", nargs=2, metavar=("BASE_JSON", "CAND_JSON"), help="Compare two JSON reports")
    ap.add_argument("--gate-strict", action="store_true", help="Exit non-zero if --compare finds any regression")
    args = ap.parse_args()

    if args.compare:
        base = json.loads(Path(args.compare[0]).read_text(encoding="utf-8"))
        cand = json.loads(Path(args.compare[1]).read_text(encoding="utf-8"))
        return compare_reports(base, cand, strict=args.gate_strict)

    ref = None if args.working_tree else args.ref
    report = collect_metrics(ref)
    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote metrics snapshot to {out_path}")
    else:
        print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
