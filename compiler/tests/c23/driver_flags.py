#!/usr/bin/env python3
"""Regression checks for driver/frontend option mapping.

Each section pins one audited flag interaction. The script takes the built
aircc path; the frontend is expected next to it.
"""
import os
import subprocess as sp
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # .../compiler
CC = os.environ.get("CC", "cc")


def run(cmd, cwd=None, stdin=None, check=True):
    p = sp.run(cmd, cwd=cwd, input=stdin, capture_output=True, text=True)
    if check and p.returncode:
        raise AssertionError(f"command failed: {cmd}\nstdout:{p.stdout}\nstderr:{p.stderr}")
    return p


def test_march_ignores_host_cpu():
    """-march=NAME must describe the target, not the build host.

    The host CPUID mask is passed as zero here; named levels must still
    resolve. Only -march=native may consume the mask.
    """
    src = r'''
#include "air/isa_features.h"
int main(void) {
    AirIsaFeatures f;
    if (!air_isa_features("haswell", 0, &f)) return 1;
    if (!(f.target_features & AIR_FEATURE_FMA3)) return 2;
    if (!(f.target_features & AIR_FEATURE_AVX2)) return 3;
    if (!(f.target_features & AIR_FEATURE_BMI1)) return 4;
    if (!air_isa_features("x86-64-v2", 0, &f)) return 5;
    if (!(f.target_features & AIR_FEATURE_SSE4_1)) return 6;
    if (!air_isa_features("native", 0, &f)) return 7;
    if (f.use_avx || f.target_features) return 8;
    if (air_isa_features("not-a-cpu", 0, &f)) return 9;
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="air-flags-") as d:
        d = Path(d)
        (d / "probe.c").write_text(src)
        exe = d / "probe"
        run([CC, "-std=c11", f"-I{ROOT / 'include'}", str(d / "probe.c"), "-o", str(exe)])
        run([str(exe)])


def main():
    global AIRCC, FRONTEND
    aircc = Path(sys.argv[1]).resolve()
    if not aircc.exists():
        print("aircc not found", aircc)
        return 77
    AIRCC = aircc
    FRONTEND = aircc.with_name("airc23-fe")
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_") and callable(v)]
    for t in tests:
        t()
        print(f"ok {t.__name__}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
