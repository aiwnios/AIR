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


def slot_regions(keep_live=False):
    """Four loop bodies with switch entries, mixed locals and a shared frame."""
    code = ["fn calc i64 i64 i64", "frame 32 0 0", "slot i64", "slot f32",
            "slot f64", "slot i64", "switchcase -1 19", "switchcase 0 2",
            "switchrange 1 4 6", "switchcase 5 10", "switchmap 0 4 14", "block 0",
            "0 = frame_addr i64 0 0 0 0 -29", "1 = imm i64 0 0 0 0 42",
            "2 = store u64 0 1 0 8 0", "3 = arg i64 0 0 0 0 1",
            "4 = vset i64 3 0 0 0 3", "next", "block 1",
            "5 = arg i64 0 0 0 0 0", "switch 5 0"]
    n = 6
    for start in range(2, 18, 4):
        code.extend([f"block {start}", f"{n} = imm i64 0 0 0 0 2",
                     f"{n+1} = vset i64 {n} 0 0 0 0",
                     f"{n+2} = imm f32 0 0 0 0 1065353216",
                     f"{n+3} = vset f32 {n+2} 0 0 0 1",
                     f"{n+4} = imm f64 0 0 0 0 4611686018427387904",
                     f"{n+5} = vset f64 {n+4} 0 0 0 2", "next",
                     f"block {start+1}", f"{n+6} = frame_addr i64 0 0 0 0 -29",
                     f"{n+7} = imm i64 0 0 0 0 1"])
        addr = n + 6
        n += 8
        for _ in range(180):
            code.extend([f"{n} = load i64 {addr} 0 0 8 0",
                         f"{n+1} = add i64 {n} {addr+1} 0 0 0",
                         f"{n+2} = store u64 {addr} {n+1} 0 8 0"])
            n += 3
        code.extend(["next", f"block {start+2}", f"{n} = vget f32 0 0 0 0 1",
                     f"{n+1} = vget f64 0 0 0 0 2",
                     f"{n+2} = f2i i64 {n} 0 0 0 0", f"{n+3} = f2i i64 {n+1} 0 0 0 0",
                     f"{n+4} = add i64 {n+2} {n+3} 0 0 0",
                     f"{n+5} = frame_addr i64 0 0 0 0 -29",
                     f"{n+6} = load i64 {n+5} 0 0 8 0",
                     f"{n+7} = add i64 {n+6} {n+4} 0 0 0",
                     f"{n+8} = store u64 {n+5} {n+7} 0 8 0",
                     f"{n+9} = vget i64 0 0 0 0 0", f"{n+10} = imm i64 0 0 0 0 1",
                     f"{n+11} = sub i64 {n+9} {n+10} 0 0 0",
                     f"{n+12} = vset i64 {n+11} 0 0 0 0", f"jnz {n+11} {start+1}",
                     f"block {start+3}", "next"])
        n += 13
    code.extend(["block 18", f"{n} = frame_addr i64 0 0 0 0 -29",
                 f"{n+1} = load i64 {n} 0 0 8 0"])
    if keep_live:
        code.extend([f"{n+2} = vget i64 0 0 0 0 3", f"{n+3} = add i64 {n+1} {n+2} 0 0 0",
                     f"ret {n+3}"])
        n += 2
    else:
        code.append(f"ret {n+1}")
    code.extend(["block 19", f"{n+2} = vget i64 0 0 0 0 3", f"ret {n+2}"])
    return "\n".join(code) + "\n"


def verify(opts, work):
    emit(opts, work, "SlotRegions", slot_regions())
    emit(opts, work, "CrossRegionLive", slot_regions(keep_live=True))
    emit(opts, work, "FrameRegions", outlined_frame())
    emit(opts, work, "FrameLoop", LOOP)
    # The frame low address includes padding for the nine-byte local area.
    # A complete aligned word can be scalar-replaced, but an unaligned
    # access spanning two words (or one beyond the frame) needs the frame.
    for cls, offset, scalar_replaced in [
            ("FrameMixed", 40, True), ("FrameNegative", -8, True),
            ("FrameUnaligned", 39, False), ("FrameOverrun", 48, False)]:
        emit(opts, work, cls, MIXED.replace("frame_addr i64 0 0 0 0 40",
                                          f"frame_addr i64 0 0 0 0 {offset}"))
        image = (work / (cls + ".class")).read_bytes()
        if b"load64" not in image:  # raw caller pointer, no frame proof
            raise AssertionError(f"{cls}: raw pointer incorrectly specialized")
        if (b"allocateFrame" not in image) != scalar_replaced:
            raise AssertionError(f"{cls}: unexpected frame allocation")
        if b"loadAligned64" in image or b"storeAligned64" in image:
            raise AssertionError(f"{cls}: unexpected physical aligned-word dispatch")
    emit(opts, work, "NoFrame", LOOP, target="jvm", ok=False)
    for i, body in enumerate(INVALID):
        emit(opts, work, f"BadFrame{i}",
             "fn nope i64\nframe 16 0 0\nblock 0\n0 = frame_addr i64 0 0 0 0 -8\n" + body,
             ok=False)
    oracle = Path(__file__).resolve().with_name("JvmFrameOracle.java")
    oracles = [oracle, oracle.with_name("JvmLiveFrameOracle.java")]
    run([opts.javac, "-classpath", ".", "-d", ".", opts.runtime, *oracles], work)
    for test in oracles:
        print(run([opts.java, "-Xverify:all", "-classpath", ".", test.stem], work).stdout.strip())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("airc", type=lambda p: Path(p).resolve())
    parser.add_argument("runtime", type=lambda p: Path(p).resolve())
    for name in ("java", "javac"):
        parser.add_argument("--" + name, default=name)
    with tempfile.TemporaryDirectory(prefix="air-jvm-frame-") as directory:
        verify(parser.parse_args(), Path(directory))
