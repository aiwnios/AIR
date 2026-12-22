#!/usr/bin/env python3
"""Verify AIR's explicit Java address providers using live application-owned buffers."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def run(cmd, cwd):
    proc = subprocess.run(list(map(str, cmd)), cwd=cwd, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, timeout=60)
    if proc.returncode:
        raise RuntimeError(f"{cmd} returned {proc.returncode}\n{proc.stdout}{proc.stderr}")
    return proc.stdout


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("emitter", "native_memory", "static_data"):
        parser.add_argument(name, type=lambda p: Path(p).resolve())
    for name in ("java", "javac", "javap"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-address-providers-") as work:
        run([args.emitter], work)
        code = run([args.javap, "-p", "-classpath", ".", "-c", "Addresses"], work)
        # Linked embeddings can project the typed memory helper ABI onto a
        # different provider. Do not inject a standalone-only helper there.
        if "nonNullAddress" in code:
            raise RuntimeError("Standalone native-pointer helper leaked into a linked module")
        for expected in ("JvmAddressOracle$Provider.buffer:()J", "JvmAddressOracle$Provider.cell:()J"):
            if not any("invokestatic" in line and expected in line for line in code.splitlines()):
                raise RuntimeError("Missing address provider for " + expected)
        oracle = Path(__file__).resolve().with_name("JvmAddressOracle.java")
        run([args.javac, "-classpath", ".", "-d", ".", args.native_memory, args.static_data, oracle], work)
        print(run([args.java, "-Xverify:all", "-classpath", ".", "JvmAddressOracle"], work).strip())
