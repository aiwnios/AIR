"""Require both frontends to reach and drain the experimental column batch."""
import argparse
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

from check import OPS, require


def slots_for(lang, log):
    slots = [(name, int(slot), int(op)) for name, slot, op in re.findall(
        rf"^shared-cir-column: {lang} (\S+) (\d+) (\d+)$", log, re.M)]
    covered = []
    for name, op in OPS.items():
        seen = {(slot, code) for func, slot, code in slots if func == name}
        require(seen == {(1, op)}, f"{lang} {name}: wanted column (1, {op}), got {seen}")
        covered.append((name, 1, op))
    require(not any(name in ("UnsignedFallback", "NarrowFallback") for name, _, _ in slots),
            f"{lang} unexpectedly used columnar lowering for a fallback")
    return covered


def check_capacity(args, hc_root):
    # The protected prefix has exactly 32 staged instructions; 16 more
    # source operations must take the unchanged path and still contribute.
    body = "a = a + b;\n" * 48
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp)/"overcap.c"
        exe = Path(tmp)/"overcap"
        c.write_text('#include <stdio.h>\n'
                     'long OverCap(long a,long b){\n'+body+'return a;}\n'
                     'int main(void){printf("overcap:%ld\\n",OverCap(7,11)); return 0;}\n')
        cb = sp.run([args.aircc, "-O0", c, "-o", exe], check=True, text=True, capture_output=True)
        cr = sp.run([exe], check=True, text=True, capture_output=True)
    with tempfile.TemporaryDirectory(prefix="columns-cap-", dir=hc_root) as tmp:
        hc = Path(tmp)/"overcap.HC"
        hc.write_text('I64 OverCap(I64 a,I64 b){\n'+body+'return a;}\n'
                      '"overcap:%d\\n",OverCap(7,11);\nExitAiwnios;\n')
        hr = sp.run([args.aiwnios.resolve(), "-dFc", hc.relative_to(hc_root)], cwd=hc_root,
                    timeout=20, check=True, text=True, capture_output=True)
    assert cr.stdout.strip()=="overcap:535", cr.stdout
    assert "overcap:535" in hr.stdout.splitlines(), hr.stdout
    for lang, log in (("C23", cb.stderr), ("HolyC", hr.stderr)):
        got=[int(x) for x in re.findall(rf"shared-cir-column: {lang} OverCap (\d+) 0", log)]
        assert got==list(range(1,33)), (lang, got)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", required=True, type=Path)
    parser.add_argument("--aiwnios", required=True, type=Path)
    parser.add_argument("--hcrt-dir", required=True, type=Path)
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    sp.run([sys.executable, here/"check.py", *sys.argv[1:], "--require-trace"], check=True)
    with tempfile.TemporaryDirectory() as tmp:
        c_trace = sp.run([args.aircc, "-O0", "-S", here/"scalar.c", "-o", Path(tmp)/"scalar.s"],
                         check=True, text=True, capture_output=True)
    hc_root = args.hcrt_dir.resolve()
    with tempfile.TemporaryDirectory(prefix="columns-test-", dir=hc_root) as tmp:
        hc = Path(tmp)/"scalar.HC"
        hc.write_bytes((here/"scalar.HC").read_bytes())
        h_trace = sp.run([args.aiwnios.resolve(), "-dFc", hc.relative_to(hc_root)], cwd=hc_root,
                         timeout=20, check=True, text=True, capture_output=True)
    c = slots_for("C23", c_trace.stderr)
    h = slots_for("HolyC", h_trace.stderr)
    check_capacity(args, hc_root)
    print(f"column consumer: C23 {c}; HolyC {h}; 32-slot cap and 16-op fallback")


if __name__ == "__main__":
    main()
