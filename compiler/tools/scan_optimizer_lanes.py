#!/usr/bin/env python3
"""Scan AIRRules lane branches for duplicate names with conflicting definitions.

Each lane tip is read through `git show`, so no branch needs to be checked out
and no build is required. Three name spaces are compared independently:

  * rule names        - the full rule text in optimizer.airrule
  * proof names       - the sealed signature in PROOFS/MEMORY_PROOFS/TARGET_PROOFS
  * match constructors - the ordered capture kinds of every `match` arm

A name present in two or more lanes with the same definition is shared
history and is reported only as a count. A name with different definitions,
or a proof registered in more than one registry, is a CONFLICT and makes the
tool exit nonzero. That is the case a merge has to resolve by hand.
"""
from __future__ import annotations

import argparse
import os
import re
import runpy
import subprocess
import sys
import tempfile
from collections import defaultdict

RULE_FILE = "compiler/src/rules/optimizer.airrule"
GENERATOR = "compiler/tools/gen_optimizer_rules.py"


def git_show(repo: str, branch: str, path: str) -> str | None:
    result = subprocess.run(["git", "-C", repo, "show", f"{branch}:{path}"],
                            capture_output=True, text=True)
    return result.stdout if result.returncode == 0 else None


def rule_blocks(text: str) -> dict[str, str]:
    """Map every rule name to its exact source block."""
    rules: dict[str, str] = {}
    current: str | None = None
    body: list[str] = []
    for line in text.splitlines():
        match = re.match(r"rule ([a-z][a-z0-9_]*)$", line)
        if match:
            current, body = match.group(1), [line]
            continue
        if current is not None:
            body.append(line)
            if line == "end":
                rules[current] = "\n".join(body)
                current = None
    return rules


def match_constructors(text: str) -> dict[str, set[tuple[str, ...]]]:
    """Map each match constructor to the capture-name tuples it is used with."""
    found: dict[str, set[tuple[str, ...]]] = defaultdict(set)
    for line in text.splitlines():
        match = re.match(r"\s*match (?:expr|cfg|target|mem)\| ([a-z][a-z0-9_]*)\((.*)\)$",
                         line)
        if match:
            names = tuple(arg.split(":")[0].strip()
                          for arg in match.group(2).split(","))
            found[match.group(1)].add(names)
    return found


def proof_signatures(generator_text: str, work: str, lane: str) -> dict[str, tuple]:
    path = os.path.join(work, lane.replace("/", "_") + ".py")
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(generator_text)
    module = runpy.run_path(path)
    signatures = {}
    for registry in ("PROOFS", "MEMORY_PROOFS", "TARGET_PROOFS"):
        for name, signature in module.get(registry, {}).items():
            signatures[name] = (registry, signature.category,
                                signature.inputs, signature.outputs)
    return signatures


def compare(title: str, per_lane: dict[str, dict[str, object]]) -> int:
    """Report shared and conflicting names; return the conflict count."""
    names: dict[str, list[tuple[str, object]]] = defaultdict(list)
    for lane, table in per_lane.items():
        for name, definition in table.items():
            names[name].append((lane, definition))
    shared = 0
    conflicts = []
    for name, entries in sorted(names.items()):
        lanes = sorted({lane for lane, _ in entries})
        if len(lanes) < 2:
            continue
        definitions = {repr(definition) for _, definition in entries}
        if len(definitions) == 1:
            shared += 1
        else:
            conflicts.append((name, entries))
    print(f"\n== {title}: {len(names)} distinct names across "
          f"{len(per_lane)} lanes; {shared} shared identically; "
          f"{len(conflicts)} conflict(s)")
    for name, entries in conflicts:
        by_definition: dict[str, list[str]] = defaultdict(list)
        for lane, definition in entries:
            by_definition[repr(definition)].append(lane)
        print(f"CONFLICT {name}")
        for definition, lanes in by_definition.items():
            print(f"  {len(lanes)} lane(s) [{', '.join(lanes)}]: {definition[:200]}")
    return len(conflicts)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--repo", default=".", help="repository root (default: .)")
    parser.add_argument("--pattern", default="refs/heads/retard/*",
                        help="for-each-ref pattern for lane branches")
    args = parser.parse_args()
    repo = os.path.abspath(args.repo)
    branches = subprocess.run(
        ["git", "-C", repo, "for-each-ref", "--format=%(refname:short)", args.pattern],
        capture_output=True, text=True, check=True).stdout.split()
    if not branches:
        print(f"no branches match {args.pattern}", file=sys.stderr)
        return 2

    rules: dict[str, dict[str, str]] = {}
    constructors: dict[str, dict[str, set[tuple[str, ...]]]] = {}
    proofs: dict[str, dict[str, tuple]] = {}
    with tempfile.TemporaryDirectory(prefix="airrules-lanes-") as work:
        for lane in branches:
            text = git_show(repo, lane, RULE_FILE)
            generator = git_show(repo, lane, GENERATOR)
            if text is None or generator is None:
                print(f"skip {lane}: no {RULE_FILE} or {GENERATOR}")
                continue
            rules[lane] = rule_blocks(text)
            constructors[lane] = match_constructors(text)
            proofs[lane] = proof_signatures(generator, work, lane)

    print("lanes: " + ", ".join(sorted(rules)))
    conflicts = compare("rule names", rules)
    conflicts += compare("proof names and signatures", proofs)
    conflicts += compare("match constructor capture lists", constructors)
    print(f"\n{'FAIL' if conflicts else 'PASS'}: {conflicts} conflict(s)")
    return 1 if conflicts else 0


if __name__ == "__main__":
    sys.exit(main())
