"""Check the C23 and/or HolyC native shared scalar lowering and fallback paths."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile


OPS = {f"Scalar{name}": op for op, name in enumerate(("Add", "Sub", "Mul", "And", "Or", "Xor"))}
PREFIXES = [f"scalar:{name[6:]}:" for name in OPS] + ["unsigned:", "narrow:"]


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def run(argv, timeout=30, **kwargs):
    result = sp.run(argv, text=True, capture_output=True, timeout=timeout, **kwargs)
    require(result.returncode == 0,
            f"{argv} exited {result.returncode}:\n{result.stdout}{result.stderr}")
    return result


def check_trace(language, log, *, require_ops=True):
    records = re.findall(rf"^shared-cir: {language} (\S+) (\d+)$", log, re.M)
    for name, op in OPS.items():
        seen = {int(code) for func, code in records if func == name}
        if seen or require_ops:
            require(seen == {op}, f"{language} {name}: wanted opcode {op}, got {seen}")
    for name in ("UnsignedFallback", "NarrowFallback"):
        require(not any(func == name for func, _ in records),
                f"{language} {name} unexpectedly used the shared path")


def check_c23(aircc, here, work, expected, require_trace):
    for opt in ("-O0", "-O2"):
        exe = work / "scalar"
        build = run([aircc, opt, here / "scalar.c", "-o", exe])
        output = run([exe]).stdout.splitlines()
        require(output == expected, f"C23 {opt}: expected {expected}, got {output}")
        if require_trace:
            # Require the exact opcode coverage at O0, before CIR optimization.
            check_trace("C23", build.stderr, require_ops=opt == "-O0")


def check_holyc(args, here, work, expected):
    env = os.environ.copy()
    for name in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET"):
        env.pop(name, None)
    home = work / "home"
    home.mkdir()
    env.update(HOME=str(home), SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    if args.source_dir:
        root = work / "drive"
        root.mkdir()
        for directory in ("Src", "God"):
            shutil.copytree(args.source_dir / directory, root / directory)
        sp.run(["sh", args.source_dir / "scripts/stage-holyc-asm.sh", args.source_dir, root], check=True)
        boot = run([args.aiwnios.resolve(), "-db"], cwd=root, env=env, timeout=120)
        require(re.search(r"^Errs:0\b", boot.stdout + "\n" + boot.stderr, re.M)
                and (root / "HCRT2.BIN").is_file(), "HolyC bootstrap did not produce a clean HCRT")
    else:
        root = args.hcrt_dir.resolve()
        require((root / "HCRT2.BIN").is_file(), f"Missing HCRT2.BIN in {root}")
    with tempfile.TemporaryDirectory(prefix="shared-cir-test-", dir=root) as tmp:
        hc = Path(tmp) / "scalar.HC"
        shutil.copyfile(here / hc.name, hc)
        for opt in ("none", "speed_and_size"):
            result = run([args.aiwnios.resolve(), f"--jit-opt-level={opt}", "-dFc",
                          hc.relative_to(root)], cwd=root, env=env)
            output = [line for line in result.stdout.splitlines()
                      if line.startswith(("scalar:", "unsigned:", "narrow:"))]
            require(output == expected, f"HolyC {opt}: expected {expected}, got {output}")
            if args.require_trace:
                check_trace("HolyC", result.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", type=Path)
    parser.add_argument("--aiwnios", type=Path)
    hcrt = parser.add_mutually_exclusive_group()
    hcrt.add_argument("--source-dir", type=Path, help="Bootstrap a matching HCRT in a private drive")
    hcrt.add_argument("--hcrt-dir", type=Path, help="Existing Aiwnios drive with a matching HCRT")
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--require-trace", action="store_true", help="Require all six shared opcodes")
    args = parser.parse_args()
    if not (args.aircc or args.aiwnios):
        parser.error("provide --aircc and/or --aiwnios")
    if bool(args.aiwnios) != bool(args.source_dir or args.hcrt_dir):
        parser.error("--aiwnios requires --source-dir or --hcrt-dir, and vice versa")

    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        oracle = work / "oracle"
        run([args.cc, "-std=c11", "-O0", here / "scalar.c", "-o", oracle])
        expected = run([oracle]).stdout.splitlines()
        require(len(expected) == len(PREFIXES)
                and all(line.startswith(prefix) for line, prefix in zip(expected, PREFIXES)),
                f"Incomplete host C oracle: {expected}")
        if args.aircc:
            check_c23(args.aircc.resolve(), here, work, expected, args.require_trace)
        if args.aiwnios:
            check_holyc(args, here, work, expected)


if __name__ == "__main__":
    main()
