#!/usr/bin/env python3
"""Cross-architecture AIRPL vs CBQN benchmark runner (x86-64, AArch64, RV64).

Compares AIRPL against CBQN on 12 array/numerical/stencil workloads with exact
checksum verification. Supports native execution and QEMU user-mode emulation.

Examples:
  python3 tools/bench_apl_cross.py --arch x64 --airpl ./build/airpl --cbqn ~/devel/CBQN/BQN
  python3 tools/bench_apl_cross.py --arch all --build-root /tmp/cross-bench
"""
import argparse
import math
import os
import re
import subprocess
import sys

BENCH = [
    ("SAXPY (100k F64)",
     "⎕IO←0 ⋄ x←0.5+⍳100000 ⋄ y←1.25+⍳100000",
     "2.5×x+y",
     "x←0.5+↕100000 ⋄ y←1.25+↕100000",
     "2.5×x+y",
     "+/", "+´", 20),
    ("Dot Product (100k F64)",
     "⎕IO←0 ⋄ x←0.5+⍳100000 ⋄ y←1.25+⍳100000",
     "+/ x×y",
     "x←0.5+↕100000 ⋄ y←1.25+↕100000",
     "+´ x×y",
     "", "", 20),
    ("Sq-L2 Dist (100k F64)",
     "⎕IO←0 ⋄ x←0.5+⍳100000 ⋄ y←1.25+⍳100000",
     "+/ (x-y)×(x-y)",
     "x←0.5+↕100000 ⋄ y←1.25+↕100000",
     "+´ (x-y)×(x-y)",
     "", "", 20),
    ("Prefix Sum +\\ (50k I64)",
     "⎕IO←0 ⋄ x←1+100|⍳50000",
     "+\\x",
     "x←1+100|↕50000",
     "+`x",
     "+/", "+´", 20),
    ("Row-Sums +/ (256x256)",
     "⎕IO←0 ⋄ m←256 256⍴0.5+⍳65536",
     "+/m",
     "m←256‿256⥊0.5+↕65536",
     "+´˘m",
     "+/", "+´", 20),
    ("Matmul +.× (64x64)",
     "⎕IO←0 ⋄ a←64 64⍴0.01×⍳4096 ⋄ b←64 64⍴0.01×1+⍳4096",
     "a +.× b",
     "a←64‿64⥊0.01×↕4096 ⋄ b←64‿64⥊0.01×1+↕4096",
     "(<˘a) (+´∘×)⌜ (<˘⍉b)",
     "+/ ,", "+´ ⥊", 10),
    ("Filter m/v (50k F64)",
     "⎕IO←0 ⋄ v←(25000-⍳50000)×0.1",
     "(v>0)/v",
     "v←(25000-↕50000)×0.1",
     "(v>0)/v",
     "+/", "+´", 20),
    ("Sort / Grade (20k I64)",
     "⎕IO←0 ⋄ x←10000|(7919×⍳20000)+104729",
     "x[⍋x]",
     "x←10000|(7919×↕20000)+104729",
     "∧x",
     "+/", "+´", 10),
    ("Nub / Unique (20k I64)",
     "⎕IO←0 ⋄ x←500|7919×⍳20000",
     "((x⍳x)=⍳≢x)/x",
     "x←500|7919×↕20000",
     "⍷x",
     "+/", "+´", 10),
    ("Histogram / Runs (20k I64)",
     "⎕IO←0 ⋄ x←500|7919×⍳20000 ⋄ s←x[⍋x] ⋄ hist←{i←1,(1↓⍵)≠¯1↓⍵ ⋄ p←i/⍳≢⍵ ⋄ (1↓p,≢⍵)-p}",
     "hist s",
     "x←500|7919×↕20000 ⋄ s←∧x ⋄ Hist←{i←1∾(1↓𝕩)≠¯1↓𝕩 ⋄ p←i/↕≠𝕩 ⋄ (1↓p∾≠𝕩)-p}",
     "Hist s",
     "+/", "+´", 10),
    ("OLS + R² (50k F64)",
     "⎕IO←0 ⋄ x←0.001×⍳50000 ⋄ y←2.3×x+0.5+0.01×10|⍳50000 ⋄ ols←{mx←(+/⍺)÷≢⍺ ⋄ my←(+/⍵)÷≢⍵ ⋄ dx←⍺-mx ⋄ dy←⍵-my ⋄ b1←(+/dx×dy)÷+/dx×dx ⋄ b0←my-b1×mx ⋄ res←⍵-b0+b1×⍺ ⋄ 1-(+/res×res)÷+/dy×dy}",
     "x ols y",
     "x←0.001×↕50000 ⋄ y←2.3×x+0.5+0.01×10|↕50000 ⋄ Ols←{mx←(+´𝕨)÷≠𝕨 ⋄ my←(+´𝕩)÷≠𝕩 ⋄ dx←𝕨-mx ⋄ dy←𝕩-my ⋄ b1←(+´dx×dy)÷+´dx×dx ⋄ b0←my-b1×mx ⋄ res←𝕩-b0+b1×𝕨 ⋄ 1-(+´res×res)÷+´dy×dy}",
     "x Ols y",
     "", "", 10),
    ("Game of Life 10×(64×64)",
     "⎕IO←0 ⋄ g←64 64⍴0=3|⍳4096 ⋄ step←{u←¯1⊖⍵ ⋄ d←1⊖⍵ ⋄ n←u+d+(¯1⌽⍵)+(1⌽⍵)+(¯1⌽u)+(1⌽u)+(¯1⌽d)+(1⌽d) ⋄ (n=3)∨⍵∧n=2} ⋄ life←{step step step step step step step step step step ⍵}",
     "life g",
     "g←64‿64⥊0=3|↕4096 ⋄ Step←{u←¯1⌽𝕩 ⋄ d←1⌽𝕩 ⋄ n←u+d+(¯1⌽˘𝕩)+(1⌽˘𝕩)+(¯1⌽˘u)+(1⌽˘u)+(¯1⌽˘d)+(1⌽˘d) ⋄ (n=3)∨𝕩∧n=2} ⋄ Life←{Step Step Step Step Step Step Step Step Step Step 𝕩}",
     "Life g",
     "+/ ,", "+´ ⥊", 5),
]


def run_airpl(cmd_prefix, airpl_bin, setup, expr, chk, reps):
    script = f"{setup}\n]bench {reps} {expr}\n{chk} ({expr})\n"
    p = subprocess.run(cmd_prefix + [airpl_bin], input=script, text=True,
                       capture_output=True, timeout=180)
    if p.returncode != 0:
        raise RuntimeError(f"airpl error:\n{p.stderr}\n{p.stdout}")
    m = re.search(r"min=([0-9.]+)ms", p.stdout)
    if not m:
        raise RuntimeError(f"airpl parse error:\n{p.stdout}")
    ms = float(m.group(1))
    lines = [ln.strip() for ln in p.stdout.splitlines() if ln.strip()]
    val = float(lines[-1].replace("¯", "-"))
    return ms, val


def run_cbqn(cmd_prefix, cbqn_bin, setup, expr, chk, reps):
    code = (f"{setup}\n"
            f"r0←{expr}\n"
            f"ts←{{t0←•MonoTime@ ⋄ r1←{expr} ⋄ 1000×(•MonoTime@)-t0}}¨↕{reps}\n"
            f"•Out •Fmt ⌊´ts\n"
            f"•Out •Fmt {chk} r0\n")
    p = subprocess.run(cmd_prefix + [cbqn_bin, "-e", code], text=True,
                       capture_output=True, timeout=180)
    if p.returncode != 0:
        raise RuntimeError(f"cbqn error:\n{p.stderr}\n{p.stdout}")
    lines = [ln.strip() for ln in p.stdout.splitlines() if ln.strip()]
    ms = float(lines[-2].replace("¯", "-"))
    val = float(lines[-1].replace("¯", "-"))
    return ms, val


def bench_arch(name, cmd_prefix, airpl_bin, cbqn_bin):
    print(f"\n=== {name} ===")
    print(f"{'Workload':<28} | {'AIRPL ms':>9} | {'CBQN ms':>9} | {'vs CBQN':>8} | chk")
    print("-" * 72)
    ratios = []
    wins = 0
    for title, asup, aexpr, csup, cexpr, achk, cchk, reps in BENCH:
        ams, aval = run_airpl(cmd_prefix, airpl_bin, asup, aexpr, achk, reps)
        cms, cval = run_cbqn(cmd_prefix, cbqn_bin, csup, cexpr, cchk, reps)
        r = cms / ams if ams > 0 else 0.0
        ratios.append(r)
        if r >= 1.0:
            wins += 1
        rel = abs(aval - cval) / max(1.0, abs(cval))
        ok = "OK" if rel < 1e-6 else f"DIFF({aval:.6g} vs {cval:.6g})"
        print(f"{title:<28} | {ams:9.3f} | {cms:9.3f} | {r:7.2f}x | {ok}")
    gm = math.exp(sum(math.log(max(x, 1e-9)) for x in ratios) / len(ratios))
    print("-" * 72)
    print(f"{'GEOMEAN':<28} | {'':>9} | {'':>9} | {gm:7.2f}x | wins={wins}/{len(BENCH)}")
    return gm, wins


def main():
    ap = argparse.ArgumentParser(description="Cross-arch AIRPL vs CBQN benchmark runner")
    ap.add_argument("--arch", choices=["x64", "a64", "rv64", "all"], default="x64")
    ap.add_argument("--airpl", default="./build/airpl", help="Native x64 airpl binary")
    ap.add_argument("--cbqn", default=os.path.expanduser("~/devel/CBQN/BQN"), help="Native x64 CBQN binary")
    ap.add_argument("--build-root", default="/tmp/cross-bench", help="Root holding build-a64/build-rv64 & cbqn-{a64,rv64}")
    ap.add_argument("--a64-sysroot", default="/usr/aarch64-linux-gnu")
    ap.add_argument("--rv64-sysroot", default="/usr/riscv64-linux-gnu")
    args = ap.parse_args()

    if args.arch in ("a64", "all"):
        bench_arch("AArch64 (qemu-aarch64, NEON Q-regs)",
                   ["qemu-aarch64", "-L", args.a64_sysroot],
                   os.path.join(args.build_root, "build-a64", "airpl"),
                   os.path.join(args.build_root, "cbqn-a64"))
    if args.arch in ("rv64", "all"):
        bench_arch("RV64 (qemu-riscv64)",
                   ["qemu-riscv64", "-L", args.rv64_sysroot],
                   os.path.join(args.build_root, "build-rv64", "airpl"),
                   os.path.join(args.build_root, "cbqn-rv64"))
    if args.arch in ("x64", "all"):
        bench_arch("x86-64 (native AVX-512F/AVX2)",
                   [], args.airpl, args.cbqn)


if __name__ == "__main__":
    main()
