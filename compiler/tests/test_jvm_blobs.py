#!/usr/bin/env python3
"""Verify independently allocated embedded AIR blobs on a real JVM."""

import argparse
from pathlib import Path
import subprocess
import tempfile


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("emitter", "native_memory", "static_data", "module_blobs"):
        parser.add_argument(name, type=lambda p: Path(p).resolve())
    for name in ("java", "javac"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-blobs-") as work:
        subprocess.run([args.emitter], cwd=work, timeout=60, check=True)
        oracle = Path(__file__).resolve().with_name("JvmBlobsOracle.java")
        subprocess.run([args.javac, "-classpath", ".", "-d", ".", args.native_memory,
                        args.static_data, args.module_blobs, oracle],
                       cwd=work, timeout=60, check=True)
        subprocess.run([args.java, "-Xverify:all", "-classpath", ".", "JvmBlobsOracle"],
                       cwd=work, timeout=60, check=True)
