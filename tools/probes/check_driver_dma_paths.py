#!/usr/bin/env python3
"""Runnable audit gate for driver DMA address derivation.

Every driver-owned queue/descriptor/request address must come from a
driver_dma_buffer, a DMA mapping, or an explicit platform DMA provider.  Raw
va_to_pa() is permitted only in the generic DMA framework's direct allocator;
page-table construction uses arch_page_table_pa() and is outside this scan.

The scan is deliberately source-level: it catches a new driver reintroducing a
direct-map assumption even when that driver is not built by the current board.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DRIVER_DIR = ROOT / "kernel/drivers"
# The framework's direct provider is the one place that owns identity mapping.
ALLOWED = {
    (DRIVER_DIR / "core/driver_hwapi.c").resolve(),
}
CALL = re.compile(r"\bva_to_pa\s*\(")


def is_comment(line: str) -> bool:
    stripped = line.lstrip()
    return (stripped.startswith("*") or stripped.startswith("/*") or
            stripped.startswith("//"))


def main() -> int:
    files = sorted(DRIVER_DIR.rglob("*.c"))
    violations: list[str] = []
    allowed_hits: list[str] = []
    for path in files:
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            print(f"driver DMA gate: cannot read {path}: {exc}",
                  file=sys.stderr)
            return 1
        for lineno, line in enumerate(text.splitlines(), 1):
            if is_comment(line) or not CALL.search(line):
                continue
            record = f"{path.relative_to(ROOT)}:{lineno}: {line.strip()}"
            if path.resolve() in ALLOWED:
                allowed_hits.append(record)
            else:
                violations.append(record)
    if violations:
        print("driver DMA gate: FAIL raw va_to_pa in driver paths",
              file=sys.stderr)
        for violation in violations:
            print(f"  {violation}", file=sys.stderr)
        return 1
    print(f"DRIVER_DMA_PATH_GATE: PASS files={len(files)} "
          f"framework_exceptions={len(allowed_hits)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
