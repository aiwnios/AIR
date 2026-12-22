#!/usr/bin/env python3
"""CLI coverage for the AIRBC Profile 4 VM through `airc vm-run`.

Runs AIR text programs that use operations the profile 1-3 wire formats
cannot carry (memory, atomic RMW, structured try/longjmp) and a profile-3
bundle built from libair by test_bc_vm --emit-bundle.

Host FFI and the JIT tiering hook need callbacks that the CLI does not
expose; compiler/tests/test_bc_vm.c covers those through the public
AirBcVm API.
"""
import math
import subprocess
import sys
import tempfile
from pathlib import Path

EXAMPLES = Path(__file__).resolve().parents[1] / "examples"

MEMORY = """air 3.1
fn m u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = imm u64 0 0 0 0 42
2 = store u64 0 1 0 8 0
3 = load u64 0 0 0 8 0
ret 3
"""

RMW = """air 3.1
fn rmw u64 u64
block 0
0 = arg u64 0 0 0 0 0
1 = imm u64 0 0 0 0 5
2 = atomic_rmw u64 0 1 0 8 0
3 = load u64 0 0 0 8 0
4 = add u64 2 3 0 0 0
ret 4
"""

TRY = """air 3.1
fn try u64 u64
slot u64
block 0
0 = arg u64 0 0 0 0 0
1 = wasm_try u64 0 0 0 0 0
2 = imm u64 0 0 0 0 0
3 = icmp u64 1 2 0 1 0
4 = vset u64 1 0 0 0 0
jnz 3 2
block 1
5 = arg u64 0 0 0 0 0
6 = wasm_longjmp u64 5 0 0 0 0
7 = imm u64 0 0 0 0 99
ret 7
block 2
8 = nop u64 0 0 0 0 0
9 = vget u64 0 0 0 0 0
ret 9
"""

VA = """air 3.1
fn va_probe u64 u64
frame 32 0 0
flags 1 0 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = frame_addr i64 0 0 0 0 -32
2 = sysv_va_start u64 1 0 0 0 0
3 = load u32 1 0 0 4 0
4 = imm u64 0 0 0 0 16
5 = add u64 1 4 0 0 0
6 = load u64 5 0 0 8 0
7 = add u64 6 3 0 0 0
8 = load u64 7 0 0 8 0
ret 8
"""

RAW_HOST = """air 3.1
fn raw u64
raw 90 0 0
block 0
0 = raw_asm u64 0 0 0 0 0
trap
"""


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, timeout=120)


def main():
    airc, bc_vm = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    failures = 0

    def expect(args, want, label, mode=None):
        nonlocal failures
        cmd = [airc, "vm-run"] + (["--" + mode] if mode else []) + args
        p = run(cmd)
        if p.returncode != 0 or p.stdout.strip() != str(want):
            print(f"FAIL {label}: rc={p.returncode} out={p.stdout.strip()!r} "
                  f"err={p.stderr.strip()!r}", file=sys.stderr)
            failures += 1

    with tempfile.TemporaryDirectory(prefix="air-vm-run-") as directory:
        work = Path(directory)
        fixtures = {"memory.air": (MEMORY, 42, 64), "rmw.air": (RMW, 5, 64),
                    "try.air": (TRY, 1, 64)}
        for name, (source, want, arg) in fixtures.items():
            path = work / name
            path.write_text(source)
            expect([str(path), str(arg)], want, name)
            expect([str(path), str(arg)], want, name + " --interpret", "interpret")
        # A profile-3 bundle built from libair by the C test.
        bundle = work / "cli.airbc"
        p = run([bc_vm, "--emit-bundle", bundle])
        if p.returncode != 0 or not bundle.is_file():
            print(f"FAIL bundle fixture: {p.stderr.strip()}", file=sys.stderr)
            failures += 1
        else:
            expect([str(bundle), "6", "7"], 43, "libair bundle")
        # Host-free variadic traversal: the first GP vararg is at
        # reg_save_area + gp_offset.
        va = work / "va.air"
        va.write_text(VA)
        expect([str(va), "5", "42"], 42, "va_start first vararg")
        expect([str(va), "1", "7"], 7, "va_start first vararg (2)")

        # Real repository AIR programs (headerless AIR 3 text) under the VM.
        gcd = EXAMPLES / "gcd_u64.air"
        for a, b in ((48, 36), (270, 192), (17, 5), (0, 9)):
            expect([str(gcd), str(a), str(b)], math.gcd(a, b), f"gcd {a},{b}")
        switch = EXAMPLES / "switch.air"
        for value, want in ((2, 8), (9, 7), (7, 3), (-1, 3)):
            expect([str(switch), str(value)], want, f"switch {value}")

        # The same real program through the profile-1 wire format and the
        # reference scalar interpreter must agree with the VM.
        gcd_bc = work / "gcd.airbc"
        p = run([airc, "emit-bc", str(gcd), str(gcd_bc)])
        if p.returncode != 0:
            print(f"FAIL emit-bc gcd: {p.stderr.strip()}", file=sys.stderr)
            failures += 1
        else:
            for a, b in ((48, 36), (270, 192)):
                p = run([airc, "run-bc", str(gcd_bc), str(a), str(b)])
                if p.returncode != 0 or p.stdout.strip() != str(math.gcd(a, b)):
                    print(f"FAIL run-bc gcd {a},{b}: {p.stdout.strip()!r} {p.stderr.strip()!r}",
                          file=sys.stderr)
                    failures += 1
        # A malformed text program must be diagnosed, not crash.
        bad = work / "bad.air"
        bad.write_text("air 3.1\nfn m u64\nblock 0\n0 = nope u64 0 0 0 0 0\n")
        p = run([airc, "vm-run", bad])
        if p.returncode == 0:
            print("FAIL malformed AIR text accepted", file=sys.stderr)
            failures += 1
        # Authored host bytes stay unsupported, with a clear diagnostic.
        raw = work / "raw.air"
        raw.write_text(RAW_HOST)
        p = run([airc, "vm-run", raw])
        if p.returncode == 0 or "unsupported" not in p.stderr or \
                "host machine code" not in p.stderr:
            print(f"FAIL raw host bytes: rc={p.returncode} err={p.stderr.strip()!r}",
                  file=sys.stderr)
            failures += 1
    if failures:
        print(f"AIRC_VM_RUN_FAIL: {failures} failure(s)", file=sys.stderr)
        return 1
    print("AIRC_VM_RUN_PASS: memory, atomic RMW, try/longjmp, libair bundle, "
          "real AIR examples")
    return 0


if __name__ == "__main__":
    sys.exit(main())
