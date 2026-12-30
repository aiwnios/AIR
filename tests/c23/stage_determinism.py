"""Verify stage0 vs stage1 determinism for FMA-free guard layout and evaluation order."""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

CC, GCC, INCLUDE_DIR = map(os.path.abspath, sys.argv[1:4])

DRIVER = r'''#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define AIR_X64_SORT_IMPLEMENT
#include "air/x64_icache_layout.h"

/* Build a multi-guard CFG resembling fe_attr_validate: a chain of 18 guards
 * where each guard branches to an unlikely cold call block that returns to the
 * next guard. FMA vs non-FMA weight accumulation previously flipped cold-block
 * ordering between GCC -O3 -march=native and AIRcc -O3 -march=native. */
int main(void) {
  AirFunction f;
  memset(&f, 0, sizeof f);
  const unsigned N = 18;
  /* Blocks: 0..N-1 are hot guards, N is exit, N+1..2N are cold stubs. */
  const unsigned nb = 2 * N + 1;
  AirBlock *blocks = (AirBlock *)calloc(nb, sizeof *blocks);
  AirValue *vals = (AirValue *)calloc(N * 4 + 4, sizeof *vals);
  AirCall *calls = (AirCall *)calloc(1, sizeof *calls);
  unsigned nv = 0;

  for (unsigned i = 0; i < N; i++) {
    unsigned start = nv;
    vals[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = i + 1};
    blocks[i] = (AirBlock){
      .start = start, .end = nv, .result = start,
      .target = N + 1 + i, .exit = AIR_JNZ, .flags = AIR_BLOCK_EXPLICIT_FALSE,
      .target_false = i + 1
    };
  }
  blocks[N] = (AirBlock){.start = nv, .end = nv, .exit = AIR_RET};
  for (unsigned i = 0; i < N; i++) {
    unsigned start = nv;
    vals[nv++] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .aux = 0};
    blocks[N + 1 + i] = (AirBlock){
      .start = start, .end = nv, .target = i + 1, .exit = AIR_JMP
    };
  }

  f.v = vals; f.nv = nv;
  f.block = blocks; f.nb = nb;
  f.calls = calls; f.ncalls = 1;
  f.is_aot = 1;

  unsigned *order = NULL;
  unsigned *sw_end = NULL;
  int ok = air_x64_guard_layout_build(&f, NULL, &order, &sw_end);
  printf("ok=%d:", ok);
  if (ok && order) {
    for (unsigned i = 0; i < nb; i++) printf(" %u", order[i]);
  }
  printf("\n");
  free(order); free(sw_end);
  free(blocks); free(vals); free(calls);
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="air-stage-det-") as td:
    d = Path(td)
    src = d / "driver.c"
    src.write_text(DRIVER)

    outs = {}
    configs = [
        ("gcc-fma", [GCC, "-O3", "-march=native", "-I", INCLUDE_DIR, src, "-o", d / "gcc_fma"]),
        ("gcc-nofma", [GCC, "-O3", "-march=native", "-ffp-contract=off", "-I", INCLUDE_DIR, src, "-o", d / "gcc_nofma"]),
        ("aircc-native", [CC, "-O3", "-march=native", "-I", INCLUDE_DIR, src, "-o", d / "aircc_native"]),
    ]
    for name, cmd in configs:
        sp.run(cmd, check=True)
        outs[name] = sp.check_output([cmd[-1]], text=True).strip()

    assert outs["gcc-fma"] == outs["gcc-nofma"], (
        f"GCC FMA vs no-FMA diverged:\n  fma  ={outs['gcc-fma']}\n  nofma={outs['gcc-nofma']}"
    )
    assert outs["gcc-fma"] == outs["aircc-native"], (
        f"GCC vs AIRcc guard layout diverged:\n  gcc  ={outs['gcc-fma']}\n  aircc={outs['aircc-native']}"
    )
    print(f"air_c23_stage_determinism: PASS ({outs['gcc-fma']})")
