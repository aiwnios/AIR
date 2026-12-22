#!/usr/bin/env python3
"""Target honesty for aircc: never emit x86-64 code for another target.

x86-64, AArch64, RV64 and s390x have a wired AIR code-generation path
(s390x is a freestanding subset with its own QEMU test). AIRBC is exercised
separately. Every other triple accepted by the driver must fail loudly at the
code-generation stages (or keep working for the preprocess-only stages),
never fall back to the host x86-64 emitter.
"""
import subprocess as sp
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

SOURCE = """\
long add3(long a, long b, long c) { return a + b + c; }
int main(void) { return (int)add3(1, 2, 3); }
"""

# Targets the driver knows but C23 code generation does not support.
REJECTED = ()
# Target-specific predefined macro checked on the preprocess-only path.
TARGET_MACRO = {
    "s390x-linux-gnu": "__s390x__",
    "e2k-linux-gnu": "__e2k__",
    "wasm32-wasi": "__wasm32__",
}
# Targets with a wired AIR code generator.
SUPPORTED = ("aarch64-linux-gnu", "riscv64-linux-gnu", "s390x-linux-gnu")


def run(cmd):
    return sp.run(cmd, capture_output=True, text=True, timeout=120)


def main():
    aircc = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="air-targets-") as tmp:
        work = Path(tmp)
        src = work / "targets.c"
        src.write_text(SOURCE)
        outputs = {}
        for triple in ("x86_64-linux-gnu",) + SUPPORTED:
            out = work / f"out-{triple}.s"
            p = run([str(aircc), f"--target={triple}", "-ffreestanding", "-S",
                     str(src), "-o", str(out)])
            if p.returncode or not out.is_file():
                raise AssertionError((triple, p.returncode, p.stderr))
            outputs[triple] = out.read_bytes()
        x86 = outputs["x86_64-linux-gnu"]
        if not x86:
            raise AssertionError("empty x86-64 assembly")
        for triple in SUPPORTED:
            if outputs[triple] == x86:
                raise AssertionError(
                    f"{triple} -S output is byte-identical to x86-64; the target was ignored")

        # E2K text output exists only when the optional E2K backend is
        # compiled in; either it produces distinct assembly or the driver
        # fails loudly naming the target.
        probe_out = work / "probe-e2k.s"
        probe = run([str(aircc), "--target=e2k-linux-gnu", "-ffreestanding",
                     "-S", str(src), "-o", str(probe_out)])
        if probe.returncode == 0:
            data = probe_out.read_bytes()
            if not data or data == x86:
                raise AssertionError("e2k -S output is empty or identical to x86-64")
            if b"\t.byte" not in data:
                raise AssertionError("e2k -S output has no machine-code bytes")
        elif "e2k" not in probe.stderr:
            raise AssertionError(("e2k -S", probe.returncode, probe.stderr))
        macros = run([str(aircc), "--target=e2k-linux-gnu", "-ffreestanding",
                      "-dM", "-E", str(src)])
        if macros.returncode or "__e2k__" not in macros.stdout:
            raise AssertionError(("e2k -E", macros.returncode, macros.stderr))

        # s390x keeps target-specific preprocessing even though it is only
        # exercised through -S here (its -c path needs a cross assembler).
        pp = run([str(aircc), "--target=s390x-linux-gnu", "-ffreestanding",
                  "-dM", "-E", str(src)])
        if pp.returncode or "__s390x__" not in pp.stdout:
            raise AssertionError(("s390x -E", pp.returncode, pp.stderr))

                # Wasm has its own binary output path: a real module, not assembly.
        for triple in ("wasm64-wasi", "wasm32-wasi"):
            for stage, suffix in (("-S", ".wasm"), ("-c", ".o.wasm")):
                out = work / f"{triple}{suffix}"
                p = run([str(aircc), f"--target={triple}", "-ffreestanding",
                         stage, str(src), "-o", str(out)])
                if p.returncode or not out.is_file():
                    raise AssertionError((triple, stage, p.returncode, p.stderr))
                data = out.read_bytes()
                if data[:4] != b"\0asm":
                    raise AssertionError((triple, stage, "not a Wasm module", data[:8]))

        # The type model must agree with each target's predefines (ILP32 for
        # wasm32, LP64 elsewhere).
        for triple in ("x86_64-linux-gnu", "aarch64-linux-gnu", "riscv64-linux-gnu",
                       "s390x-linux-gnu", "e2k-linux-gnu", "airbc",
                       "wasm32-wasi", "wasm64-wasi"):
            p = run([str(aircc), f"--target={triple}", "-ffreestanding",
                     "-fsyntax-only", str(HERE / "data_model.c")])
            if p.returncode:
                raise AssertionError((triple, "data model", p.stderr))

        for triple in REJECTED:
            for stage, extra in (("-S", []), ("-c", [])):
                out = work / f"rejected-{triple}{stage.replace('-', '')}.o"
                p = run([str(aircc), f"--target={triple}", "-ffreestanding",
                         stage, *extra, str(src), "-o", str(out)])
                if p.returncode == 0:
                    raise AssertionError(f"{triple} {stage} unexpectedly succeeded")
                if "not implemented" not in p.stderr or triple.split("-")[0] not in p.stderr:
                    raise AssertionError((triple, stage, p.stderr))
                if out.exists():
                    raise AssertionError(f"{triple} {stage} left an output file")
            # Preprocessing stays available and stays target-specific.
            pp = run([str(aircc), f"--target={triple}", "-ffreestanding", "-E",
                      str(src)])
            if pp.returncode or "add3" not in pp.stdout:
                raise AssertionError((triple, "-E", pp.returncode, pp.stderr))
            macros = run([str(aircc), f"--target={triple}", "-ffreestanding",
                          "-dM", "-E", str(src)])
            if macros.returncode or TARGET_MACRO[triple] not in macros.stdout:
                raise AssertionError((triple, "missing", TARGET_MACRO[triple],
                                      macros.returncode, macros.stderr))

        # Hand-written assembly is not C23 code generation: it must still be
        # routed to the target assembler (dry-run, so no cross tool is needed).
        asm = work / "hand.s"
        asm.write_text("\t.text\n")
        p = run([str(aircc), "--target=s390x-linux-gnu", "-###", "-c",
                 str(asm), "-o", str(work / "hand.o")])
        if p.returncode or "s390x-linux-gnu-as" not in p.stderr:
            raise AssertionError(("assembly passthrough", p.returncode, p.stderr))
    print(f"TARGET_GUARD_PASS: {len(SUPPORTED)} wired targets differ from x86-64, "
          f"{len(REJECTED)} unsupported targets rejected for -S/-c")
    return 0


if __name__ == "__main__":
    sys.exit(main())
