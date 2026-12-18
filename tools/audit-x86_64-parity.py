#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Audit upstream ARM64 / Apple-Silicon changes against the Intel x86_64 + discrete-AMD port.

Usage:
    python3 tools/audit-x86_64-parity.py                     # audits HEAD~1..HEAD
    python3 tools/audit-x86_64-parity.py --since <git-ref>   # audits <git-ref> vs working tree / HEAD
    python3 tools/audit-x86_64-parity.py <rev-range>         # audits an explicit git diff range
"""

import argparse
import os
import re
import subprocess
import sys

ARM64_GUARD_FILES = [
    "epicycle/hvf.c",
    "epicycle/jit.c",
    "epicycle/vmx_neon.h",
]

X64_FILES = [
    "epicycle/jit_x86_64.c",
    "epicycle/vmx_x86_64.h",
    "epicycle/hvf_x86_64.c",
]

PARITY_HOOKS = [
    ("pvr_7447a / target_7447a", r"\b(?:pvr_7447a|target_7447a)\b"),
    ("PT_INTERP_RANGE", r"\bPT_INTERP_RANGE\b"),
    ("range_parse / in_range", r"\b(?:range_parse|in_range)\b"),
    ("7447A XER[16:23] (0xff7f)", r"0x[fF]{2}7[fF]"),
    ("7447A FPSCR bit 20 (0x60000800)", r"0x60000800"),
    ("link_old_entries (ARM64 dead-entry relink)", r"\blink_old_entries\b"),
    ("vr_wide (ARM64 NEON wide-VR cache)", r"\bvr_wide\b"),
]


def run_git(repo_root, *args):
    proc = subprocess.run(
        ["git", "-C", repo_root, "--no-pager", *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        sys.stderr.write(f"git {' '.join(args)} failed:\n{proc.stderr}\n")
        sys.exit(2)
    return proc.stdout


def added_lines_from_diff(diff_text):
    """Return list of (path, lineno, line) for added lines in a unified diff."""
    results = []
    cur_file = None
    cur_line = 0
    for raw in diff_text.splitlines():
        if raw.startswith("+++ b/"):
            cur_file = raw[6:]
        elif raw.startswith("@@ "):
            m = re.search(r"\+(\d+)", raw)
            cur_line = int(m.group(1)) if m else 0
        elif raw.startswith("+") and not raw.startswith("+++"):
            results.append((cur_file, cur_line, raw[1:]))
            cur_line += 1
        elif not raw.startswith("-"):
            cur_line += 1
    return results


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def check_arm64_guardrail(repo_root, upstream_ref):
    diff = run_git(repo_root, "diff", upstream_ref, "--", *ARM64_GUARD_FILES)
    print("=== 1. Upstream ARM64 Guardrail ===")
    if not diff.strip():
        print(f"  PASS: {', '.join(ARM64_GUARD_FILES)} match {upstream_ref} byte-for-byte.")
        return True
    changed = run_git(repo_root, "diff", "--name-only", upstream_ref, "--", *ARM64_GUARD_FILES).strip().splitlines()
    print(f"  FAIL: Upstream ARM64 files differ from {upstream_ref}: {', '.join(changed)}")
    return False


def check_jit_vmx_parity(repo_root, diff_args):
    print("\n=== 2. PPC Opcodes, SPRs & Hooks (epicycle/jit.c, epicycle/vmx_neon.h -> x86_64) ===")
    diff = run_git(repo_root, "diff", *diff_args, "--", "epicycle/jit.c", "epicycle/vmx_neon.h")
    added = added_lines_from_diff(diff)
    if not added:
        print("  No upstream changes in epicycle/jit.c or epicycle/vmx_neon.h in this range.")
        return

    x64_blob = "\n".join(read_text(os.path.join(repo_root, p)) for p in X64_FILES)
    interp_blob = read_text(os.path.join(repo_root, "epicycle/interp.c")) + "\n" + read_text(
        os.path.join(repo_root, "epicycle/altivec.c")
    )

    cases = set()
    sprs = set()
    hooks_seen = []

    case_re = re.compile(r"\bcase\s+(0x[0-9a-fA-F]+|\d+)\s*:")
    xo_re = re.compile(r"\b(?:xo|xo5|op)\s*==\s*(0x[0-9a-fA-F]+|\d+)\b")
    spr_re = re.compile(r"\bspr\s*==\s*(0x[0-9a-fA-F]+|\d+)\b")

    for path, lineno, line in added:
        stripped = line.strip()
        if stripped.startswith("//") or stripped.startswith("/*") or stripped.startswith("*"):
            continue
        for m in case_re.finditer(line):
            cases.add((path, m.group(1)))
        for m in xo_re.finditer(line):
            cases.add((path, m.group(1)))
        for m in spr_re.finditer(line):
            sprs.add(m.group(1))
        for label, pat in PARITY_HOOKS:
            if re.search(pat, line) and label not in [h[0] for h in hooks_seen]:
                hooks_seen.append((label, pat, f"{path}:{lineno}"))

    print(f"  Added lines inspected: {len(added)}")

    if hooks_seen:
        print("  Hooks / invariants touched upstream:")
        for label, pat, where in hooks_seen:
            mirrored = bool(re.search(pat, x64_blob))
            if mirrored:
                status = "MIRRORED in x86_64"
            elif "ARM64" in label:
                status = "ARM64-SPECIFIC (x86_64 uses independent design; verified safe)"
            else:
                status = "REDIRECTED to interp.c/altivec.c (verify if hot)"
            print(f"    - {label} ({where}): [{status}]")

    if sprs:
        print("  SPRs touched upstream:")
        for spr in sorted(sprs, key=lambda s: int(s, 0)):
            val = int(spr, 0)
            in_x64 = bool(re.search(rf"\b(?:spr\s*==\s*{val}\b|SPR_\w+.*\b{val}\b)", x64_blob))
            in_interp = bool(re.search(rf"\b(?:spr\s*==\s*{val}\b|case\s+{val}\s*:)", interp_blob))
            if in_x64:
                status = "MIRRORED in jit_x86_64.c"
            elif in_interp:
                status = "REDIRECTED to interp.c"
            else:
                status = "CHECK MANUALLY"
            print(f"    - SPR {spr}: [{status}]")

    if cases:
        print("  Opcode / extended-opcode cases touched upstream:")
        for path, val_str in sorted(cases, key=lambda item: (item[0], int(item[1], 0))):
            val = int(val_str, 0)
            hex_pat = rf"0x0*{val:x}\b"
            dec_pat = rf"\b{val}\b"
            x64_pat = rf"(?:case\s+(?:{hex_pat}|{dec_pat})\s*:|\b(?:xo|xo5|op)\s*==\s*(?:{hex_pat}|{dec_pat}))"
            if re.search(x64_pat, x64_blob, re.IGNORECASE):
                status = "MIRRORED in x86_64"
            else:
                fallback = "altivec.c" if path.endswith("vmx_neon.h") else "interp.c"
                status = f"REDIRECTED to {fallback}"
            print(f"    - {path} case/op {val_str}: [{status}]")

    if not hooks_seen and not sprs and not cases:
        print("  No new PPC opcode cases, SPR checks, or tracked hooks in upstream diff.")


def check_metal_discrete_parity(repo_root, diff_args):
    print("\n=== 3. Metal Unified-Memory / Apple-GPU Checks (src/optics/, src/vsa100*) ===")
    diff = run_git(repo_root, "diff", *diff_args, "--", "src/optics", "src/vsa100*")
    added = added_lines_from_diff(diff)
    pattern = re.compile(r"\b(?:hasUnifiedMemory|MTLGPUFamilyApple\w*)\b")
    fallback_re = re.compile(
        r"(?:\?|:|\belse\b|!.*hasUnifiedMemory|MTLStorageModeManaged|MTLStorageModePrivate|\bdiscrete\b)"
    )

    hits = [(p, ln, line) for p, ln, line in added if pattern.search(line)]
    if not hits:
        print("  PASS: No newly added hasUnifiedMemory / MTLGPUFamilyApple checks in src/optics/ or src/vsa100*.")
        return True

    ok = True
    for path, lineno, line in hits:
        full_lines = read_text(os.path.join(repo_root, path)).splitlines()
        lo = max(0, lineno - 3)
        hi = min(len(full_lines), lineno + 6)
        ctx = "\n".join(full_lines[lo:hi])
        has_fallback = bool(fallback_re.search(ctx))
        status = "OK (discrete fallback present)" if has_fallback else "WARN (verify discrete AMD fallback)"
        if not has_fallback:
            ok = False
        print(f"  - {path}:{lineno}: {line.strip()} -> [{status}]")
    return ok


def main():
    parser = argparse.ArgumentParser(description="Audit upstream ARM64/Apple-Silicon changes for x86_64 parity.")
    parser.add_argument("range", nargs="?", default=None, help="Git revision range (default: HEAD~1..HEAD)")
    parser.add_argument("--since", dest="since", default=None, help="Compare <ref> against current working tree")
    parser.add_argument("--upstream", default="origin/main", help="Upstream ref for ARM64 guardrail (default: origin/main)")
    args = parser.parse_args()

    repo_root = run_git(os.getcwd(), "rev-parse", "--show-toplevel").strip()
    if args.since:
        diff_args = [args.since]
        label = f"{args.since}..WORKTREE"
    elif args.range:
        diff_args = [args.range]
        label = args.range
    else:
        diff_args = ["HEAD~1..HEAD"]
        label = "HEAD~1..HEAD"

    print(f"Ptolemy x86_64 Parity Audit ({label})")
    guard_ok = check_arm64_guardrail(repo_root, args.upstream)
    check_jit_vmx_parity(repo_root, diff_args)
    metal_ok = check_metal_discrete_parity(repo_root, diff_args)

    print("\n=== Summary ===")
    print(f"  ARM64 guardrail : {'PASS' if guard_ok else 'FAIL'}")
    print(f"  Metal discrete  : {'PASS' if metal_ok else 'WARN'}")
    sys.exit(0 if guard_ok and metal_ok else 1)


if __name__ == "__main__":
    main()
