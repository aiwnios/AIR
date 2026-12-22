#!/usr/bin/env python3
"""C23 -> CIR -> AIR -> AIRBC, with the same C fixture executed natively."""
import os
from pathlib import Path
import random
import struct
import subprocess as sp
import sys
import tempfile

aircc, airc, frontend = map(lambda s: str(Path(s).resolve()), sys.argv[1:4])

SOURCE = """\
unsigned long long euclid_score(unsigned long long a, unsigned long long b) {
    unsigned long long steps = 0;
    while (b != 0) {
        unsigned long long r = a % b;
        a = b;
        b = r;
        ++steps;
    }
    return a ^ (steps << 17);
}
"""

DRIVER = """\
#include <stdio.h>
extern unsigned long long euclid_score(unsigned long long, unsigned long long);
int main(void) {
    unsigned long long a, b;
    while (scanf("%llu %llu", &a, &b) == 2)
        printf("%llu\\n", euclid_score(a, b));
    return 0;
}
"""


def run(*cmd, expect=None, **kw):
    p = sp.run(cmd, check=False, capture_output=True, text=True, timeout=30, **kw)
    if expect is None:
        assert p.returncode == 0, (cmd, p.stdout, p.stderr)
    else:
        assert p.returncode != 0 and expect in p.stderr, (cmd, p.stdout, p.stderr)
    return p


def check_header(path):
    data = path.read_bytes()
    assert data[:8] == b"AIRBC\r\n\x1a"
    major, minor, profile, feat, argc, nvars, blocks, nv = struct.unpack_from("<HHHHIIII", data, 8)
    assert (major, minor, profile, feat, argc) == (1, 0, 1, 1, 2)
    assert blocks >= 4 and nvars > 0 and nv > 0, (blocks, nvars, nv)
    assert len(data) == 32 + nvars + 13 * blocks + 27 * nv
    return data


def check_bundle(work, env):
    word = (1 << 64) - 1
    program = work / "bundle.c"
    program.write_text('''unsigned long long late_scale(unsigned long long, unsigned long long);
unsigned long long late_epoch(unsigned long long);

unsigned long long tally(unsigned long long base, unsigned long long rounds) {
    unsigned long long total = 0;
    while (rounds != 0) {
        total += late_scale(base, rounds);
        base += 1;
        --rounds;
    }
    return late_epoch(total) ^ base;
}
unsigned long long late_scale(unsigned long long a, unsigned long long b) {
    return late_epoch(a + b) * 3;
}
unsigned long long late_epoch(unsigned long long a) {
    return (a ^ 37) + 1;
}
''')
    runner = work / "bundle-native.c"
    runner.write_text(DRIVER.replace("euclid_score", "tally"))
    native = work / "bundle-native"
    run(aircc, "-O2", str(program), str(runner), "-o", str(native))
    compile_bc = (aircc, "--target=airbc", "-ffreestanding", "-c", str(program))
    variants = []
    for opt in ("-O0", "-O2"):
        path = work / f"bundle{opt}.airbc"
        run(*compile_bc, opt, "--airbc-entry=tally", "-o", str(path), env=env)
        run(airc, "check-bc", str(path))
        data = path.read_bytes()
        assert data[:8] == b"AIRBC\r\n\x1a"
        assert struct.unpack_from("<6H", data, 8) == (1, 2, 3, 0, 3, 0)
        variants.append(path)
    cases = [(a, b) for a in (0, 3, 37, 1 << 63, word - 1, word)
             for b in (0, 1, 2, 7, 31)]
    native_values = run(str(native), input="".join(f"{a} {b}\n" for a, b in cases))
    outputs = list(map(int, native_values.stdout.splitlines()))
    assert len(outputs) == len(cases)

    def epoch(a):
        return ((a ^ 37) + 1) & word

    for (a0, rounds), expected in zip(cases, outputs):
        a, total = a0, 0
        for b in range(rounds, 0, -1):
            total = (total + 3 * epoch((a + b) & word)) & word
            a = (a + 1) & word
        assert expected == epoch(total) ^ a
        for path in variants:
            got = run(airc, "run-bc", str(path), str(a0), str(rounds))
            assert int(got.stdout.strip()) == expected, (a0, rounds, got.stdout, expected)

    bundle = variants[1]
    repeat = work / "bundle-repeat.airbc"
    run(*compile_bc, "-O2", "--airbc-entry=tally", "-o", str(repeat), env=env)
    assert repeat.read_bytes() == bundle.read_bytes()
    # Remaining entries are sorted by symbol: late_epoch (1), late_scale (2).
    assert int(run(airc, "run-bc", "--entry", "1", str(bundle), "37").stdout) == 1
    assert int(run(airc, "vm-run", "--interpret", "--entry", "2",
                   str(bundle), "20", "17").stdout) == 3
    assert int(run(airc, "vm-run", "--interpret", str(bundle), "0", "7").stdout) == outputs[3]
    run(airc, "run-bc", "--max-depth", "2", str(bundle), "0", "7", expect="call-depth")
    run(airc, "run-bc", "--fuel", "2", str(bundle), "0", "7", expect="fuel-exhausted")
    run(airc, "run-bc", "--allow-host-jit", str(bundle), "0", "7",
        expect="not supported for AIRBC 1.2 bundles")

    other = work / "epoch-entry.airbc"
    run(*compile_bc, "-O2", "--airbc-entry=late_epoch", "-o", str(other), env=env)
    assert int(run(airc, "run-bc", str(other), "37").stdout) == 1
    # The table and every caller still agree after remapping the entry.
    assert int(run(airc, "run-bc", "--entry", "2", str(other), "0", "7").stdout) == outputs[3]

    rejected = work / "missing-entry.airbc"
    run(*compile_bc, "-o", str(rejected), expect="--airbc-entry=NAME", env=env)
    run(*compile_bc, "--airbc-entry=does_not_exist", "-o", str(rejected),
        expect="entry function not emitted", env=env)
    assert not rejected.exists()

    recur = work / "self.c"
    recur.write_text("unsigned long long sum(unsigned long long n) "
                     "{ if (!n) return 0; return n + sum(n-1); }\n")
    recbc = work / "self.airbc"
    run(aircc, "--target=airbc", "-ffreestanding", "-c", str(recur),
        "-o", str(recbc), env=env)
    assert struct.unpack_from("<6H", recbc.read_bytes(), 8) == (1, 2, 3, 0, 1, 0)
    assert int(run(airc, "run-bc", str(recbc), "7").stdout) == 28
    run(airc, "run-bc", "--max-depth", "7", str(recbc), "7", expect="call-depth")
    print(f"C23 AIRBC direct calls matched native and independent oracles in {len(cases)*2} cases")


def main():
    with tempfile.TemporaryDirectory(prefix="c23-airbc-") as tmp:
        work = Path(tmp)
        src = work / "score.c"
        src.write_text(SOURCE)
        driver = work / "run.c"
        driver.write_text(DRIVER)
        native = work / "score-native"
        run(aircc, "-O2", str(src), str(driver), "-o", str(native))

        # In this path no external assembler or linker may execute.
        env = dict(os.environ, PATH=str(work))
        rejected = work / "not-bytecode"
        target = "--target=airbc"
        run(aircc, target, "-ffreestanding", "-S", str(src), "-o", str(rejected),
            expect="AIRBC code generation requires -c")
        run(aircc, target, "-ffreestanding", str(src), "-o", str(rejected),
            expect="AIRBC code generation requires -c")
        assert not rejected.exists()
        run(frontend, target, "-ffreestanding", str(src), "-o", str(rejected),
            expect="requires --emit-air-bc")
        assert not rejected.exists()
        macros = run(aircc, target, "-ffreestanding", "-dM", "-E", str(src))
        assert "#define __AIRBC__ 1" in macros.stdout, macros.stdout

        run(aircc, target, "-ffreestanding", "-O0", "-c", src.name, env=env, cwd=work)
        paths = [work / "score.airbc", work / "score-o2.airbc"]
        run(aircc, "--target=airbc-none", "-ffreestanding", "-O2", "-c",
            str(src), "-o", str(paths[1]), env=env)
        for path in paths:
            check_header(path)
            run(airc, "check-bc", str(path))

        word = (1 << 64) - 1
        cases = [(a, b) for a in (0, 1, 2, 3, 37, 1 << 63, word)
                 for b in (0, 1, 2, 7, 37, 1 << 63, word)]
        rng = random.Random(42017)
        cases += [(rng.getrandbits(64), rng.getrandbits(64)) for _ in range(32)]
        native_values = run(str(native), input="".join(f"{a} {b}\n" for a, b in cases))
        expected_outputs = list(map(int, native_values.stdout.splitlines()))
        assert len(expected_outputs) == len(cases)
        for (a0, b0), expected in zip(cases, expected_outputs):
            a, b, steps = a0, b0, 0
            while b:
                a, b = b, a % b
                steps += 1
            assert expected == a ^ (steps << 17), (a0, b0, expected)
            for path in paths:
                got = run(airc, "run-bc", str(path), str(a0), str(b0))
                assert int(got.stdout.strip()) == expected, (a0, b0, got.stdout, expected)
        run(airc, "run-bc", "--fuel", "2", str(paths[1]), "37", "7", expect="fuel-exhausted")

        signed = work / "signed.c"
        signed.write_text("long long signed_min_half(long long a, long long b) "
                          "{ return a<b ? a>>1 : b>>1; }\n")
        signed_bc = work / "signed.airbc"
        run(aircc, target, "-ffreestanding", "-O2", "-c", str(signed),
            "-o", str(signed_bc), env=env)
        run(airc, "check-bc", str(signed_bc))
        for a, b in ((-3, 10), (10, -3), (3, 10), (-(1 << 63), (1 << 63)-1)):
            got = run(airc, "run-bc", str(signed_bc), str(a), str(b))
            assert int(got.stdout.strip()) == ((min(a, b) >> 1) & word), (a, b, got.stdout)

        # A diagnostic must not create or replace user-visible output.
        bad = work / "unsupported.c"
        for code, error in [
            ("int g(void) { return 1; }", "64-bit integer return"),
            ("long g(long *p) { return *p; }", "64-bit integer parameters"),
            ("long external(long); long g(long a) { return external(a); }", "unresolved internal function"),
            ("long j; long g(long a) { return a + j; }", "no global data"),
            ("long f(long a) {return a;} long g(long b) {return b;}",
             "--airbc-entry=NAME"),
            ("unsigned long long g(unsigned long long p) { "
             "return ((unsigned long long (*)(unsigned long long))p)(5); }",
             "plain scalar integer operations"),
            ("long g(long a) { volatile long x=a; return x; }", "plain scalar integer"),
            ("long g(long a) { long x=a; return (long)&x; }", "cannot promote all local storage"),
        ]:
            bad.write_text(code + "\n")
            run(aircc, target, "-ffreestanding", "-O2", "-c", str(bad), "-o", str(rejected),
                expect=error, env=env)
            assert not rejected.exists()
        print(f"C23 AIRBC matches native and independent Euclid oracle in {len(cases)*2} cases")
        check_bundle(work, env)


if __name__ == "__main__":
    main()
