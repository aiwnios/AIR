#!/usr/bin/env python3
"""Verify the Java-hosted AIR emitter's scalar and predicate code paths."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile


def major(tool, pattern):
    probe = subprocess.run(
        [tool, "-version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, timeout=20, check=True,
    )
    match = re.search(pattern, probe.stdout)
    if not match:
        raise RuntimeError(f"Unrecognized version for {tool}: {probe.stdout.strip()}")
    return int(match.group(1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java", default="java")
    parser.add_argument("--javac", default="javac")
    parser.add_argument("--skip-is-success", action="store_true")
    args = parser.parse_args()
    if min(major(args.javac, r"\bjavac\s+(\d+)"),
           major(args.java, r'\b(?:openjdk|java) version "(\d+)')) < 24:
        print("Skipped: the Java AIR emitter requires JDK 24 or newer")
        return 0 if args.skip_is_success else 77

    tests = Path(__file__).resolve().parent
    runtime = tests.parent / "runtime/java24/air/runtime/AirWordClass.java"
    oracles = ("JvmWordClassOracle", "JvmPredicateBranchOracle")
    with tempfile.TemporaryDirectory(prefix="air-jvm-word-class-") as tmp:
        subprocess.run(
            [args.javac, "--release", "24", "-d", tmp, runtime,
             *(tests / (oracle + ".java") for oracle in oracles)],
            check=True, timeout=60,
        )
        for oracle in oracles:
            opts = [args.java, "-Xverify:all", "--illegal-native-access=deny"]
            subprocess.run([*opts, "-cp", tmp, oracle], check=True, timeout=60)
            subprocess.run([*opts, "-Xint", "-cp", tmp, oracle], check=True, timeout=60)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
