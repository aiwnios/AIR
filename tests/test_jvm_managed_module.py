#!/usr/bin/env python3
"""Verify managed-only indirect JVM module calls, including native rejection."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def run(cmd, cwd):
    proc = subprocess.run(list(map(str, cmd)), cwd=cwd, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, timeout=60)
    if proc.returncode:
        raise RuntimeError(f"{cmd} returned {proc.returncode}\n{proc.stdout}{proc.stderr}")
    return proc.stdout


def verify(opts, work):
    run([opts.emitter], work)
    for cls in ("ManagedModule", "ManagedUnsafe"):
        code = run([opts.javap, "-p", "-classpath", ".", "-c", cls], work)
        if "NativeCalls.invokeManaged:" not in code or "NativeCalls.invoke:" in code:
            raise RuntimeError("Managed call site must have no native dispatch in " + cls)
    oracle = Path(__file__).resolve().with_name("JvmManagedModuleOracle.java")
    run([opts.javac, "--release", "22", "-classpath", ".", "-d", ".", opts.runtime, oracle], work)
    print(run([opts.java, "--illegal-native-access=deny", "-Xverify:all",
               "-classpath", ".", "JvmManagedModuleOracle"], work).strip())
    if sys.platform.startswith("linux") and shutil.which(opts.cc):
        source = work / "control.c"
        source.write_text("#include <stdint.h>\nint64_t air_managed_probe(int64_t x) { return x+38; }\n")
        library = work / "libcontrol.so"
        run([opts.cc, "-std=c11", "-O2", "-fPIC", "-shared", source, "-o", library], work)
        print(run([opts.java, "--enable-native-access=ALL-UNNAMED", "-Xverify:all",
                   "-classpath", ".", "JvmManagedModuleOracle", library], work).strip())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("emitter", "runtime"):
        parser.add_argument(name, type=lambda p: Path(p).resolve())
    for name in ("java", "javac", "javap", "cc"):
        parser.add_argument("--" + name, default=name)
    parser.add_argument("--skip-is-success", action="store_true")
    args = parser.parse_args()
    deny = subprocess.run([args.java, "--illegal-native-access=deny", "-version"],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
    if deny.returncode:
        print("Skipped: the managed-module oracle requires a JDK with native-access denial")
        sys.exit(0 if args.skip_is_success else 77)
    with tempfile.TemporaryDirectory(prefix="air-jvm-managed-module-") as work:
        verify(args, Path(work))
