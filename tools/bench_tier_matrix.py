#!/usr/bin/env python3
"""Profile AIR JIT tiering & vectorization configurations on Aiwnios HolyC kernels.

Sweeps AIWN_AIR_VECTORIZE (off=-1, T1+T2=1, T2-only+live-PGO=2) and optional
AIR_WIDE_FLOW / AIR_CROSS_SSA knobs using `aiwnios -d -c -t <dir> <file.HC>`.

Example:
  python3 tools/bench_tier_matrix.py --aiwnios ./build-native/aiwnios --hc bench.HC
"""
import argparse
import os
import re
import subprocess
import tempfile
import time

DEFAULT_HC = r"""
F64 Saxpy(F64 *dst, F64 *x, F64 *y, I64 n) {
  I64 i;
  for (i = 0; i < n; i++) dst[i] = 2.5 * x[i] + y[i];
  return dst[n - 1];
}
I64 AddI64(I64 *dst, I64 *a, I64 *b, I64 n) {
  I64 i;
  for (i = 0; i < n; i++) dst[i] = a[i] + b[i];
  return dst[n - 1];
}
F64 Fma(F64 *dst, F64 *a, F64 *b, F64 *c, I64 n) {
  I64 i;
  for (i = 0; i < n; i++) dst[i] = a[i] * b[i] + c[i];
  return dst[n - 1];
}
U0 Main() {
  I64 n = 65536, reps = 200, r;
  F64 *x = MAlloc(n * 8), *y = MAlloc(n * 8), *z = MAlloc(n * 8), *d = MAlloc(n * 8);
  I64 *ia = MAlloc(n * 8), *ib = MAlloc(n * 8), *id = MAlloc(n * 8);
  I64 i;
  for (i = 0; i < n; i++) {
    x[i] = i * 0.25; y[i] = i * 0.5; z[i] = 1.0;
    ia[i] = i; ib[i] = i * 3;
  }
  F64 t0, s = 0.0; I64 si = 0;
  t0 = tS; for (r = 0; r < reps; r++) s += Saxpy(d, x, y, n);
  "SAXPY=%.2fms\n", (tS - t0) * 1000.0;
  t0 = tS; for (r = 0; r < reps; r++) si += AddI64(id, ia, ib, n);
  "ADDI64=%.2fms\n", (tS - t0) * 1000.0;
  t0 = tS; for (r = 0; r < reps; r++) s += Fma(d, x, y, z, n);
  "FMA=%.2fms\n", (tS - t0) * 1000.0;
  "CHK=%.0f,%lld\n", s, si;
}
Main;
"""

CONFIGS = [
    ("scalar (VEC=-1)",          {"AIWN_AIR_VECTORIZE": "-1"}),
    ("T1+T2 VPlan (VEC=1)",      {"AIWN_AIR_VECTORIZE": "1"}),
    ("T2-only+PGO (VEC=2, def)", {"AIWN_AIR_VECTORIZE": "2"}),
    ("T2+WIDE_FLOW",             {"AIWN_AIR_VECTORIZE": "2", "AIR_WIDE_FLOW": "1"}),
    ("T2+CROSS_SSA",             {"AIWN_AIR_VECTORIZE": "2", "AIR_CROSS_SSA": "1"}),
]


def run_cfg(aiwnios_bin, workdir, hc_path, label, env_extra):
    env = os.environ.copy()
    env.update(env_extra)
    t0 = time.monotonic()
    p = subprocess.run([aiwnios_bin, "-d", "-c", "-t", workdir, hc_path],
                       env=env, text=True, capture_output=True, timeout=120)
    wall = (time.monotonic() - t0) * 1000.0
    out = p.stdout + p.stderr
    vals = {k: m.group(1) for k in ("SAXPY", "ADDI64", "FMA")
            if (m := re.search(rf"{k}=([0-9.]+)ms", out))}
    print(f"{label:<26} | saxpy={vals.get('SAXPY','?'):>6}ms | add64={vals.get('ADDI64','?'):>6}ms | fma={vals.get('FMA','?'):>6}ms | wall={wall:6.0f}ms | rc={p.returncode}")


def main():
    ap = argparse.ArgumentParser(description="Profile AIR tier & vectorization matrix on Aiwnios")
    ap.add_argument("--aiwnios", required=True, help="Path to aiwnios binary")
    ap.add_argument("--hc", default=None, help="Optional custom .HC benchmark file")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="air-tier-matrix-") as td:
        hc = args.hc
        if not hc:
            hc = os.path.join(td, "bench_vec.HC")
            with open(hc, "w") as f:
                f.write(DEFAULT_HC)
        for label, extra in CONFIGS:
            run_cfg(args.aiwnios, td, hc, label, extra)


if __name__ == "__main__":
    main()
