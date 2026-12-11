#!/usr/bin/env python3
"""Check all JVM bit operations and their native-memory opt-in."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def run(cmd, cwd, ok=True):
    proc = subprocess.run(list(map(str, cmd)), cwd=cwd, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, timeout=60)
    if (ok and proc.returncode) or (not ok and proc.returncode <= 0):
        raise RuntimeError(f"{cmd} returned {proc.returncode}\n{proc.stdout}{proc.stderr}")
    return proc.stderr


NAMES = ("Test", "TestFlag", "Set", "LockedSet", "Reset", "LockedReset", "Toggle", "LockedToggle")


def fixture(mode, bit="i64"):
    return f"""fn apply i64 u64 {bit}
block 0
0 = arg u64 0 0 0 0 0
1 = arg {bit} 0 0 0 0 1
2 = bitop i64 0 1 0 {mode} 0
ret 2
"""


FRAME = """fn apply i64 i64
frame 16 0 0
block 0
0 = arg i64 0 0 0 0 0
1 = frame_addr i64 0 0 0 0 -16
2 = frame_addr i64 0 0 0 0 8
3 = imm i64 0 0 0 0 0
4 = store i64 2 3 0 8 0
5 = bitop i64 1 0 0 3 0
6 = bitop i64 1 0 0 5 0
ret 6
"""


def emit(opts, work, name, source, target="jvm-unsafe", reason=None):
    text, image = work / (name + ".air"), work / (name + ".class")
    text.write_text(source, encoding="ascii")
    error = run([opts.airc, "emit", target, text, image], work, ok=reason is None)
    if reason and (reason not in error or image.exists()):
        raise RuntimeError(f"{name}: expected '{reason}' with no output, got {error}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("airc", "native_memory"):
        parser.add_argument(name, type=lambda p: Path(p).resolve())
    for name in ("java", "javac"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-bitop-") as name:
        work = Path(name)
        for mode, cls in enumerate(NAMES):
            emit(args, work, cls, fixture(mode))
        emit(args, work, "Frame", FRAME)
        emit(args, work, "FramePacked", FRAME.replace(" -16", " -15"))
        # Selected byte is in the frame but its aligned CAS word is not.
        fringe = """fn apply i64 i64
frame 29 0 0
block 0
0 = arg i64 0 0 0 0 0
1 = frame_addr i64 0 0 0 0 -28
2 = bitop i64 1 0 0 3 0
ret 2
"""
        emit(args, work, "FrameFringe", fringe)
        emit(args, work, "Denied", fixture(3), target="jvm", reason="does not support AIR bitop")
        emit(args, work, "BadMode", fixture(8), reason="invalid bit operation")
        emit(args, work, "BadType", fixture(3, "f64"), reason="invalid JVM bit operation mode or operand type")
        oracle = Path(__file__).resolve().with_name("JvmBitOpOracle.java")
        run([args.javac, "-classpath", ".", "-d", ".", args.native_memory, oracle], work)
        proc = subprocess.run([args.java, "-Xverify:all", "-classpath", ".", "JvmBitOpOracle"],
                              cwd=work, timeout=60)
        proc.check_returncode()
