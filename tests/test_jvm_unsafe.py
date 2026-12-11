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

    # The ordinary JVM target must still reject valid AIR memory operations.
    rejected = directory / "Rejected.class"
    result = run(opts.airc, "emit", "jvm", "Signed64.air", rejected, check=False)
    if result.returncode <= 0 or rejected.exists():
        raise AssertionError("plain jvm must reject memory and publish no class")

    # An Unsafe target is not a general native-call target.
    native_call = directory / "Indirect.air"
    native_call.write_text("""fn apply i64 u64 %addr i64 %value
    .reg .s64 %r;

    call.s64 %r, %addr, %value;
    ret %r;
""", encoding="ascii")
    run(opts.airc, "check", native_call)
    result = run(opts.airc, "emit", "jvm-unsafe", native_call, rejected, check=False)
    if result.returncode <= 0 or rejected.exists():
        raise AssertionError("jvm-unsafe must reject indirect native calls")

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
