#!/usr/bin/env python3
"""Differential gate between the two AIRRules embeddings of one catalog.

GENERATED is the harness linked against the build-tree C emitted by
gen_optimizer_rules.py; BOOTSTRAP is the same harness with
AIR_USE_GENERATED_REWRITE_RULES cleared, so it consumes the checked-in
include/air/bootstrap snapshot that the Python-free C bootstrap uses.

The harness is deterministic (fixed seed, bounded draws), so identical
decisions must produce byte-identical output: every rule family PASS line,
the expr_rules/cases counters and the number of rules that actually fired.
The summary separately counts e-graph rewrites (AIR library entry point) and
local-combine rewrites (inline in the harness translation unit, so the
bootstrap executable runs them from the snapshot), digests every generated
target decision, the register-packet fields and the frame-reload draft
decisions, and replays every CFG adapter case. Each section must appear with
a positive decision count, so the snapshot is proven live rather than just
present.

Usage: compare_rule_decisions.py GENERATED BOOTSTRAP
"""
import re
import subprocess
import sys

# One entry per harness section that must have run in the bootstrap embedding.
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
        raise SystemExit("usage: compare_rule_decisions.py GENERATED BOOTSTRAP")
    generated = run("generated", sys.argv[1])
    bootstrap = run("bootstrap", sys.argv[2])
    if generated != bootstrap:
        raise SystemExit(
            "AIRRules decision drift between the generated C and the "
            "bootstrap snapshot.\n"
            f"--- generated ---\n{generated}"
            f"--- bootstrap ---\n{bootstrap}")
    for label, pattern in REQUIRED_SECTIONS:
        match = re.search(pattern, bootstrap)
        if match is None or int(match[1]) == 0:
            raise SystemExit(
                f"The bootstrap snapshot produced no {label} decision; the "
                f"harness did not exercise it:\n{bootstrap}")
    for case in REQUIRED_CFG_CASES:
        if f"AIR_RULE_DIFFERENTIAL_CFG_PASS {case}" not in bootstrap:
            raise SystemExit(
                f"The bootstrap snapshot did not replay the {case} CFG adapter; "
                f"the harness did not exercise it:\n{bootstrap}")
    print(f"AIRRules embeddings agree: {bootstrap.strip()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
