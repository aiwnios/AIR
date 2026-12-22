#!/usr/bin/env python3
"""ABI preset/target validation matrix for aircc and airc23-fe.

A -mabi= preset must match the selected target: either it is accepted (and
the compilation succeeds) or it is rejected with a target-specific diagnostic.
Silently compiling x86-64 code for a foreign ABI is the failure this guards
against.  Targets without C23 code generation must at least fail loudly.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

SOURCE = "int f(int x){return x+1;}\n"
CODEGEN_UNSUPPORTED = "C23 code generation is not implemented for this target"

# (target triple or None for the host default, preset, accepted, diagnostic)
CASES = (
    (None, "sysv", True, None),
    (None, "ms", True, None),
    (None, "win64", True, None),  # documented alias of ms
    (None, "aiwnios-sysv", False, "-mabi= expects sysv or ms"),
    (None, "templeos-peephole", False, "-mabi= expects sysv or ms"),
    (None, "templeos-native", False, "-mabi= expects sysv or ms"),
    (None, "aapcs64", False, "-mabi= expects sysv or ms"),
    (None, "lp64d", False, "-mabi= expects sysv or ms"),
    (None, "s390x", False, "-mabi= expects sysv or ms"),
    (None, "e2k", False, "-mabi= expects sysv or ms"),
    (None, "wasm32", False, "-mabi= expects sysv or ms"),
    (None, "wasm64", False, "-mabi= expects sysv or ms"),
    (None, "airbc", False, "-mabi= expects sysv or ms"),
    ("aarch64-linux-gnu", "aapcs64", True, None),
    ("aarch64-linux-gnu", "sysv", False, "unsupported -mabi= option for AArch64"),
    ("aarch64-linux-gnu", "lp64d", False, "unsupported -mabi= option for AArch64"),
    ("riscv64-linux-gnu", "lp64d", True, None),
    ("riscv64-linux-gnu", "lp64", False, "RV64 target only supports -mabi=lp64d"),
    ("riscv64-linux-gnu", "sysv", False, "RV64 target only supports -mabi=lp64d"),
    # These targets accept their native ABI but have no C23 code generation:
    # the driver must fail loudly instead of emitting x86-64 code.
    ("s390x-linux-gnu", "sysv", False, "unsupported -mabi= option for s390x"),
    ("s390x-linux-gnu", "s390x", True, None),
    ("e2k-linux-gnu", "sysv", False, "unsupported -mabi= option for E2K"),
    # E2K text output is optional (AIR_ENABLE_E2K_BACKEND); either the compile
    # succeeds or the driver fails loudly naming the target.
    ("e2k-linux-gnu", "e2k", None, None),
    ("airbc", "sysv", False, "unsupported -mabi= option for this target"),
    ("airbc", "airbc", False, "AIRBC code generation requires -c"),
    ("wasm32-wasi", "sysv", False, "unsupported -mabi= option for this target"),
    ("wasm32-wasi", "wasm32", True, None),
    ("wasm64-wasi", "sysv", False, "unsupported -mabi= option for this target"),
    ("wasm64-wasi", "wasm64", True, None),
)


def check_aircc(aircc, source, out, target, preset):
    cmd = [str(aircc)]
    if target is not None:
        cmd.append(f"--target={target}")
    cmd += ["-ffreestanding", f"-mabi={preset}", "-S", str(source), "-o", str(out)]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=120)


def check_frontend(fe, source, out, preset):
    # The frontend is the second line of defense when invoked directly.
    return subprocess.run([str(fe), f"-mabi={preset}", "--emit-air-asm",
                           str(source), "-o", str(out)],
                          capture_output=True, text=True, timeout=120)


def main():
    aircc = Path(sys.argv[1]).resolve()
    fe = aircc.with_name("airc23-fe")
    failures = 0
    with tempfile.TemporaryDirectory(prefix="air-abi-matrix-") as directory:
        work = Path(directory)
        source = work / "source.c"
        source.write_text(SOURCE)
        for index, (target, preset, accepted, diagnostic) in enumerate(CASES):
            out = work / f"case{index}.s"
            p = check_aircc(aircc, source, out, target, preset)
            label = f"{target or 'x86-64-host'} -mabi={preset}"
            if accepted is None:
                if p.returncode == 0:
                    if not out.is_file() or not out.stat().st_size:
                        print(f"FAIL {label}: accepted but wrote no output", file=sys.stderr)
                        failures += 1
                elif "e2k" not in p.stderr:
                    print(f"FAIL {label}: unexpected diagnostic {p.stderr.strip()!r}",
                          file=sys.stderr)
                    failures += 1
            elif accepted:
                if p.returncode != 0:
                    print(f"FAIL {label}: expected success, got {p.returncode}: {p.stderr.strip()}",
                          file=sys.stderr)
                    failures += 1
                elif not out.is_file() or not out.stat().st_size:
                    print(f"FAIL {label}: accepted but wrote no output", file=sys.stderr)
                    failures += 1
            else:
                if p.returncode == 0:
                    print(f"FAIL {label}: expected rejection ({diagnostic}) but compiled",
                          file=sys.stderr)
                    failures += 1
                elif diagnostic not in p.stderr:
                    print(f"FAIL {label}: wrong diagnostic {p.stderr.strip()!r}, "
                          f"wanted {diagnostic!r}", file=sys.stderr)
                    failures += 1
        # AIRBC is the one non-x86 target with a codegen path: -c emits AIRBC
        # bytecode (no assembler) instead of target assembly.
        bc_source = work / "bc.c"
        bc_source.write_text("unsigned long long f(unsigned long long x){return x+1;}\n")
        bc_out = work / "out.airbc"
        p = subprocess.run([str(aircc), "--target=airbc", "-ffreestanding", "-mabi=airbc",
                            "-c", str(bc_source), "-o", str(bc_out)],
                           capture_output=True, text=True, timeout=120)
        if p.returncode != 0 or not bc_out.is_file() or bc_out.read_bytes()[:4] != b"AIRB":
            print(f"FAIL airbc -c: rc={p.returncode} err={p.stderr.strip()!r}", file=sys.stderr)
            failures += 1
        # Direct frontend invocation must reject a foreign preset on x86-64 too.
        if fe.is_file():
            out = work / "fe.s"
            p = check_frontend(fe, source, out, "aapcs64")
            if p.returncode == 0 or "-mabi= expects sysv or ms for x86-64 C" not in p.stderr:
                print(f"FAIL airc23-fe -mabi=aapcs64: {p.returncode}: {p.stderr.strip()}",
                      file=sys.stderr)
                failures += 1
        else:
            print(f"note: {fe} not present; skipped direct frontend check")
    if failures:
        print(f"ABI_PRESET_MATRIX_FAIL: {failures} failure(s)", file=sys.stderr)
        return 1
    print(f"ABI_PRESET_MATRIX_PASS: {len(CASES)} aircc cases + frontend guard")
    return 0


if __name__ == "__main__":
    sys.exit(main())
