#!/usr/bin/env python3
"""Check wide-scalar SysV call boundaries in separate translation units."""
import argparse
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent


def run(cmd, root):
    subprocess.run(cmd, check=True, cwd=root)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to native aircc")
    parser.add_argument("--reference", required=True, help="path to GCC or Clang with _BitInt")
    parser.add_argument("--reference-only", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-wide-abi-") as directory:
        root = pathlib.Path(directory)
        for opt in ("-O0", "-O2"):
            arms = {"ref": args.reference}
            if not args.reference_only:
                arms["air"] = args.cc
            for tag, tool in arms.items():
                for part in ("caller", "callee"):
                    run([tool, "-std=c23", opt, "-c", ROOT / f"{part}.c",
                         "-o", f"{tag}-{part}.o"], root)
            for caller in arms:
                for callee in arms:
                    # No fallback: this invocation only supplies CRTs and links ELF.
                    run([args.reference, f"{caller}-caller.o", f"{callee}-callee.o",
                         "-o", "case"], root)
                    run([root / "case"], root)
                    print(f"{opt} {caller}-caller/{callee}-callee PASS")


if __name__ == "__main__":
    main()
