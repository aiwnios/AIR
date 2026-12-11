#!/usr/bin/env python3
"""Exercise persistent Java-owned data through the AIR classfile CLI."""
import argparse
from pathlib import Path
import subprocess
import tempfile


INSTALL = """fn apply u64 u64 %cell u64 %ptr
    st.u64 %cell, %ptr;
    ret %ptr;
"""
HASH = """fn apply u64 u64 %cell u64 %len
    .reg .u64 %src, %hash, %byte64;
    .reg .u8 %byte;
    .reg .pred %done;
    ld.u64 %src, %cell;
    mov.u64 %hash, 14695981039346656037;
loop:
    setp.eq.u64 %done, %len, 0;
    @%done bra done;
    ld.u8 %byte, %src;
    cvt.u64.u8 %byte64, %byte;
    xor.u64 %hash, %hash, %byte64;
    mul.u64 %hash, %hash, 1099511628211;
    add.u64 %src, %src, 1;
    sub.u64 %len, %len, 1;
    bra loop;
done:
    ret %hash;
"""
TOUCH = """fn apply u64 u64 %data u64 %value
    .reg .u64 %old;
    ld.u64 %old, %data;
    st.u64 %data, %value;
    ret %old;
"""


def verify(opts, work):
    def run(*cmd):
        subprocess.run([str(x) for x in cmd], cwd=work, check=True, timeout=60)

    for name, air in (("InstallBlob", INSTALL), ("HashBlob", HASH), ("TouchData", TOUCH)):
        source = work / (name + ".air")
        source.write_text(air, encoding="ascii")
        run(opts.airc, "emit", "jvm-unsafe", source, name + ".class")
    oracle = Path(__file__).with_name("JvmStaticDataOracle.java").resolve()
    run(opts.javac, "-classpath", ".", "-d", ".", opts.memory, opts.data, oracle)
    run(opts.java, "-Xverify:all", "-classpath", ".", "JvmStaticDataOracle")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("airc", "memory", "data"):
        parser.add_argument(name, type=lambda s: Path(s).resolve())
    for name in ("java", "javac"):
        parser.add_argument("--" + name, default=name)
    with tempfile.TemporaryDirectory(prefix="air-jvm-static-") as directory:
        verify(parser.parse_args(), Path(directory))
