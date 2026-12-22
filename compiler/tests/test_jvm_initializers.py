#!/usr/bin/env python3
"""Exercise AIR's ordered initializer API with JVM bytecode verification."""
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
    parser.add_argument("emitter", type=lambda p: Path(p).resolve())
    for name in ("java", "javac"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-initializers-") as work:
        run([args.emitter], work)
        oracle = Path(__file__).resolve().with_name("JvmInitializerOracle.java")
        run([args.javac, "-classpath", ".", "-d", ".", oracle], work)
        print(run([args.java, "-Xverify:all", "-classpath", ".", "JvmInitializerOracle"], work).strip())
