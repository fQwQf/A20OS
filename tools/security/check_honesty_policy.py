#!/usr/bin/env python3
"""Negative security-invariant gate for A20OS.

The documentation promises `make check-honesty-policy`: a gate that fails when
an anti-pattern returns, not one that only greps for a success marker.  This
script owns the security-specific half of that promise.  Every rule below is a
negative assertion about the current architecture:

  * credential snapshots are only written through the controlled exits;
  * host authority is a capability, never a raw euid/uid comparison;
  * audit reads and envelope administration use the capability helpers;
  * a bounded snapshot chain fails closed instead of leaking;
  * SO_PEERCRED reports effective ids while SCM keeps real ids;
  * authd is multiplexed and the auth CLIs have no local shadow fallback;
  * the host test entry points stay portable.

`--self-test` replays each rule against a temporary copy of the real source
file with a deliberate regression injected, and requires the rule to reject
it.  That is the "the gate itself was verified by breaking it" claim in
docs/zh/security/hardening.md.
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable, List, Optional

EXTERNAL_MARKERS = ("/external/",)


@dataclass
class Violation:
    rule: str
    path: str
    line: int
    message: str

    def render(self) -> str:
        return f"HONESTY {self.rule}: {self.path}:{self.line}: {self.message}"


class SourceTree:
    def __init__(self, root: Path):
        self.root = Path(root)
        self._cache = {}

    def read(self, rel: str) -> Optional[str]:
        if rel not in self._cache:
            try:
                self._cache[rel] = (self.root / rel).read_text(
                    encoding="utf-8", errors="replace"
                )
            except OSError:
                self._cache[rel] = None
        return self._cache[rel]

    def walk_c(self) -> Iterable[tuple[str, str]]:
        base = self.root / "kernel"
        if not base.is_dir():
            return
        for path in sorted(base.rglob("*.c")):
            rel = path.relative_to(self.root).as_posix()
            if any(marker in "/" + rel for marker in EXTERNAL_MARKERS):
                continue
            text = self.read(rel)
            if text is not None:
                yield rel, text


def strip_comments(text: str) -> str:
    """Blank comments while preserving byte offsets and newlines.

    Rules run over the result, so prose such as "the old uid==0 test" cannot
    trip a negative assertion.  String and character literals are kept intact
    so a `//` inside them is not mistaken for a comment.
    """
    out: List[str] = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "*":
                out.append("  ")
                i += 2
                state = "block"
            elif c == "/" and nxt == "/":
                out.append("  ")
                i += 2
                state = "line"
            elif c == '"':
                out.append(c)
                i += 1
                state = "string"
            elif c == "'":
                out.append(c)
                i += 1
                state = "char"
            else:
                out.append(c)
                i += 1
        elif state == "block":
            if c == "*" and nxt == "/":
                out.append("  ")
                i += 2
                state = "code"
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
        elif state == "line":
            if c == "\n":
                out.append("\n")
                state = "code"
            else:
                out.append(" ")
            i += 1
        elif state in ("string", "char"):
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if (state == "string" and c == '"') or (
                state == "char" and c == "'"
            ):
                state = "code"
            i += 1
    return "".join(out)


def function_body(code: str, name: str) -> Optional[str]:
    match = re.search(r"\b" + re.escape(name) + r"\s*\(", code)
    if not match:
        return None
    start = code.find("{", match.end())
    if start < 0:
        return None
    depth = 0
    for pos in range(start, len(code)):
        if code[pos] == "{":
            depth += 1
        elif code[pos] == "}":
            depth -= 1
            if depth == 0:
                return code[start : pos + 1]
    return None


def line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


RULES: List[tuple[str, Callable[[SourceTree], List[Violation]]]] = []


def rule(name: str):
    def register(fn):
        RULES.append((name, fn))
        return fn

    return register


def _required(tree: SourceTree, rel: str, rule_name: str) -> Optional[str]:
    text = tree.read(rel)
    if text is None:
        return None
    return strip_comments(text)


def _missing(rule_name: str, rel: str) -> Violation:
    return Violation(rule_name, rel, 0, "required source file is missing")


# ---------------------------------------------------------------------------
# Credential projection
# ---------------------------------------------------------------------------

CRED_WRITE_ALLOW = {
    "kernel/security/cred.c",
    "kernel/proc/exec.c",
    "kernel/proc/task.c",
    "kernel/proc/proc.c",
    "kernel/security/userns.c",
    "kernel/abi/native/sys_core.c",
    "kernel/abi/linux/sys_misc.c",
    "kernel/abi/linux/sys_proc.c",
}

# A write to the mutable projection can be a scalar store, a whole-struct
# assignment, an increment/decrement, or a bulk copy into the struct.  Match
# all four shapes: field `=`, `.cred =`, `++`/`--`, and mem*()/copy_*() with
# `&task->cred` or `task->cred.groups`.
_CRED_REF = r"(?:->|\.)cred\b"
CRED_WRITE_RE = re.compile(
    r"(?:"
    r"(?:->|\.)cred\.[a-z_][a-z0-9_]*\s*(?:[+\-*/%&|^]?=|<<=|>>=|\+\+|--)(?!=)"
    r"|" + _CRED_REF + r"\s*(?:[+\-*/%&|^]?=|<<=|>>=|\+\+|--)(?!=)"
    r"|(?:\+\+|--)\s*" + _CRED_REF + r"\.[a-z_][a-z0-9_]*"
    r"|\b(?:memcpy|memmove|memset|bzero|copy_to_user|copy_from_user)\s*\("
    r"[^;\n]*?" + _CRED_REF + r"(?:\.[a-z_][a-z0-9_]*)?\b"
    r")"
)


@rule("cred-projection-write")
def check_cred_projection_write(tree: SourceTree) -> List[Violation]:
    """Only the controlled credential exits may mutate task_t::cred.

    The immutable sec_cred_t snapshot is the authorization view.  A write to
    the mutable projection from a random subsystem silently changes authority
    without publishing a snapshot, so it is exactly the bug class that must
    not reappear.
    """
    found: List[Violation] = []
    for rel, raw in tree.walk_c():
        if rel in CRED_WRITE_ALLOW:
            continue
        code = strip_comments(raw)
        for match in CRED_WRITE_RE.finditer(code):
            found.append(
                Violation(
                    "cred-projection-write",
                    rel,
                    line_of(code, match.start()),
                    "direct task_t::cred write outside the controlled exits",
                )
            )
    return found


# ---------------------------------------------------------------------------
# Raw root authorization
# ---------------------------------------------------------------------------

_ZERO_LITERAL = r"(?:\(\s*(?:u?int\d+_t|unsigned(?:\s+int)?|long|size_t)\s*\)\s*)?0(?:[uUlL]+)?"
RAW_ROOT_RE = re.compile(
    r"(?:->|\.)cred\.(?:euid|uid)\s*(?:==|!=)\s*" + _ZERO_LITERAL + r"\b"
    r"|!\s*(?:[A-Za-z_][A-Za-z0-9_]*\s*(?:->|\.)\s*)?"
    r"cred\.(?:euid|uid)\b"
)


@rule("raw-root-authorization")
def check_raw_root_authorization(tree: SourceTree) -> List[Violation]:
    """A security decision must use proc_has_cap*(), not euid/uid == 0.

    euid 0 with an empty capability set is not privileged, and a non-root task
    may legitimately hold a host capability.  The previous audit-read,
    envelope and loginuid/checkpoint paths all had this shape.
    """
    found: List[Violation] = []
    for rel, raw in tree.walk_c():
        code = strip_comments(raw)
        for match in RAW_ROOT_RE.finditer(code):
            found.append(
                Violation(
                    "raw-root-authorization",
                    rel,
                    line_of(code, match.start()),
                    "raw euid/uid==0 authorization; use proc_has_cap*()",
                )
            )
    return found


# ---------------------------------------------------------------------------
# DAC algebra
# ---------------------------------------------------------------------------

# A hand-rolled owner/group/other select.  Cover the direct spelling, an
# inode `st_mode`, and `>>=`; `dac.c` is the only permitted implementation.
DAC_SHIFT_RE = re.compile(
    r"(?:\bmode\b|(?:->|\.)mode\b|\bst_mode\b)\s*(?:>>|>>=)\s*[A-Za-z0-9_(]"
)
DAC_SHIFT_ALLOW = {"kernel/security/dac.c"}


@rule("dac-mode-shift")
def check_dac_mode_shift(tree: SourceTree) -> List[Violation]:
    """Owner/group/other selection belongs to sec_dac_may() alone."""
    found: List[Violation] = []
    for rel, raw in tree.walk_c():
        if rel in DAC_SHIFT_ALLOW:
            continue
        code = strip_comments(raw)
        for match in DAC_SHIFT_RE.finditer(code):
            found.append(
                Violation(
                    "dac-mode-shift",
                    rel,
                    line_of(code, match.start()),
                    "hand-rolled mode>>shift DAC test; call sec_dac_may()",
                )
            )
    return found


# ---------------------------------------------------------------------------
# Audit reads and envelope administration
# ---------------------------------------------------------------------------

AUDIT_SYSCALLS = {
    "kernel/abi/native/sys_native_security.c": "sys_a20_security_audit_read",
    "kernel/abi/linux/sys_a20_bridge.c": "sys_a20_audit_read",
}


@rule("audit-read-capability")
def check_audit_read_capability(tree: SourceTree) -> List[Violation]:
    found: List[Violation] = []
    rel = "kernel/security/audit.c"
    code = _required(tree, rel, "audit-read-capability")
    if code is None:
        return [_missing("audit-read-capability", rel)]
    body = function_body(code, "sec_audit_read_allowed")
    if body is None:
        found.append(
            Violation(
                "audit-read-capability",
                rel,
                1,
                "sec_audit_read_allowed() is missing",
            )
        )
    elif "proc_has_cap" not in body or "CAP_AUDIT_READ" not in body:
        found.append(
            Violation(
                "audit-read-capability",
                rel,
                1,
                "audit gate does not check CAP_AUDIT_READ via proc_has_cap",
            )
        )

    for rel, fn in AUDIT_SYSCALLS.items():
        code = _required(tree, rel, "audit-read-capability")
        if code is None:
            found.append(_missing("audit-read-capability", rel))
            continue
        body = function_body(code, fn)
        if body is None or "sec_audit_read_allowed(" not in body:
            found.append(
                Violation(
                    "audit-read-capability",
                    rel,
                    1,
                    f"{fn}() does not use sec_audit_read_allowed()",
                )
            )
    return found


@rule("security-module-cred-snapshot")
def check_security_module_cred_snapshot(tree: SourceTree) -> List[Violation]:
    """kernel/security/* must read the immutable snapshot, not task_t::cred.

    cred.c is the snapshot implementation itself and userns.c is the
    controlled credential/user-namespace boundary that publishes the
    projection; every other security module, including audit/envelope/keyring,
    must use task_cred_snapshot() or proc_has_cap*().
    """
    raw_allow = {"kernel/security/cred.c", "kernel/security/userns.c"}
    found: List[Violation] = []
    cred_access = re.compile(r"(?:->|\.)cred\.[a-z_][a-z0-9_]*")
    for rel, raw in tree.walk_c():
        if not rel.startswith("kernel/security/") or rel in raw_allow:
            continue
        code = strip_comments(raw)
        for match in cred_access.finditer(code):
            found.append(
                Violation(
                    "security-module-cred-snapshot",
                    rel,
                    line_of(code, match.start()),
                    "security module reads task_t::cred; use "
                    "task_cred_snapshot()/proc_has_cap*()",
                )
            )
    return found


@rule("audit-event-snapshot")
def check_audit_event_snapshot(tree: SourceTree) -> List[Violation]:
    rel = "kernel/security/audit.c"
    code = _required(tree, rel, "audit-event-snapshot")
    if code is None:
        return [_missing("audit-event-snapshot", rel)]
    body = function_body(code, "sec_audit_log")
    if body is None:
        return [
            Violation("audit-event-snapshot", rel, 1, "sec_audit_log() missing")
        ]
    found: List[Violation] = []
    if "task_cred_snapshot(t)" not in body:
        found.append(
            Violation(
                "audit-event-snapshot",
                rel,
                1,
                "audit attribution does not use the credential snapshot",
            )
        )
    if re.search(r"(?:->|\.)cred\.[a-z_]", body):
        found.append(
            Violation(
                "audit-event-snapshot",
                rel,
                1,
                "audit attribution reads the mutable credential projection",
            )
        )
    return found


@rule("envelope-admin-capability")
def check_envelope_admin_capability(tree: SourceTree) -> List[Violation]:
    rel = "kernel/security/envelope.c"
    code = _required(tree, rel, "envelope-admin-capability")
    if code is None:
        return [_missing("envelope-admin-capability", rel)]
    found: List[Violation] = []
    body = function_body(code, "env_caller_is_admin")
    if body is None or "proc_has_cap(caller, CAP_SYS_ADMIN)" not in body:
        found.append(
            Violation(
                "envelope-admin-capability",
                rel,
                1,
                "env_caller_is_admin() must require CAP_SYS_ADMIN",
            )
        )
    for fn in ("env_revoke", "env_stats"):
        body = function_body(code, fn)
        if body is None or "env_caller_is_admin(caller)" not in body:
            found.append(
                Violation(
                    "envelope-admin-capability",
                    rel,
                    1,
                    f"{fn}() does not consult env_caller_is_admin()",
                )
            )
    return found


# ---------------------------------------------------------------------------
# Snapshot bound
# ---------------------------------------------------------------------------

BOUND_EXCHANGE_RE = re.compile(
    r"__atomic_exchange_n\s*\(\s*&t->sec_cred\s*,\s*0\b"
)


@rule("snapshot-fail-closed")
def check_snapshot_fail_closed(tree: SourceTree) -> List[Violation]:
    rel = "kernel/security/cred.c"
    code = _required(tree, rel, "snapshot-fail-closed")
    if code is None:
        return [_missing("snapshot-fail-closed", rel)]
    body = function_body(code, "cred_snapshot_publish")
    if body is None:
        return [
            Violation(
                "snapshot-fail-closed", rel, 1, "cred_snapshot_publish() missing"
            )
        ]

    found: List[Violation] = []
    bound_at = body.find("SEC_CRED_RETIRED_MAX")
    alloc_at = body.find("sec_cred_alloc(")
    if bound_at < 0 or alloc_at < 0 or bound_at > alloc_at:
        found.append(
            Violation(
                "snapshot-fail-closed",
                rel,
                1,
                "the retired-chain bound must be checked before allocating",
            )
        )
    if len(BOUND_EXCHANGE_RE.findall(body)) < 2:
        found.append(
            Violation(
                "snapshot-fail-closed",
                rel,
                1,
                "both bound and OOM paths must clear the live pointer",
            )
        )
    if "kfree(" in body:
        found.append(
            Violation(
                "snapshot-fail-closed",
                rel,
                1,
                "publish must defer frees to teardown; lock-free readers exist",
            )
        )
    if "sec_cred_retain(t, old)" not in body:
        found.append(
            Violation(
                "snapshot-fail-closed",
                rel,
                1,
                "old snapshots must be retained until task teardown",
            )
        )
    release = function_body(code, "cred_snapshot_release")
    if release is None or "sec_cred_orphan" not in release:
        found.append(
            Violation(
                "snapshot-fail-closed",
                rel,
                1,
                "teardown does not free the orphan snapshot",
            )
        )
    return found


@rule("channel-cred-snapshot-fail-closed")
def check_channel_cred_snapshot_fail_closed(tree: SourceTree) -> List[Violation]:
    """Channel sender attribution must fail closed when sec_cred is missing.

    Once SEC_CRED_RETIRED_MAX clears task_t::sec_cred (or a snapshot fails to
    publish), ch_msg_alloc() and Native channel sends must refuse attribution
    rather than stamping uid/euid 0 and last_valid = 1.
    """
    found: List[Violation] = []
    rel = "kernel/ipc/a20_channel.c"
    code = _required(tree, rel, "channel-cred-snapshot-fail-closed")
    if code is None:
        return [_missing("channel-cred-snapshot-fail-closed", rel)]

    alloc = function_body(code, "ch_msg_alloc")
    if alloc is None:
        found.append(
            Violation(
                "channel-cred-snapshot-fail-closed",
                rel,
                1,
                "ch_msg_alloc() is missing",
            )
        )
    else:
        if "if (sender && !sc)" not in alloc:
            found.append(
                Violation(
                    "channel-cred-snapshot-fail-closed",
                    rel,
                    1,
                    "ch_msg_alloc() must refuse tasks without a live snapshot",
                )
            )
        if "sender_euid = (uint32_t)-1" not in alloc or "sender_valid = 0" not in alloc:
            found.append(
                Violation(
                    "channel-cred-snapshot-fail-closed",
                    rel,
                    1,
                    "ch_msg_alloc() fallback must invalidate sender ids",
                )
            )

    note = function_body(code, "a20_channel_recv_note_sender")
    if note is None or "!msg->sender_valid" not in note:
        found.append(
            Violation(
                "channel-cred-snapshot-fail-closed",
                rel,
                1,
                "a20_channel_recv_note_sender() must honor msg->sender_valid",
            )
        )

    ipc_rel = "kernel/abi/native/sys_native_ipc.c"
    ipc_code = _required(tree, ipc_rel, "channel-cred-snapshot-fail-closed")
    if ipc_code is None:
        found.append(_missing("channel-cred-snapshot-fail-closed", ipc_rel))
    else:
        for fn in ("sys_a20_channel_send", "sys_a20_channel_call"):
            body = function_body(ipc_code, fn)
            if body is None or "!task_cred_snapshot(cur)" not in body:
                found.append(
                    Violation(
                        "channel-cred-snapshot-fail-closed",
                        ipc_rel,
                        1,
                        f"{fn}() must reject tasks with no live snapshot",
                    )
                )
    return found


# ---------------------------------------------------------------------------
# SO_PEERCRED semantics
# ---------------------------------------------------------------------------

@rule("peercred-effective-ids")
def check_peercred_effective_ids(tree: SourceTree) -> List[Violation]:
    rel = "kernel/net/socket/socket_unix.c"
    code = _required(tree, rel, "peercred-effective-ids")
    if code is None:
        return [_missing("peercred-effective-ids", rel)]
    found: List[Violation] = []
    peer = function_body(code, "a20_net_unix_peer_creds")
    real = function_body(code, "a20_net_unix_creds")
    if peer is None or "cred.euid" not in peer or "cred.egid" not in peer:
        found.append(
            Violation(
                "peercred-effective-ids",
                rel,
                1,
                "SO_PEERCRED helper must publish effective ids",
            )
        )
    elif "cred.uid" in peer or "cred.gid" in peer:
        found.append(
            Violation(
                "peercred-effective-ids",
                rel,
                1,
                "SO_PEERCRED helper still reads a real id",
            )
        )
    if real is None or "cred.uid" not in real or "cred.gid" not in real:
        found.append(
            Violation(
                "peercred-effective-ids",
                rel,
                1,
                "SCM_CREDENTIALS helper must keep the real ids",
            )
        )
    elif "cred.euid" in real or "cred.egid" in real:
        found.append(
            Violation(
                "peercred-effective-ids",
                rel,
                1,
                "SCM_CREDENTIALS must not switch to effective ids",
            )
        )

    rel = "kernel/net/socket/socket.c"
    code = _required(tree, rel, "peercred-effective-ids")
    if code is None:
        found.append(_missing("peercred-effective-ids", rel))
        return found
    if not re.search(r"int32_t\s+uid\s*=\s*cur->cred\.euid\s*;", code):
        found.append(
            Violation(
                "peercred-effective-ids",
                rel,
                1,
                "socketpair peer uid is not the effective uid",
            )
        )
    if not re.search(r"int32_t\s+gid\s*=\s*cur->cred\.egid\s*;", code):
        found.append(
            Violation(
                "peercred-effective-ids",
                rel,
                1,
                "socketpair peer gid is not the effective gid",
            )
        )
    return found


# ---------------------------------------------------------------------------
# authd shape and the one authentication path
# ---------------------------------------------------------------------------

AUTHD_MARKERS = (
    "poll(",
    "A20_AUTHD_READY",
    "SO_PEERCRED",
    "A20_AUTHD_MAX_PER_UID",
    "A20_AUTHD_REQUEST_TIMEOUT",
    "conn_add(",
    "verify_request(",
)

CLI_FORBIDDEN = (
    "a20_auth_verify_password",
    "a20_auth_change_password",
    "a20_auth_record_failure",
    "a20_auth_record_success",
    # Covers a20_auth_lookup() and a20_auth_lookup_uid(): both parse the
    # shadow database directly and belong behind authd's LOOKUP operation.
    "a20_auth_lookup",
)


@rule("authd-multiplexed")
def check_authd_multiplexed(tree: SourceTree) -> List[Violation]:
    rel = "user/lib/a20auth/authd_server.c"
    code = _required(tree, rel, "authd-multiplexed")
    if code is None:
        return [_missing("authd-multiplexed", rel)]
    found = [
        Violation(
            "authd-multiplexed",
            rel,
            1,
            f"multiplexed daemon marker missing: {marker}",
        )
        for marker in AUTHD_MARKERS
        if marker not in code
    ]

    rel = "user/lib/a20auth/authd_client.c"
    code = _required(tree, rel, "authd-multiplexed")
    if code is None:
        found.append(_missing("authd-multiplexed", rel))
    else:
        available = function_body(code, "a20_authd_available")
        if (
            available is None
            or "A20_AUTHD_READY" not in available
            or "AT_EACCESS" not in available
        ):
            found.append(
                Violation(
                    "authd-multiplexed",
                    rel,
                    1,
                    "availability check must require the ready marker with "
                    "AT_EACCESS",
                )
            )
    return found


@rule("auth-cli-single-path")
def check_auth_cli_single_path(tree: SourceTree) -> List[Violation]:
    found: List[Violation] = []
    requirements = {
        # login talks to authd directly.
        "user/cmds/core/a20-login.c": (
            "a20_authd_available()", "a20_authd_lookup("),
        "user/cmds/core/a20-passwd.c": ("a20_authd_lookup(", "a20_authd_change("),
        # su is a client of the session broker; the broker owns authd VERIFY.
        "user/cmds/core/a20-su.c": ("A20_SESSION_SOCKET",),
    }
    for rel, required in requirements.items():
        code = _required(tree, rel, "auth-cli-single-path")
        if code is None:
            found.append(_missing("auth-cli-single-path", rel))
            continue
        for forbidden in CLI_FORBIDDEN:
            pos = code.find(forbidden)
            if pos >= 0:
                found.append(
                    Violation(
                        "auth-cli-single-path",
                        rel,
                        line_of(code, pos),
                        f"{forbidden}() reintroduces a local shadow path",
                    )
                )
        for marker in required:
            if marker not in code:
                found.append(
                    Violation(
                        "auth-cli-single-path",
                        rel,
                        1,
                        f"tool is missing its authentication entry: {marker}",
                    )
                )
    return found


# ---------------------------------------------------------------------------
# Portability of the host gates
# ---------------------------------------------------------------------------

@rule("fixed-rust-c-fallbacks")
def check_fixed_rust_c_fallbacks(tree: SourceTree) -> List[Violation]:
    """Fixed-Rust implementations may not keep a second C body.

    SysV sem/msg/shm and POSIX MQ are forced to Rust by Makefile validation.
    Their old `#ifndef CONFIG_*_RUST` fallbacks were dead code that still had
    to be audited on every Rust change; the guards and bodies are now gone.
    The zero-body `ifeq ($(PROFILE),mcu) / else` and the deleted keyring.c
    filter are part of the same cleanup.
    """
    fixed = {
        "kernel/ipc/sysv_sem.c": "CONFIG_SYSV_SEM_RUST",
        "kernel/ipc/sysv_msg.c": "CONFIG_SYSV_MSG_RUST",
        "kernel/ipc/sysv_shm.c": "CONFIG_SYSV_SHM_RUST",
        "kernel/ipc/posix_mq.c": "CONFIG_POSIX_MQ_RUST",
    }
    found: List[Violation] = []
    for rel, macro in fixed.items():
        code = _required(tree, rel, "fixed-rust-c-fallbacks")
        if code is None:
            found.append(_missing("fixed-rust-c-fallbacks", rel))
            continue
        for guard in (f"#ifndef {macro}", f"#ifdef {macro}"):
            if guard in code:
                found.append(
                    Violation(
                        "fixed-rust-c-fallbacks",
                        rel,
                        1,
                        f"dead C fallback guard returned: {guard}",
                    )
                )

    makefile = tree.read("Makefile")
    if makefile is None:
        found.append(_missing("fixed-rust-c-fallbacks", "Makefile"))
    else:
        if "ifeq ($(PROFILE),mcu)\nelse" in makefile:
            found.append(
                Violation(
                    "fixed-rust-c-fallbacks",
                    "Makefile",
                    1,
                    "zero-body ifeq/else branch returned",
                )
            )
        for stale in ("$(KERNEL_DIR)/security/keyring.c",
                      "CONFIG_SYSV_SEM_RUST", "CONFIG_POSIX_MQ_RUST",
                      "CONFIG_SYSV_MSG_RUST", "CONFIG_SYSV_SHM_RUST"):
            if stale in makefile:
                found.append(
                    Violation(
                        "fixed-rust-c-fallbacks",
                        "Makefile",
                        1,
                        f"stale C-fallback build hook returned: {stale}",
                    )
                )
    return found


@rule("svcmgr-single-implementation")
def check_svcmgr_single_implementation(tree: SourceTree) -> List[Violation]:
    """The Rust supervisor is the only implementation built and gated.

    A second C supervisor reappeared after the keyring/echod/rtcd/ufsd
    consolidations.  Keeping both meant every ACL or manifest change had to be
    written twice and one copy could silently lag.  The shared manifest parser
    and mint mechanism remain C on purpose; the supervisor itself is Rust.
    """
    found: List[Violation] = []
    c_rel = "user/svc/svcmgr.c"
    if tree.read(c_rel) is not None:
        found.append(
            Violation(
                "svcmgr-single-implementation",
                c_rel,
                1,
                "retired C supervisor source is present",
            )
        )

    build_files = (
        "Makefile",
        "tools/mk/targets-native-services.mk",
        "tools/mk/rust-user.mk",
    )
    combined = ""
    for rel in build_files:
        text = tree.read(rel)
        if text is None:
            found.append(_missing("svcmgr-single-implementation", rel))
            continue
        combined += strip_comments(text) + "\n"

    if "user/svc/svcmgr.c" in combined:
        found.append(
            Violation(
                "svcmgr-single-implementation",
                "tools/mk/targets-native-services.mk",
                1,
                "build still compiles the retired C svcmgr",
            )
        )
    if "user/svc/svcmgr.rs" not in combined:
        found.append(
            Violation(
                "svcmgr-single-implementation",
                "tools/mk/rust-user.mk",
                1,
                "Rust svcmgr is not part of the build",
            )
        )
    if "RUST_USER_SVCMGR_BIN := $(NATIVE_SVCMGR_BIN)" not in combined:
        found.append(
            Violation(
                "svcmgr-single-implementation",
                "tools/mk/rust-user.mk",
                1,
                "Rust svcmgr does not own the canonical svcmgr binary path",
            )
        )
    host_gate = tree.read("tools/security/run_host_security_tests.sh") or ""
    if "user/svc/svcmgr.rs" not in host_gate:
        found.append(
            Violation(
                "svcmgr-single-implementation",
                "tools/security/run_host_security_tests.sh",
                1,
                "host security gate does not compile the Rust supervisor",
            )
        )
    return found


@rule("svcmgr-dynamic-manifest")
def check_svcmgr_dynamic_manifest(tree: SourceTree) -> List[Violation]:
    """Service identities come from protected policy, not compiled-in tables."""
    rs_rel = "user/svc/svcmgr.rs"
    loader_rel = "user/svc/svcmgr_manifest.c"
    parser_rel = "user/svc/svcmgr_manifest_parse.c"
    mint_rel = "user/svc/svcmgr_mint.c"
    found: List[Violation] = []
    for rel in (rs_rel, loader_rel, parser_rel, mint_rel):
        if tree.read(rel) is None:
            found.append(_missing("svcmgr-dynamic-manifest", rel))
    if found:
        return found

    rs_code = strip_comments(tree.read(rs_rel) or "")
    loader = strip_comments(tree.read(loader_rel) or "")
    parser = strip_comments(tree.read(parser_rel) or "")

    if "a20_svcmgr_manifest_load(" not in rs_code:
        found.append(
            Violation("svcmgr-dynamic-manifest", rs_rel, 1,
                      "Rust supervisor does not load the service manifest")
        )
    for marker in ("REG_OP_MINT_DIRECT", "a20_svcmgr_mint_handle",
                   "a20_svcmgr_registry_reply_rights_to"):
        if marker not in rs_code:
            found.append(
                Violation("svcmgr-dynamic-manifest", rs_rel, 1,
                          f"Rust capability minting missing: {marker}")
            )
    for marker in ("service_paths::", 'name: b"rtcd\\0"'):
        if marker in rs_code:
            found.append(
                Violation("svcmgr-dynamic-manifest", rs_rel, 1,
                          f"compiled-in service definition returned: {marker}")
            )
    if "def.linux_abi" not in rs_code or "a20_svcmgr_spawn_linux" not in rs_code:
        found.append(
            Violation("svcmgr-dynamic-manifest", rs_rel, 1,
                      "Rust supervisor does not supervise a Linux-ABI daemon")
        )

    for marker, detail in (
        ("a20_hdl_stat", "manifest ownership/mode check"),
        ("info.uid != 0", "root-ownership check"),
        ("info.mode & 0022", "group/other-write rejection"),
        ('"/etc/group"', "group-name resolution source"),
    ):
        if marker not in loader:
            found.append(
                Violation("svcmgr-dynamic-manifest", loader_rel, 1,
                          f"missing {detail}: {marker}")
            )

    for marker in ("svcmgr_group_lookup_fn", "unknown group",
                   "Linux-ABI services must inherit uid 0"):
        if marker not in parser:
            found.append(
                Violation("svcmgr-dynamic-manifest", parser_rel, 1,
                          f"parser policy marker missing: {marker}")
            )

    configs = (
        "user/rootfs_overlay/etc/a20/services.conf",
        "packages/overlay/server/etc/a20/services.conf",
    )
    for rel in configs:
        text = tree.read(rel)
        if text is None:
            found.append(_missing("svcmgr-dynamic-manifest", rel))
            continue
        for marker in ("[service authd]", "linux_abi = 1", "allow_gid = any"):
            if marker not in text:
                found.append(
                    Violation("svcmgr-dynamic-manifest", rel, 1,
                              f"service manifest missing {marker}")
                )
    rootfs_conf = tree.read(configs[0]) or ""
    for marker in ("gid = a20-rawio", "gid = a20-admin",
                   "%A20_UFSD_BLK%", "path = /bin/rtcd-%ARCH%.a20drv"):
        if marker not in rootfs_conf:
            found.append(
                Violation("svcmgr-dynamic-manifest", configs[0], 1,
                          f"rootfs manifest missing {marker}")
            )
    return found


@rule("server-auth-single-path")
def check_server_auth_single_path(tree: SourceTree) -> List[Violation]:
    """The server world must use a20-authd/a20-login, not BusyBox applets."""
    rel = "packages/overlay/server/sbin/init"
    code = tree.read(rel)
    if code is None:
        return [_missing("server-auth-single-path", rel)]
    code = strip_comments(code)
    found: List[Violation] = []
    for marker in ("a20-svcmgr", "--authd-only", "a20-authd", "a20-login"):
        if marker not in code:
            found.append(
                Violation(
                    "server-auth-single-path",
                    rel,
                    1,
                    f"server init does not use {marker}",
                )
            )
    if not re.search(r"(?m)^\s*/bin/a20-login\s*$", code):
        found.append(
            Violation(
                "server-auth-single-path",
                rel,
                1,
                "server init does not run the a20-login loop",
            )
        )
    for pattern, detail in (
        (r"(?m)^\s*/bin/login(?:\s|$)", "invokes Alpine /bin/login"),
        (r"(?m)^\s*passwd\s+root(?:\s|$)", "invokes Alpine passwd root"),
    ):
        match = re.search(pattern, code)
        if match:
            found.append(
                Violation(
                    "server-auth-single-path",
                    rel,
                    line_of(code, match.start()),
                    detail,
                )
            )
    if "rm -f /bin/login" not in code:
        found.append(
            Violation(
                "server-auth-single-path",
                rel,
                1,
                "server init does not remove the Alpine login applet",
            )
        )
    return found


@rule("server-ssh-authd")
def check_server_ssh_authd(tree: SourceTree) -> List[Violation]:
    """Password SSH must go through the authd shim, never Dropbear's shadow."""
    found: List[Violation] = []
    init_rel = "packages/overlay/server/sbin/init"
    init = tree.read(init_rel)
    if init is None:
        found.append(_missing("server-ssh-authd", init_rel))
    else:
        code = strip_comments(init)
        if "liba20authshim.so" not in code or "LD_PRELOAD=" not in code:
            found.append(
                Violation(
                    "server-ssh-authd",
                    init_rel,
                    1,
                    "Dropbear is not started with the authd LD_PRELOAD shim",
                )
            )
        if not re.search(r"dropbear\s+-p\s+22", code):
            found.append(
                Violation(
                    "server-ssh-authd",
                    init_rel,
                    1,
                    "Dropbear is not started normally on port 22",
                )
            )
        if re.search(r"dropbear\s+-s\b", code):
            found.append(
                Violation(
                    "server-ssh-authd",
                    init_rel,
                    1,
                    "Dropbear still has the temporary -s password-auth bypass",
                )
            )

    shim_rel = "user/svc/dropbear_authshim.c"
    shim = tree.read(shim_rel)
    if shim is None:
        found.append(_missing("server-ssh-authd", shim_rel))
    else:
        code = strip_comments(shim)
        for marker in ("getspnam", "crypt", "A20_AUTHD_OP_VERIFY",
                       "A20_AUTHD_SOCKET"):
            if marker not in code:
                found.append(
                    Violation(
                        "server-ssh-authd",
                        shim_rel,
                        1,
                        f"shim missing authd path marker: {marker}",
                    )
                )
        if "A20_SHIM_SENTINEL" not in code:
            found.append(
                Violation(
                    "server-ssh-authd",
                    shim_rel,
                    1,
                    "shim must return a synthetic verifier, not the shadow hash",
                )
            )

    recipe_rel = "packages/recipes/a20-auth.toml"
    recipe = tree.read(recipe_rel)
    if recipe is None:
        found.append(_missing("server-ssh-authd", recipe_rel))
    elif "/usr/lib/liba20authshim.so" not in recipe:
        found.append(
            Violation(
                "server-ssh-authd",
                recipe_rel,
                1,
                "a20-auth package does not install the Dropbear shim",
            )
        )
    return found


@rule("session-policy-compiled")
def check_session_policy_compiled(tree: SourceTree) -> List[Violation]:
    """auth.conf -> compiled policy -> login setrlimit/capdrop and spawn v4."""
    found: List[Violation] = []

    auth_rel = "user/lib/a20auth/auth.c"
    auth = tree.read(auth_rel)
    if auth is None:
        found.append(_missing("session-policy-compiled", auth_rel))
    else:
        code = strip_comments(auth)
        for marker in ("session_cap_bounding", "session_rlimit_",
                       "parse_u64_or_unlimited", "session_landlock_handled",
                       "session_landlock_rule", "session_mls_ceiling",
                       "a20_auth_session_policy_compile"):
            if marker not in code:
                found.append(
                    Violation("session-policy-compiled", auth_rel, 1,
                              f"auth policy compiler missing: {marker}"))

    cli_rel = "user/lib/a20auth/auth_cli.c"
    cli = tree.read(cli_rel)
    if cli is None:
        found.append(_missing("session-policy-compiled", cli_rel))
    else:
        code = strip_comments(cli)
        for marker in ("apply_session_policy", "setrlimit",
                       "PR_CAPBSET_DROP", "RLIMIT_NOFILE",
                       "apply_session_landlock", "SYS_landlock_restrict_self",
                       "apply_session_mls_ceiling",
                       "A20_SESSION_PR_MLS_CEILING"):
            if marker not in code:
                found.append(
                    Violation("session-policy-compiled", cli_rel, 1,
                              f"login baseline application missing: {marker}"))

    login_rel = "user/cmds/core/a20-login.c"
    login = tree.read(login_rel)
    if login is None:
        found.append(_missing("session-policy-compiled", login_rel))
    else:
        code = strip_comments(login)
        if "a20_authd_login_session(" not in code or \
                "a20_start_session(" not in code or "&session_policy" not in code:
            found.append(
                Violation("session-policy-compiled", login_rel, 1,
                          "login does not fetch/pass the compiled session policy"))

    worker_rel = "user/svc/session_worker.c"
    worker = tree.read(worker_rel)
    if worker is None:
        found.append(_missing("session-policy-compiled", worker_rel))
    else:
        code = strip_comments(worker)
        for marker in ("A20_AUTHD_OP_SESSION_POLICY", "ta.version = 6",
                       "ta.cap_bounding", "ta.rlimit_mask",
                       "ta.landlock_handled_access",
                       "ta.clearance_ceiling"):
            if marker not in code:
                found.append(
                    Violation("session-policy-compiled", worker_rel, 1,
                              f"broker baseline application missing: {marker}"))

    core_rel = "kernel/abi/native/sys_core.c"
    core = tree.read(core_rel)
    if core is None:
        found.append(_missing("session-policy-compiled", core_rel))
    else:
        code = strip_comments(core)
        for marker in ("spawn_apply_limits", "A20_SPAWN_RLIMIT_NOFILE",
                       "A20_SPAWN_RLIMIT_STACK", "CAP_BOUNDING_VALID",
                       "spawn_apply_landlock", "landlock_install_task_rules"):
            if marker not in code:
                found.append(
                    Violation("session-policy-compiled", core_rel, 1,
                              f"spawn v6 baseline application missing: {marker}"))

    for rel in ("user/rootfs_overlay/etc/a20/auth.conf",
                "packages/overlay/server/etc/a20/auth.conf"):
        text = tree.read(rel)
        if text is None:
            found.append(_missing("session-policy-compiled", rel))
            continue
        for marker in ("session_cap_bounding", "session_rlimit_nofile",
                       "session_rlimit_as", "session_landlock_handled",
                       "session_landlock_rule", "session_mls_ceiling"):
            if marker not in text:
                found.append(
                    Violation("session-policy-compiled", rel, 1,
                              f"session baseline key missing: {marker}"))
    return found


@rule("su-session-broker")
def check_su_session_broker(tree: SourceTree) -> List[Violation]:
    """su must be a non-setuid client; the broker drops creds via spawn v3."""
    found: List[Violation] = []
    su_rel = "user/cmds/core/a20-su.c"
    su = tree.read(su_rel)
    if su is None:
        found.append(_missing("su-session-broker", su_rel))
    else:
        code = strip_comments(su)
        for marker in ("A20_SESSION_SOCKET", "SCM_RIGHTS",
                       "A20_SESSION_E_AUTH"):
            if marker not in code:
                found.append(
                    Violation("su-session-broker", su_rel, 1,
                              f"su client missing broker marker: {marker}"))
        for forbidden in ("setresuid", "setresgid", "setsid",
                          "a20_start_session", "a20_authd_verify"):
            if forbidden in code:
                found.append(
                    Violation("su-session-broker", su_rel, 1,
                              f"su still performs local privilege/auth work: "
                              f"{forbidden}"))

    worker_rel = "user/svc/session_worker.c"
    worker = tree.read(worker_rel)
    if worker is None:
        found.append(_missing("su-session-broker", worker_rel))
    else:
        code = strip_comments(worker)
        for marker in ("A20_SPAWN_SET_CREDENTIALS", "A20_AUTHD_OP_VERIFY",
                       "A20_SYS_task_spawn", "ta.uid = account.uid",
                       "ta.gid = account.gid"):
            if marker not in code:
                found.append(
                    Violation("su-session-broker", worker_rel, 1,
                              f"worker missing credential-drop marker: {marker}"))

    exec_rel = "user/svc/session_exec.c"
    executable = tree.read(exec_rel)
    if executable is None:
        found.append(_missing("su-session-broker", exec_rel))
    else:
        code = strip_comments(executable)
        for marker in ("a20_task_adopt", "a20_task_execve"):
            if marker not in code:
                found.append(
                    Violation("su-session-broker", exec_rel, 1,
                              f"session exec missing {marker}"))
        for forbidden in ("setresuid", "setresgid", "setuid(", "setgid("):
            if forbidden in code:
                found.append(
                    Violation("su-session-broker", exec_rel, 1,
                              f"session exec performs a credential write: "
                              f"{forbidden}"))

    # No installation path may reintroduce a setuid a20-su.
    for rel in ("packages/recipes/a20-auth.toml",
                "user/rootfs_busybox/etc/init.d/rcS",
                "packages/overlay/server/sbin/init",
                "kernel/fs/rootfs_user.c"):
        text = tree.read(rel)
        if text is None:
            found.append(_missing("su-session-broker", rel))
            continue
        code = strip_comments(text) if rel.endswith(".c") else text
        for marker in ("4755", "04755"):
            if marker in code:
                found.append(
                    Violation("su-session-broker", rel, 1,
                              f"setuid installation marker remains: {marker}"))
    return found


@rule("security-host-portability")
def check_security_host_portability(tree: SourceTree) -> List[Violation]:
    found: List[Violation] = []
    rel = "kernel/security/keyring.rs"
    code = tree.read(rel)
    if code is None:
        found.append(_missing("security-host-portability", rel))
    else:
        if re.search(r"\[\s*(?:i8|0i8)\s*;", code):
            found.append(
                Violation(
                    "security-host-portability",
                    rel,
                    1,
                    "C string buffer assumes i8; use c_char",
                )
            )
        if "as c_char" not in code:
            found.append(
                Violation(
                    "security-host-portability",
                    rel,
                    1,
                    "C string buffer must be built from c_char",
                )
            )

    rel = "tools/security/keyring_host_test.sh"
    code = tree.read(rel)
    if code is None:
        found.append(_missing("security-host-portability", rel))
    else:
        if 'if [ -x "$lease" ]' not in code:
            found.append(
                Violation(
                    "security-host-portability",
                    rel,
                    1,
                    "external build lease must remain optional",
                )
            )
        if "rustc --edition=2021 --test" not in code:
            found.append(
                Violation(
                    "security-host-portability",
                    rel,
                    1,
                    "direct rustc host-test fallback is missing",
                )
            )
    return found


@rule("gate-wiring")
def check_gate_wiring(tree: SourceTree) -> List[Violation]:
    """The two gates must exist and `make check` must actually run them."""
    sources = []
    top = tree.read("Makefile")
    if top is not None:
        sources.append(("Makefile", top))
    mkdir = tree.root / "tools" / "mk"
    if mkdir.is_dir():
        for path in sorted(mkdir.glob("*.mk")):
            rel = path.relative_to(tree.root).as_posix()
            text = tree.read(rel)
            if text is not None:
                sources.append((rel, text))
    if not sources:
        return [_missing("gate-wiring", "Makefile or tools/mk/*.mk")]

    found: List[Violation] = []
    combined = "\n".join(text for _rel, text in sources)
    for target in ("check-honesty-policy:", "check-security-host:"):
        if target not in combined:
            found.append(
                Violation(
                    "gate-wiring",
                    "tools/mk/selftests.mk",
                    1,
                    f"missing target {target}",
                )
            )
    match = re.search(r"^check:[^\n]*$", combined, re.MULTILINE)
    for dep in ("check-honesty-policy", "check-security-host"):
        if not match or dep not in match.group(0):
            found.append(
                Violation(
                    "gate-wiring",
                    "tools/mk/selftests.mk",
                    1,
                    f"check: does not depend on {dep}",
                )
            )
    honesty = re.search(
        r"^check-honesty-policy:\n((?:\t[^\n]*\n)+)", combined, re.MULTILINE
    )
    if not honesty or "--self-test" not in honesty.group(1):
        found.append(
            Violation(
                "gate-wiring",
                "tools/mk/selftests.mk",
                1,
                "check-honesty-policy does not run the self-test",
            )
        )
    return found


# ---------------------------------------------------------------------------
# Runner and self-test
# ---------------------------------------------------------------------------

def collect(tree: SourceTree, only: Optional[str] = None) -> List[Violation]:
    found: List[Violation] = []
    for name, checker in RULES:
        if only is not None and name != only:
            continue
        found.extend(checker(tree))
    return found


def selftest(root: Path) -> int:
    """Inject one regression per rule into a temp copy and require a failure."""

    # rule -> (file copied from the real tree, clean->broken mutation)
    cases = {
        "cred-projection-write": [
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nvoid honesty_injected(task_t *t) { t->cred.euid = 0; }\n",
            ),
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nvoid honesty_injected(task_t *t, task_t *src) "
                  "{ t->cred = src->cred; }\n",
            ),
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nvoid honesty_injected(task_t *t) { t->cred.ngroups++; }\n",
            ),
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nvoid honesty_injected(task_t *t) "
                  "{ memset(&t->cred, 0, sizeof(t->cred)); }\n",
            ),
        ],
        "raw-root-authorization": [
            (
                "kernel/security/envelope.c",
                lambda text: text
                + "\nint honesty_injected(task_t *t) "
                  "{ return t && t->cred.euid == 0; }\n",
            ),
            (
                "kernel/security/envelope.c",
                lambda text: text
                + "\nint honesty_injected(task_t *t) "
                  "{ return t && t->cred.euid == 0U; }\n",
            ),
            (
                "kernel/security/envelope.c",
                lambda text: text
                + "\nint honesty_injected(task_t *t) "
                  "{ return t && !t->cred.uid; }\n",
            ),
        ],
        "dac-mode-shift": [
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nint honesty_injected(uint32_t mode, int shift) "
                  "{ return (mode >> shift) & 7; }\n",
            ),
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nint honesty_injected(uint32_t st_mode) "
                  "{ return (st_mode >> 6) & 7; }\n",
            ),
            (
                "kernel/security/audit.c",
                lambda text: text
                + "\nint honesty_injected(uint32_t mode) "
                  "{ mode >>= 6; return mode & 7; }\n",
            ),
        ],
        "audit-read-capability": (
            "kernel/abi/linux/sys_a20_bridge.c",
            lambda text: text.replace(
                "if (!sec_audit_read_allowed(cur))",
                "if (!(cur && cur->cred.euid == 0))",
            ),
        ),
        "security-module-cred-snapshot": (
            "kernel/security/envelope.c",
            lambda text: text
            + "\nint honesty_injected(task_t *t) "
              "{ return (int)t->cred.euid; }\n",
        ),
        "audit-event-snapshot": (
            "kernel/security/audit.c",
            lambda text: text.replace(
                "sec_cred_t *sc = task_cred_snapshot(t);",
                "sec_cred_t *sc = 0; (void)t->cred.uid;",
            ),
        ),
        "envelope-admin-capability": (
            "kernel/security/envelope.c",
            lambda text: text.replace(
                "proc_has_cap(caller, CAP_SYS_ADMIN)",
                "caller->cred.uid == 0",
            ),
        ),
        "snapshot-fail-closed": (
            "kernel/security/cred.c",
            lambda text: text.replace(
                "if (t->sec_cred_retired_count >= SEC_CRED_RETIRED_MAX) {",
                "if (0) {",
            ),
        ),
        "channel-cred-snapshot-fail-closed": [
            (
                "kernel/ipc/a20_channel.c",
                lambda text: text.replace("if (sender && !sc)", "if (0)"),
            ),
            (
                "kernel/abi/native/sys_native_ipc.c",
                lambda text: text.replace(
                    "if (!task_cred_snapshot(cur)) return -A20_ERR_ACCESS;",
                    "if (0) return -A20_ERR_ACCESS;",
                    1,
                ),
            ),
        ],
        "peercred-effective-ids": (
            "kernel/net/socket/socket_unix.c",
            lambda text: text.replace(
                "*uid = (int32_t)cur->cred.euid;\n    *gid = "
                "(int32_t)cur->cred.egid;",
                "*uid = (int32_t)cur->cred.uid;\n    *gid = "
                "(int32_t)cur->cred.gid;",
            ),
        ),
        "authd-multiplexed": (
            "user/lib/a20auth/authd_server.c",
            lambda text: text.replace("poll(pfd, n, 1000)", "usleep(1000)"),
        ),
        "auth-cli-single-path": (
            "user/cmds/core/a20-login.c",
            lambda text: text.replace("a20_authd_lookup(", "a20_auth_lookup(")
            + "\nvoid honesty_injected(a20_account_t *a) "
              "{ a20_auth_verify_password(\"\", \"root\", \"x\", a); }\n",
        ),
        "fixed-rust-c-fallbacks": (
            "kernel/ipc/sysv_sem.c",
            lambda text: text
            + "\n#ifndef CONFIG_SYSV_SEM_RUST\nint honesty_injected;\n#endif\n",
        ),
        "svcmgr-single-implementation": (
            "tools/mk/targets-native-services.mk",
            lambda text: text
            + "\n$(NATIVE_SVCMGR_BIN): user/svc/svcmgr.c\n",
        ),
        "svcmgr-dynamic-manifest": (
            "user/svc/svcmgr_manifest.c",
            lambda text: text.replace("info.uid != 0", "info.uid != 1"),
        ),
        "server-auth-single-path": (
            "packages/overlay/server/sbin/init",
            lambda text: text.replace("/bin/a20-login", "/bin/login"),
        ),
        "server-ssh-authd": (
            "packages/overlay/server/sbin/init",
            lambda text: text.replace(
                "LD_PRELOAD=/usr/lib/liba20authshim.so dropbear -p 22",
                "dropbear -s -p 22",
            ),
        ),
        "session-policy-compiled": (
            "user/lib/a20auth/auth.c",
            lambda text: text.replace('"session_cap_bounding"',
                                      '"honesty_removed_key"'),
        ),
        "su-session-broker": (
            "user/cmds/core/a20-su.c",
            lambda text: text
            + "\nvoid honesty_injected(void) { setresuid(0, 0, 0); }\n",
        ),
        "security-host-portability": (
            "kernel/security/keyring.rs",
            lambda text: text.replace("[0 as c_char;", "[0i8;"),
        ),
        "gate-wiring": (
            "tools/mk/selftests.mk",
            lambda text: text.replace("check-honesty-policy:", "removed-target:"),
        ),
    }

    failures = 0
    for name, _checker in RULES:
        if name not in cases:
            print(f"HONESTY_SELFTEST: no fixture for {name}", file=sys.stderr)
            failures += 1
            continue
        raw_cases = cases[name]
        entries = raw_cases if isinstance(raw_cases, list) else [raw_cases]
        for case_no, (rel, mutate) in enumerate(entries):
            source = root / rel
            if not source.is_file():
                print(f"HONESTY_SELFTEST: missing {rel}", file=sys.stderr)
                failures += 1
                continue
            original = source.read_text(encoding="utf-8", errors="replace")
            broken = mutate(original)
            if broken == original:
                print(
                    f"HONESTY_SELFTEST: {name}[{case_no}]: mutation did not apply",
                    file=sys.stderr,
                )
                failures += 1
                continue

            with tempfile.TemporaryDirectory(prefix="a20-honesty-") as tmp:
                tree_root = Path(tmp)
                target = tree_root / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(broken, encoding="utf-8")
                violations = collect(SourceTree(tree_root), only=name)
                if not violations:
                    print(
                        f"HONESTY_SELFTEST: {name}[{case_no}]: regression was "
                        "not detected",
                        file=sys.stderr,
                    )
                    failures += 1

    if failures:
        print(f"HONESTY_SELFTEST: FAIL ({failures})", file=sys.stderr)
        return 1
    print(f"HONESTY_SELFTEST: PASS ({len(RULES)} rules rejected their regression)")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parents[2],
        help="repository root (default: parent of tools/security)",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="inject each regression into a temp copy and require detection",
    )
    args = parser.parse_args(argv)

    root = args.root.resolve()
    if not (root / "kernel").is_dir():
        print(f"HONESTY_POLICY: {root} is not a kernel tree", file=sys.stderr)
        return 2

    if args.self_test:
        return selftest(root)

    violations = collect(SourceTree(root))
    for violation in violations:
        print(violation.render(), file=sys.stderr)
    if violations:
        print(
            f"HONESTY_POLICY: FAIL ({len(violations)} violations)",
            file=sys.stderr,
        )
        return 1
    print(f"HONESTY_POLICY: PASS ({len(RULES)} invariants)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
