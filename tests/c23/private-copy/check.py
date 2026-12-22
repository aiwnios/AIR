"""Verify the explicit native C23 copy rule and its declined shapes."""
import argparse
from pathlib import Path
import re
import subprocess as sp
import tempfile


FLAG = "--air-c-private-copy-loop"


def check(ok, message):
    if not ok:
        raise SystemExit(message)


def run(argv, reject=None):
    result = sp.run(argv, text=True, capture_output=True, timeout=60)
    if reject is not None:
        check(result.returncode != 0 and reject in result.stderr,
              f"{argv} unexpectedly accepted or changed diagnostic: {result.stderr}")
    else:
        check(result.returncode == 0,
              f"{argv} failed ({result.returncode}):\n{result.stdout}{result.stderr}")
    return result.stdout


def functions_dump(text):
    return dict(re.findall(r"^function @([^\s(]+)\([^\n]*\n(.*?)^}\n?", text, re.M | re.S))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", required=True, type=Path)
    parser.add_argument("--frontend", required=True, type=Path)
    parser.add_argument("--cc", required=True)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        source = here / "copy.c"
        base = [args.frontend.resolve(), "-O2", "--emit-cir", source, "-o", "-"]
        original = functions_dump(run(base))
        changed = functions_dump(run(base + [FLAG]))
        wanted = {"loop1": 1, "loop17": 17, "loop128": 128}
        check(len(original) == 14 and original.keys() == changed.keys(),
              f"unexpected CIR fixture: {list(original)} vs {list(changed)}")
        for fn, body in original.items():
            after = changed[fn]
            if fn in wanted:
                n = wanted[fn]
                check("copy aggregate[" not in body and
                      after.count(f"copy aggregate[{n},1]") == 1 and
                      after.count("  unreachable\n") == body.count("  unreachable\n") + 3,
                      f"{fn} did not replace just the checked loop")
            else:
                check(body == after, f"{fn} was not supposed to match")
        check(functions_dump(run(base + [FLAG, "--no-air-c-private-copy-loop"])) == original,
              "last-wins disable did not restore stock CIR")

        for cmd in (["-O0"], ["-O2", "-g"], ["-O2", "-mcmodel=kernel", "-fno-pic", "-fno-pie"]):
            run([args.aircc.resolve(), *cmd, FLAG, "-c", source, "-o", work / "denied.o"],
                reject="requires optimized native source CIR without debug or LTO")

        for mode, compiler, extra in (
            ("host", args.cc, []),
            ("stock", args.aircc.resolve(), []),
            ("rule", args.aircc.resolve(), [FLAG]),
        ):
            obj, exe = work / f"{mode}.o", work / mode
            run([compiler, "-O2", *extra, "-c", source, "-o", obj])
            run([args.cc, "-std=c11", "-O2", here / "oracle.c", obj, "-o", exe])
            check(run([exe]).startswith("private byte loop copy:"), f"{mode} did not run oracle")
        print("3 selected loops; 11 unchanged negative/control functions; native host, stock and enabled runs match")


if __name__ == "__main__":
    main()
