#!/usr/bin/env python3
"""Check an AIR module's public API, disassembly, and verified Java execution."""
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


def verify(opts, directory):
    run([opts.emitter, "AirModule.class"], directory)
    code = run([opts.javap, "-p", "-classpath", ".", "-s", "-c", "AirModule"], directory)
    for expected in ("invokestatic", "getstatic", "putstatic", "descriptor: (F)F", "descriptor: (J)V", "Method set:(J)V"):
        if expected not in code:
            raise RuntimeError(f"Missing {expected} in module disassembly:\n{code}")
    oracle = Path(__file__).resolve().with_name("JvmModuleOracle.java")
    run([opts.javac, "-classpath", ".", "-d", ".", oracle], directory)
    print(run([opts.java, "-Xverify:all", "-classpath", ".", "JvmModuleOracle"], directory).strip())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emitter", type=lambda p: Path(p).resolve())
    for name in ("java", "javac", "javap"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-module-") as directory:
        verify(args, Path(directory))
