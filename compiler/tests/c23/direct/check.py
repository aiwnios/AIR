#!/usr/bin/env python3
"""Check direct AIR x86-64 ABI against an independent C compiler."""
import argparse
import pathlib
import subprocess
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
CASES = ("vararg", "memory_abi", "register_abi", "vararg_aggregate")


def cmd(*args, cwd):
    subprocess.run(args, cwd=cwd, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to native aircc")
    parser.add_argument("--reference", required=True, help="GCC/Clang supporting C23 and _BitInt")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-direct-abi-") as directory:
        for case in CASES:
            for opt in ("-O0", "-O2"):
                for name, tool in (("air", args.cc), ("ref", args.reference)):
                    for part in ("callee", "host"):
                        cmd(tool, "-std=c23", opt, "-c", HERE / f"{case}_{part}.c",
                            "-o", f"{name}-{part}.o", cwd=directory)
                for caller, callee in (("ref", "ref"), ("air", "ref"),
                                       ("ref", "air"), ("air", "air")):
                    # Only the linker/CRT are supplied by the reference
                    # here; all C files were compiled as separate objects.
                    cmd(args.reference, f"{caller}-host.o", f"{callee}-callee.o",
                        "-o", "case", cwd=directory)
                    cmd("./case", cwd=directory)
                    print(f"{case} {opt} {caller}-caller/{callee}-callee PASS")


if __name__ == "__main__":
    main()
