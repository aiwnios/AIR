#!/usr/bin/env python3
"""Verify a managed variadic import only receives a copied long array."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("emitter", type=lambda p: Path(p).resolve())
parser.add_argument("--javac",default="javac"); parser.add_argument("--java",default="java")
args = parser.parse_args()
here = Path(__file__).resolve().parent
with tempfile.TemporaryDirectory() as work:
    def run(*cmd):
        subprocess.run(cmd, check=True, cwd=work, timeout=60)
    run(args.emitter)
    run(args.javac, "-d", ".", "-cp", ".", here/"PackedArgsOracle.java",
        here.parent/"runtime/java/air/runtime/NativeMemory.java")
    run(args.java, "-Xverify:all", "-cp", ".", "PackedArgsOracle")
