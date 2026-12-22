#!/usr/bin/env python3
"""Check off-heap JVM loads and stores through airc and the Java verifier."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def fixture(directory, class_name, type_name, suffix, write):
    path = directory / (class_name + ".air")
    params = "u64 %src" + (f" u64 %dst {type_name} %x" if write else "")
    store = f"    st.{suffix} %dst, %x;\n" if write else ""
    path.write_text(f"""fn apply {type_name} {params}
    .reg .{suffix} %data;

    ld.{suffix} %data, %src;
{store}    ret %data;
""", encoding="ascii")
    return path


def mixed_access():
    # One method exercises every typed helper, including both FP descriptors.
    types = ("s8", "u8", "s16", "u16", "s32", "u32", "s64", "u64", "f32", "f64")
    lines = ["fn apply u64 u64 %src u64 %dst"]
    lines.extend(f"    .reg .{t} %{t};" for t in types)
    for t in types:
        lines.extend([f"    ld.{t} %{t}, %src;", f"    st.{t} %dst, %{t};",
                      "    add.u64 %dst, %dst, 8;"])
    return "\n".join(lines + ["    ret %u64;", ""])


def verify(opts, directory):
    def run(*cmd, check=True):
        return subprocess.run([str(s) for s in cmd], cwd=directory, check=check, timeout=60)

    for width in (8, 16, 32, 64):
        for kind, type_name, suffix, write in (
            ("Signed", f"i{width}", f"s{width}", True),
            ("Unsigned", f"u{width}", f"u{width}", False),
        ):
            class_name = f"{kind}{width}"
            path = fixture(directory, class_name, type_name, suffix, write)
            run(opts.airc, "emit", "jvm-unsafe", path, class_name + ".class")
    for width in (32, 64):
        class_name = f"Float{width}"
        path = fixture(directory, class_name, f"f{width}", f"f{width}", True)
        run(opts.airc, "emit", "jvm-unsafe", path, class_name + ".class")

    def emit_class(name, body, target="jvm-unsafe", ok=True):
        src, cls = directory / (name + ".air"), directory / (name + ".class")
        src.write_text(body, encoding="ascii")
        result = run(opts.airc, "emit", target, src, cls, check=ok)
        if not ok and (result.returncode <= 0 or cls.exists()):
            raise AssertionError(f"{name}: expected rejection without a class file")

    emit_class("MixedAccess", mixed_access())
    image = (directory / "MixedAccess.class").read_bytes()
    for method in ("loadI8", "loadU8", "loadI16", "loadU16", "loadI32", "loadU32",
                   "load64", "loadF32", "loadF64", "store8", "store16", "store32",
                   "store64", "storeF32", "storeF64"):
        if method.encode("ascii") not in image:
            raise AssertionError(f"Missing typed memory helper: {method}")

    copy = "fn apply u64 u64 %dst u64 %src\n    memcpy.u64 %dst, %src, {n};\n    ret %dst;\n"
    fill = ("fn apply u64 u64 %dst\n"
            "    ir.memset_small.u64 _, %dst, 0, 0, {byte}, {n};\n    ret %dst;\n")
    cmp = ("fn apply u64 u64 %lhs u64 %rhs\n    .reg .u64 %diff;\n"
           "    ir.memcmp_small.u64 %diff, %lhs, %rhs, 0, 0, {n};\n    ret %diff;\n")
    vector = ("fn apply u64 u64 %dst u64 %lhs u64 %rhs\n    .reg .u64 %result;\n"
              "    ir.v128_bin_mem.u64 %result, %dst, %lhs, %rhs, {op}, 0;\n    ret %result;\n")
    for n in (1, 2, 7, 8, 15, 16, 17, 31, 32, 63, 64, 127, 128):
        emit_class(f"Copy{n}", copy.format(n=n))
        emit_class(f"Fill{n}", fill.format(n=n, byte=(n * 127 + 255) % 256))
        emit_class(f"Cmp{n}", cmp.format(n=n))
    for op in range(3):
        emit_class(f"Vec{op}", vector.format(op=op))
    for name, body in (("Copy", copy.format(n=128)), ("Fill", fill.format(n=128, byte=255)),
                       ("Cmp", cmp.format(n=128)), ("Vec", vector.format(op=2))):
        emit_class("Plain" + name, body, target="jvm", ok=False)
    for name, body in (("BadSize", cmp.format(n=0)), ("LargeSize", cmp.format(n=129)),
                       ("BadFill", fill.format(n=8, byte=256)),
                       ("BadAddr", cmp.format(n=4).replace("u64 %lhs", "u32 %lhs"))):
        emit_class(name, body, ok=False)

    # The smallest frame spans 16 bytes. Exercise every address operand of
    # every operation at its last legal start and one byte beyond.
    intro = ("fn apply u64 i64 i64 i64\nframe 0 0 0\nblock 0\n"
             "0 = frame_addr i64 0 0 0 0 0\n"
             "1 = arg i64 0 0 0 0 0\n2 = arg i64 0 0 0 0 1\n3 = arg i64 0 0 0 0 2\n"
             "4 = add i64 0 1 0 0 0\n5 = add i64 0 2 0 0 0\n6 = add i64 0 3 0 0 0\n"
             "7 = memset_small i64 0 0 0 255 16\n")
    for name, op in (("Fill", "memset_small i64 4 0 0 244 16"),
                     ("Copy", "memcpy_small i64 4 5 0 0 16"),
                     ("Cmp", "memcmp_small i64 4 5 0 0 16"),
                     ("Vec", "v128_bin_mem u64 4 5 6 2 0"),
                     ("Oversized", "memset_small i64 4 0 0 3 128")):
        emit_class("Local" + name, intro + "8 = " + op + "\n9 = imm u64 0 0 0 0 3\nret 9\n")
    emit_class("BadVecEscape", intro + "8 = v128_bin_mem u64 4 5 6 1 0\nret 8\n", ok=False)

    # The ordinary JVM target must still reject valid AIR memory operations.
    rejected = directory / "Rejected.class"
    result = run(opts.airc, "emit", "jvm", "Signed64.air", rejected, check=False)
    if result.returncode <= 0 or rejected.exists():
        raise AssertionError("plain jvm must reject memory and publish no class")

    # The opt-in profile covers scalar memory, not AIR atomic operations.
    native_cas = directory / "Atomic.air"
    native_cas.write_text("""fn cmpxchg u64 u64 %ptr u32 %expected u32 %replacement
    .reg .u64 %old;

    atom.cas.u32 %old, %ptr, %expected, %replacement;
    ret %old;
""", encoding="ascii")
    run(opts.airc, "check", native_cas)
    result = run(opts.airc, "emit", "jvm-unsafe", native_cas, rejected, check=False)
    if result.returncode <= 0 or rejected.exists():
        raise AssertionError("jvm-unsafe must reject unsupported atomic operations")

    oracle = Path(__file__).with_name("JvmUnsafeOracle.java").resolve()
    run(opts.javac, "-classpath", ".", "-d", ".", opts.runtime, oracle)
    run(opts.java, "-Xverify:all", "-classpath", ".", "JvmUnsafeOracle")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("airc", type=lambda p: Path(p).resolve())
    parser.add_argument("runtime", type=lambda p: Path(p).resolve())
    parser.add_argument("--java", default="java")
    parser.add_argument("--javac", default="javac")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-unsafe-") as directory:
        verify(options, Path(directory))
