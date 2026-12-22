#!/usr/bin/env python3
"""Differential test: C23 -> Wasm64 module vs the native reference.

The same freestanding C file is compiled by aircc for wasm64-wasi and by the
host compiler for the native reference. The emitted module must be a real
Wasm module (magic, validates) and produce identical output under Node.
"""
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def run(cmd, **kw):
    return sp.run(cmd, capture_output=True, text=True, timeout=180, **kw)


def main():
    aircc = Path(sys.argv[1]).resolve()
    cc = sys.argv[2]
    node = shutil.which("node")
    if not node:
        print("SKIP: node is not installed")
        return 77
    with tempfile.TemporaryDirectory(prefix="air-wasm-") as tmp:
        work = Path(tmp)
        native = work / "native"
        p = run([cc, "-O1", str(HERE / "ref_main.c"), str(HERE / "emit.c"),
                 "-o", str(native)])
        if p.returncode:
            raise SystemExit("native reference build failed:\n" + p.stderr)
        ref = run([str(native)])
        if ref.returncode:
            raise SystemExit("native reference run failed")
        (work / "expected.txt").write_text(ref.stdout)

        # The full feature fixture must match the native reference on both
        # targets (wasm32 is ILP32; the runner picks 32-bit memory elements).
        for target in ("wasm32", "wasm64"):
            module = work / f"emit-{target}.wasm"
            p = run([str(aircc), f"--target={target}-wasi", "-ffreestanding", "-S",
                     str(HERE / "emit.c"), "-o", str(module)])
            if p.returncode:
                raise SystemExit("aircc wasm emission failed:\n" + p.stderr)
            if module.read_bytes()[:4] != b"\0asm":
                raise SystemExit(f"not a Wasm module ({target})")
            p = run([node, str(HERE / "run_wasm.mjs"), str(module),
                     str(work / "expected.txt"), target])
            if p.returncode == 77:
                print("SKIP: this Node does not support memory64")
                return 77
            if p.returncode:
                raise SystemExit(p.stderr or p.stdout)

        # WASI command module: _start calls main and proc_exit carries the
        # result; the runner executes it under node:wasi.
        wasi_src = work / "wasi.c"
        wasi_src.write_text("int main(void){return 42;}\n")
        for target in ("wasm32", "wasm64"):
            wasi_mod = work / f"wasi-{target}.wasm"
            p = run([str(aircc), f"--target={target}-wasi", "-ffreestanding", "-S",
                     str(wasi_src), "-o", str(wasi_mod)])
            if p.returncode:
                raise SystemExit("WASI module emission failed:\n" + p.stderr)
            p = run([node, str(HERE / "run_wasi.mjs"), str(wasi_mod), "42"])
            if p.returncode:
                raise SystemExit(p.stderr or p.stdout)

        # Negative contracts: unsupported constructs must be diagnosed, not
        # silently emitted as x86-64 or a broken module.
        bad = work / "aggregate.c"
        bad.write_text("struct S { int a; int b; };\n"
                       "int f(struct S s){return s.a + s.b;}\n")
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding", "-S",
                 str(bad), "-o", str(work / "aggregate.wasm")])
        if p.returncode == 0 or "by-value aggregate ABI is not supported" not in p.stderr:
            raise SystemExit(f"aggregate ABI was not diagnosed: rc={p.returncode} {p.stderr}")
        bad.write_text("_Thread_local long t;\nlong f(void){return t;}\n")
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding", "-S",
                 str(bad), "-o", str(work / "tls.wasm")])
        if p.returncode == 0 or "does not support thread-local data" not in p.stderr:
            raise SystemExit(f"thread-local data was not diagnosed: rc={p.returncode} {p.stderr}")
        bad.write_text("long ext(long);\nlong f(long x){return ext(x);}\n")
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding", "-S",
                 str(bad), "-o", str(work / "ext.wasm")])
        if p.returncode == 0 or "call to undefined function 'ext'" not in p.stderr:
            raise SystemExit(f"undefined call was not diagnosed: rc={p.returncode} {p.stderr}")
    print("WASM_EMIT_PASS: validated module matches the native reference")
    return 0


if __name__ == "__main__":
    sys.exit(main())
