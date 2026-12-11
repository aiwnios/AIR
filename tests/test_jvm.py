#!/usr/bin/env python3
"""Emit class files with airc, then call them from a verified Java program."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def run(cmd, cwd, ok=True):
    result = subprocess.run([str(s) for s in cmd], cwd=cwd, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True, timeout=60)
    if (ok and result.returncode != 0) or (not ok and result.returncode <= 0):
        raise RuntimeError(f"{cmd} returned {result.returncode}\n{result.stdout}{result.stderr}")
    return result


def fixtures():
    yield "Sum", """fn sum i64 i64 %n
    .reg .s64 %r;
    .reg .pred %again;
    mov.s64 %r, 0;
loop:
    setp.lt.s64 %again, 0, %n;
    @!%again bra end;
    add.s64 %r, %r, %n;
    sub.s64 %n, %n, 1;
    bra loop;
end:
    ret %r;
"""
    yield "Merge", """fn choose i64 i64 %a i64 %b
    .reg .pred %p;
    .reg .s64 %r;
    setp.lt.s64 %p, %a, %b;
    @%p bra less;
    sub.s64 %r, %a, %b;
    bra join;
less:
    add.s64 %r, %a, %b;
join:
    mul.s64 %r, %r, -3;
    ret %r;
"""
    yield "Switch", """fn choose i64 i64 %key
    switch.s64 %key, other, -4294967300..-4294967296: lo, -1..1: middle, 4294967296: hi;
lo:
    ret 11;
middle:
    ret 22;
hi:
    ret 33;
other:
    ret 44;
"""
    yield "Guard", """fn guard i64 i64 %value
    .reg .pred %p;
    setp.eq.s64 %p, %value, 42;
    @%p bra ok;
    trap;
ok:
    ret %value;
"""
    # Mixed 1-slot and 2-slot JVM parameters, including an unused one.
    yield "Mixed", """fn pick f32 i64 %a f32 %b f64 %unused i64 %d
    .reg .pred %p;
    setp.eq.s64 %p, %a, %d;
    @%p bra same;
    ret 0x80000000;
same:
    ret %b;
"""
    yield "DoubleCmp", """fn less bool f64 %a f64 %b
    .reg .pred %p;
    setp.lt.f64 %p, %a, %b;
    ret %p;
"""
    yield "UnsignedCmp", """fn less bool u64 %a u64 %b
    .reg .pred %p;
    setp.lt.u64 %p, %a, %b;
    ret %p;
"""
    # Also exercises a jump exceeding a signed short on the baseline
    # emitter. Check its behavior rather than requiring a particular opcode.
    yield "Wide", ("""fn calc i64 i64 %x i64 %enabled
    .reg .pred %skip;
    setp.eq.s64 %skip, %enabled, 0;
    @%skip bra done;
""" + "    add.s64 %x, %x, 7;\n" * 2100 + "done:\n    ret %x;\n")
    for typ, suffix in (("i8", "s8"), ("u8", "u8"), ("i16", "s16"),
                        ("u16", "u16"), ("i32", "s32"), ("u32", "u32"),
                        ("i64", "s64"), ("u64", "u64"), ("f32", "f32"),
                        ("f64", "f64")):
        yield typ.upper() + "Add", (f"fn calc {typ} {typ} %a {typ} %b\n"
                                    f"    add.{suffix} %a, %a, %b;\n    ret %a;\n")
    for cls, typ, suffix, op in (("UDiv", "u64", "u64", "udiv"),
                                 ("URem", "u64", "u64", "umod"),
                                 ("HighProduct", "u64", "u64", "umulhi"),
                                 ("SDiv", "i64", "s64", "sdiv"),
                                 ("SRem", "i64", "s64", "smod"),
                                 ("I8Div", "i8", "s8", "sdiv"),
                                 ("U16Div", "u16", "u16", "udiv"),
                                 ("Left", "u64", "u64", "shl"),
                                 ("Right", "u64", "u64", "shr"),
                                 ("SignedRight", "i64", "s64", "sar")):
        yield cls, (f"fn calc {typ} {typ} %a {typ} %b\n"
                    f"    ir.{op}.{suffix} %a, %a, %b, 0, 0, 0;\n    ret %a;\n")
    for cls, src, dst, op in (("ToDouble", "u64", "f64", "u2f"),
                              ("FromDouble", "f64", "u64", "f2u")):
        yield cls, (f"fn calc {dst} {src} %in\n    .reg .{dst} %out;\n"
                    f"    ir.{op}.{dst} %out, %in, 0, 0, 0, 0;\n    ret %out;\n")



def verify(opts, directory):
    count = 0
    for cls, code in fixtures():
        path = directory / (cls + ".air")
        path.write_text(code, encoding="ascii")
        run([opts.airc, "emit", "jvm", path, cls + ".class"], directory)
        count += 1
    proc = run([opts.javap, "-classpath", ".", "-s", "-c", "Mixed"], directory)
    if "(JFDJ)F" not in proc.stdout or "freturn" not in proc.stdout:
        raise RuntimeError("Bad mixed-parameter method disassembly:\n" + proc.stdout)

    # These are valid AIR. A JVM rejection must not leave a partial class file.
    for cls, code in [
        ("NoLoad", "fn read u8 u64 %ptr\n    .reg .u8 %v;\n"
                   "    ld.u8 %v, %ptr;\n    ret %v;\n"),
        ("NoCall", "fn foo i64 u64 %addr i64 %value\n    .reg .s64 %r;\n"
                   "    call.s64 %r, %addr, %value;\n    ret %r;\n"),
    ]:
        path = directory / (cls + ".air")
        path.write_text(code, encoding="ascii")
        run([opts.airc, "check", path], directory)
        image = directory / (cls + ".class")
        error = run([opts.airc, "emit", "jvm", path, image], directory, ok=False)
        if not error.stderr.strip() or image.exists():
            raise RuntimeError(f"{cls}: expected a diagnostic and no output")

    # The binary AIR structure can lose the exact FP return type if there
    # is no AIR_RET. Refusing is fine; publishing ()D for an f32 is not.
    only_trap = directory / "OnlyTrap.air"
    only_trap.write_text("fn nope f32\n    trap;\n", encoding="ascii")
    run([opts.airc, "check", only_trap], directory)
    image = directory / "OnlyTrap.class"
    result = subprocess.run([str(opts.airc), "emit", "jvm", str(only_trap), str(image)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
    if result.returncode == 0:
        if "()F" not in run([opts.javap, "-classpath", ".", "-s", "OnlyTrap"], directory).stdout:
            raise RuntimeError("Trap-only f32 function lost its declared return descriptor")
    elif result.returncode < 0 or not result.stderr.strip() or image.exists():
        raise RuntimeError("Expected a clean rejection of an unknown FP return type")

    oracle = Path(__file__).resolve().with_name("JvmOracle.java")
    run([opts.javac, "-classpath", ".", "-d", ".", oracle], directory)
    result = run([opts.java, "-Xverify:all", "-classpath", ".", "JvmOracle"], directory)
    print(f"{count} AIR classes verified and executed; {result.stdout.strip()}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("airc", type=lambda p: Path(p).resolve())
    for name in ("java", "javac", "javap"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-") as directory:
        verify(args, Path(directory))
