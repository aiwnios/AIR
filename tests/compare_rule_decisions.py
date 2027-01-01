#!/usr/bin/env python3
"""Check current C decisions against the pinned pre-migration deterministic oracle."""
import re, subprocess, sys
from pathlib import Path

REQUIRED_SECTIONS = (
    ("expression summary", r"AIR_RULE_DIFFERENTIAL_PASS expr_rules=(\d+)"),
    ("local combine", r"rules_with_local_rewrite=(\d+)"),
    ("target selection", r"AIR_RULE_DIFFERENTIAL_TARGET_PASS .*decisions=(\d+)"),
    ("register packets", r"AIR_RULE_DIFFERENTIAL_REGISTER_PASS fields=(\d+)"),
    ("frame reload", r"AIR_RULE_DIFFERENTIAL_FRAME_PASS decisions=(\d+)"),
)

REQUIRED_CFG_CASES = (
    "jump_forwarding",
    "taken_natural_bypass",
    "repeated_test_join",
    "bridge_slot_branch",
    "phi_slot_operands",
    "phi_literal_branch",
    "loop_test_header",
    "edge_split_bridge",
    "phi_merge_bridge",
)


def run(which, path):
    proc = subprocess.run([path], capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(
            f"{which} AIRRules harness failed ({proc.returncode}):\n"
            f"{proc.stdout}{proc.stderr}")
    return proc.stdout


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: compare_rule_decisions.py EXECUTABLE GOLDEN_TEXT")
    generated = run("current C", sys.argv[1])
    bootstrap = Path(sys.argv[2]).read_text()
    if generated != bootstrap:
        raise SystemExit(
            "Optimizer decisions differ between current C and the "
            "pre-migration reference.\n"
            f"--- generated ---\n{generated}"
            f"--- bootstrap ---\n{bootstrap}")
    for label, pattern in REQUIRED_SECTIONS:
        match = re.search(pattern, bootstrap)
        if match is None or int(match[1]) == 0:
            raise SystemExit(
                f"The reference oracle produced no {label} decision; the "
                f"harness did not exercise it:\n{bootstrap}")
    for case in REQUIRED_CFG_CASES:
        if f"AIR_RULE_DIFFERENTIAL_CFG_PASS {case}" not in bootstrap:
            raise SystemExit(
                f"The reference oracle did not replay the {case} CFG adapter; "
                f"the harness did not exercise it:\n{bootstrap}")
    print(f"C optimizer decisions match: {bootstrap.strip()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
