#!/usr/bin/env python3
"""Verify C23 bounded restrict-copy admission and executable byte semantics."""
import os
import platform
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path


def main():
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        return 77
    aircc, hostcc = (str(Path(x).resolve()) for x in sys.argv[1:])
    here = Path(__file__).resolve().parent
    env = dict(os.environ, AIRCC_CLANG="/no/external/clang")
    with tempfile.TemporaryDirectory(prefix="air-byte-copy-loop-") as temp:
        d = Path(temp)
        common = [aircc, "-std=c23", "-ffreestanding", "-fno-builtin"]
        for opt in ("-O0", "-Os", "-O2", "-O3"):
            cir = d / "copy.cir"
            sp.run([*common, opt, "--emit-cir", here / "copy.c", "-o", cir],
                   env=env, cwd=d, check=True, timeout=30)
            bodies = dict(re.findall(r"^function @(\w+)\(.*?\{\n(.*?)^\}",
                                     cir.read_text(), re.M | re.S))
            assert len(bodies) == 18, bodies.keys()
            got = {name for name, body in bodies.items()
                   if re.search(r"^  copy aggregate\[", body, re.M)}
            expected = {"copy8", "copy16"} if opt in ("-O2", "-O3") else set()
            assert got == expected, (opt, got)
            for name in got:
                width = int(name[4:])
                assert bodies[name].count(f"copy aggregate[{width},1]") == 1
                assert re.findall(r"^bb[0-9]+:$", bodies[name], re.M) == ["bb1:"]
                assert not re.search(r"^  (jump|branch|unreachable|store|load)\b", bodies[name], re.M)
            if got:
                obj, exe = d / "copy.o", d / "oracle"
                sp.run([*common, opt, "-c", here / "copy.c", "-o", obj],
                       env=env, cwd=d, check=True, timeout=30)
                sp.run([hostcc, "-O2", here / "oracle.c", obj, "-o", exe],
                       cwd=d, check=True, timeout=30)
                result = sp.run([exe], cwd=d, capture_output=True, text=True,
                                check=True, timeout=30)
                assert result.stdout == "byte-copy cases: 140\n", result.stdout
                print(opt, result.stdout.strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
