#!/usr/bin/env python3
"""Check scoped segment loads through airc and real Java threads."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("airc", type=lambda p: Path(p).resolve())
    parser.add_argument("runtime", type=lambda p: Path(p).resolve())
    parser.add_argument("--java", default="java")
    parser.add_argument("--javac", default="javac")
    args = parser.parse_args()
    oracle = Path(__file__).with_name("JvmContextOracle.java").resolve()
    with tempfile.TemporaryDirectory(prefix="air-jvm-context-") as tmp:
        d = Path(tmp)

        def emit(cls, text, target="jvm-unsafe", reason=None):
            code, out = d / (cls + ".air"), d / (cls + ".class")
            code.write_text(text)
            p = subprocess.run([args.airc, "emit", target, code, out], text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
            if reason:
                assert p.returncode > 0 and reason in p.stderr and not out.exists(), p.stderr
            else:
                assert p.returncode == 0 and out.is_file(), p.stderr

        def load(selector, offset, ty="s64"):
            return f"""fn read i{ty[1:]}
    .reg .{ty} %v;
    ir.seg_load.{ty} %v, 0, 0, 0, {selector}, {offset};
    ret %v;
"""

        for cls, seg, off in (("TaskSlot", 0, 240), ("CpuSlot", 1, 248),
                              ("Negative", 0, -16), ("BothSlot", 1, 240)):
            emit(cls, load(seg, off))
        emit("Pure", load(0, 240), "jvm", "does not support AIR seg_load")
        emit("BadSegment", load(2, 0), reason="invalid segment")
        emit("OutOfRange", load(1, -2147483649), reason="invalid segment")
        emit("BadWidth", load(0, 240, "s32"), reason="invalid JVM segment")
        # A frontend can reserve a native TLS register without reading it.
        pinned = "fn read i64\npin 15\nblock 0\n0 = seg_load i64 0 0 0 0 240\n"
        emit("Reserve", pinned + "ret 0\n")
        emit("UsePin", pinned + "1 = pin_get i64 0 0 0 15 0\nret 1\n",
             reason="does not support AIR pin_get")
        subprocess.run([args.javac, "-cp", d, "-d", d, args.runtime, oracle],
                       check=True, timeout=30)
        subprocess.run([args.java, "-Xverify:all", "-cp", d, "JvmContextOracle"],
                       check=True, timeout=30)


if __name__ == "__main__":
    main()
