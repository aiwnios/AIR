#!/usr/bin/env python3
"""End-to-end native C AOT PGO (-fprofile-generate -> run -> -fprofile-use).

Verifies:
  1. Multi-TU instrumentation, training, and AIPGO001 v2 profile emission.
  2. Exact fingerprint matching on -fprofile-use and automatic ICACHE_SWITCH
     activation on switched hot functions (respected by --no-air-icache-switch).
  3. Stale-source fingerprint rejection (modified function misses cleanly).
  4. Exact output parity with GCC across baseline, instrumented, and PGO-use.
"""
import json
import os
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path

aircc = Path(sys.argv[1]).resolve()
gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"

tu_vm = r"""
#include <stdint.h>

__attribute__((noinline))
uint64_t dispatch_vm(const uint8_t *code, int n, uint64_t acc) {
  for (int i = 0; i < n; i++) {
    switch (code[i]) {
    case 0: acc += 3; break;
    case 1: acc = (acc << 1) ^ 0x9e3779b9ULL; break;
    case 2: acc ^= (acc >> 3) + 17; break;
    case 3: acc *= 5; break;
    case 4: acc -= 11; break;
    case 5: acc = (acc ^ 0x55555555ULL) + i; break;
    case 6: acc += (uint64_t)(i * 7); break;
    case 7: acc ^= (uint64_t)(i * 13 + 1); break;
    default: acc += 1; break;
    }
  }
  return acc;
}
"""

tu_main = r"""
#include <stdint.h>
#include <stdio.h>

extern uint64_t dispatch_vm(const uint8_t *code, int n, uint64_t acc);

int main(void) {
  uint8_t prog[1024];
  for (int i = 0; i < 1024; i++) {
    /* Skew heavily toward cases 1 and 2 so PGO sees clear hot/cold switch arms. */
    prog[i] = (i % 16 == 0) ? (uint8_t)((i / 16) & 7) : (uint8_t)(1 + (i & 1));
  }
  uint64_t res = 1;
  for (int r = 0; r < 64; r++)
    res = dispatch_vm(prog, 1024, res + (uint64_t)r);
  printf("%016llx\n", (unsigned long long)res);
  return 0;
}
"""

def run(cmd, **kw):
    return sp.run([str(x) for x in cmd], check=True, capture_output=True, text=True, **kw)

with tempfile.TemporaryDirectory(prefix="air-native-pgo-") as tmp:
    d = Path(tmp)
    vm_c = d / "vm.c"
    main_c = d / "main.c"
    prof = d / "train.airpgo"
    vm_c.write_text(tu_vm)
    main_c.write_text(tu_main)

    # Oracle
    run([gcc, "-O2", vm_c, main_c, "-o", d / "ref"])
    expected = run([d / "ref"]).stdout

    # 1. Build instrumented multi-TU executable
    env_trace = {**os.environ, "AIR_PGO_TRACE": "1"}
    r_gen_vm = run([aircc, "-O3", f"-fprofile-generate={prof}", "-c", vm_c, "-o", d / "vm.gen.o"], env=env_trace)
    r_gen_main = run([aircc, "-O3", f"-fprofile-generate={prof}", "-c", main_c, "-o", d / "main.gen.o"], env=env_trace)
    assert "gen=1" in r_gen_vm.stderr, r_gen_vm.stderr
    assert "gen=1" in r_gen_main.stderr, r_gen_main.stderr
    run([aircc, "-O3", f"-fprofile-generate={prof}", d / "vm.gen.o", d / "main.gen.o", "-o", d / "train"])

    # 2. Run training binary and confirm profile file created + exact output
    train_out = run([d / "train"]).stdout
    assert train_out == expected, (train_out, expected)
    assert prof.exists() and prof.stat().st_size > 40, "AIPGO001 profile missing"
    assert prof.read_bytes()[:8] == b"AIPGO001"

    # 3. Build PGO-use binary and verify match + automatic ICACHE_SWITCH activation
    #    + structured AIR_OPT_REPORT JSONL output.
    opt_rep = d / "opt_report.jsonl"
    env_rep = {**env_trace, "AIR_OPT_REPORT": str(opt_rep)}
    r_use_vm = run([aircc, "-O3", f"-fprofile-use={prof}", "-c", vm_c, "-o", d / "vm.use.o"], env=env_rep)
    r_use_main = run([aircc, "-O3", f"-fprofile-use={prof}", "-c", main_c, "-o", d / "main.use.o"], env=env_trace)
    assert "matched=1 missed=0 icache_switch_auto=1" in r_use_vm.stderr, r_use_vm.stderr
    assert "matched=1 missed=0" in r_use_main.stderr, r_use_main.stderr
    rows = [json.loads(line) for line in opt_rep.read_text().splitlines() if line.strip()]
    vm_row = next(r for r in rows if r["fn"] == "dispatch_vm")
    assert vm_row["pgo_matched"] == 1 and vm_row["pgo_switch_auto"] == 1 and vm_row["pgo_entry"] > 0, vm_row

    # Explicit --no-air-icache-switch must override automatic PGO switch layout.
    r_no_sw = run([aircc, "-O3", f"-fprofile-use={prof}", "--no-air-icache-switch",
                   "-c", vm_c, "-o", d / "vm.nosw.o"], env=env_trace)
    assert "matched=1 missed=0 icache_switch_auto=0" in r_no_sw.stderr, r_no_sw.stderr

    r_no_icache = run([aircc, "-O3", f"-fprofile-use={prof}", "--no-air-icache-layout",
                       "-c", vm_c, "-o", d / "vm.noicache.o"], env=env_trace)
    assert "matched=1 missed=0 icache_switch_auto=0" in r_no_icache.stderr, r_no_icache.stderr
    run([aircc, "-O3", d / "vm.noicache.o", d / "main.use.o", "-o", d / "opt-noicache"])
    assert run([d / "opt-noicache"]).stdout == expected

    run([aircc, "-O3", d / "vm.use.o", d / "main.use.o", "-o", d / "opt"])
    opt_out = run([d / "opt"]).stdout
    assert opt_out == expected, (opt_out, expected)

    # 4. Stale-source check: changing a constant in dispatch_vm must miss fingerprint.
    vm_stale = d / "vm_stale.c"
    vm_stale.write_text(tu_vm.replace("acc += 3;", "acc += 99;"))
    r_stale = run([aircc, "-O3", f"-fprofile-use={prof}", "-c", vm_stale, "-o", d / "vm.stale.o"], env=env_trace)
    assert "matched=0 missed=1" in r_stale.stderr, r_stale.stderr

    print("air_c23_native_pgo: PASS", flush=True)
