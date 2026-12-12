#!/usr/bin/env python3
"""Check bounded JVM frames through airc and the Java runtime."""
import argparse
from pathlib import Path
import subprocess
import tempfile


# Compiler-generated records express frame metadata and virtual pointer slots.
LOOP = """fn sum i64 i64
frame 29 24 10
slot i64
slot i64
slot i64
block 0
0 = frame_addr i64 0 0 0 0 -29
1 = vset i64 0 0 0 0 0
2 = imm i64 0 0 0 0 0
3 = vset i64 2 0 0 0 1
4 = vset i64 2 0 0 0 2
next
block 1
5 = arg i64 0 0 0 0 0
6 = vget i64 0 0 0 0 1
7 = icmp bool 6 5 0 5 0
jnz 7 3
block 2
8 = vget i64 0 0 0 0 0
9 = vget i64 0 0 0 0 1
10 = imm i64 0 0 0 0 3
11 = imm i64 0 0 0 0 9
12 = mul i64 9 10 0 0 0
13 = add i64 12 11 0 0 0
14 = store u64 8 13 0 8 0
15 = load i64 8 0 0 8 0
16 = vget i64 0 0 0 0 2
17 = add i64 15 16 0 0 0
18 = vset i64 17 0 0 0 2
19 = imm i64 0 0 0 0 1
20 = add i64 9 19 0 0 0
21 = vset i64 20 0 0 0 1
22 = imm i64 0 0 0 0 8
23 = add i64 8 22 0 0 0
24 = vset i64 23 0 0 0 0
jmp 1
block 3
25 = vget i64 0 0 0 0 2
ret 25
"""

MIXED = """fn calc i64 u64 i64
frame 9 15 16
block 0
0 = arg u64 0 0 0 0 0
1 = arg i64 0 0 0 0 1
2 = frame_addr i64 0 0 0 0 40
3 = load i64 0 0 0 8 0
4 = store u64 2 3 0 8 0
5 = load i64 2 0 0 8 0
6 = sdiv i64 5 1 0 0 0
ret 6
"""

INVALID = (
    "ret 0\n",  # return a borrowed address after its storage is freed
    "1 = store u64 0 0 0 8 0\n2 = imm i64 0 0 0 0 0\nret 2\n",
    "1 = imm i64 0 0 0 0 0\n2 = select i64 1 0 1 0 0\nret 2\n",
)


def run(args, cwd, ok=True):
    result = subprocess.run([str(x) for x in args], cwd=cwd, text=True,
                            capture_output=True, timeout=60)
    if (ok and result.returncode) or (not ok and result.returncode <= 0):
        raise RuntimeError(f"{args} returned {result.returncode}\n{result.stdout}{result.stderr}")
    return result


def emit(opts, work, cls, air, target="jvm-unsafe", ok=True):
    fixture, image = work / (cls + ".air"), work / (cls + ".class")
    fixture.write_text(air, encoding="ascii")
    result = run([opts.airc, "emit", target, fixture, image], work, ok)
    if not ok and (not result.stderr.strip() or image.exists()):
        raise RuntimeError(f"{cls}: expected a diagnostic and no output")


def outlined_frame():
    """Large guarded function with an early exit and an exception in a helper."""
    code = ["fn calc i64 i64 i64", "frame 32 0 0", "block 0",
            "0 = frame_addr i64 0 0 0 0 -29", "1 = imm i64 0 0 0 0 42",
            "2 = store u64 0 1 0 8 0", "next"]
    n = 3
    for block in range(1, 21):
        code.extend([f"block {block}", f"{n} = frame_addr i64 0 0 0 0 -29",
                     f"{n+1} = imm i64 0 0 0 0 1"])
        addr = n
        n += 2
        # Keep the fixture above the 8k outlining threshold even with typed
        # loads/stores and stack forwarding.
        for _ in range(40):
            code.extend([f"{n} = load i64 {addr} 0 0 8 0",
                         f"{n+1} = add i64 {n} {addr+1} 0 0 0",
                         f"{n+2} = store u64 {addr} {n+1} 0 8 0"])
            n += 3
        if block == 3:
            code.extend([f"{n} = arg i64 0 0 0 0 0", f"jnz {n} 21"])
            n += 1
        elif block == 13:
            code.extend([f"{n} = arg i64 0 0 0 0 1",
                         f"{n+1} = sdiv i64 {n-2} {n} 0 0 0",
                         f"{n+2} = store u64 {addr} {n+1} 0 8 0", "next"])
            n += 3
        else:
            code.append("next")
    code.extend(["block 21", f"{n} = frame_addr i64 0 0 0 0 -29",
                 f"{n+1} = load i64 {n} 0 0 8 0", f"ret {n+1}"])
    return "\n".join(code) + "\n"


def verify(opts, work):
    emit(opts, work, "FrameRegions", outlined_frame())
    emit(opts, work, "FrameLoop", LOOP)
    emit(opts, work, "FrameMixed", MIXED)
    emit(opts, work, "NoFrame", LOOP, target="jvm", ok=False)
    for i, body in enumerate(INVALID):
        emit(opts, work, f"BadFrame{i}",
             "fn nope i64\nframe 16 0 0\nblock 0\n0 = frame_addr i64 0 0 0 0 -8\n" + body,
             ok=False)
    oracle = Path(__file__).resolve().with_name("JvmFrameOracle.java")
    run([opts.javac, "-classpath", ".", "-d", ".", opts.runtime, oracle], work)
    print(run([opts.java, "-Xverify:all", "-classpath", ".", "JvmFrameOracle"], work).stdout.strip())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("airc", type=lambda p: Path(p).resolve())
    parser.add_argument("runtime", type=lambda p: Path(p).resolve())
    for name in ("java", "javac"):
        parser.add_argument("--" + name, default=name)
    with tempfile.TemporaryDirectory(prefix="air-jvm-frame-") as directory:
        verify(parser.parse_args(), Path(directory))
