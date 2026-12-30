"""Regression test for cir_spec_fold_fn() CFG pruning invalidating cached
CirSpecCalls site pointers and block indices before cir_spec_refresh()."""
import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

SOURCE = r"""
#include <stdint.h>

static uint32_t __attribute__((noinline)) leaf_worker(uint32_t x, int tag, uint32_t n) {
    uint32_t acc = x;
    for (uint32_t i = 0; i < n; i++) {
        if (tag == 42) {
            acc = (acc * 17u + i) ^ (acc >> 3);
        } else {
            acc = (acc * 0x18697u) + 0x54321u;
        }
    }
    return acc + (uint32_t)tag;
}

static uint32_t __attribute__((noinline)) mid_dispatch(uint32_t x, int mode, uint32_t n) {
    uint32_t r = x ^ 0x1357u;
    if (mode == 0) {
        /* Dead branch once Sub-pass B propagates mode==1; cir_spec_prune_cfg()
         * frees this block and merges the surviving branch blocks, invalidating
         * raw CirInst* site pointers and block indices cached in calls[fi]. */
        r ^= leaf_worker(r + 1u, 999, n + 1u);
        r += leaf_worker(r + 3u, 777, n + 2u);
    } else if (mode == 1) {
        r ^= leaf_worker(r + 5u, 42, n);
        r += leaf_worker(r + 7u, 42, n + 1u);
    } else {
        r ^= leaf_worker(r + 9u, 123, n + 3u);
    }
    return r;
}

uint32_t entry_a(uint32_t x, uint32_t n) { return mid_dispatch(x + 1u, 1, n); }
uint32_t entry_b(uint32_t x, uint32_t n) { return mid_dispatch(x ^ 11u, 1, n + 1u); }
"""

CALLER = r"""
#include <stdint.h>
#include <stdio.h>

uint32_t entry_a(uint32_t, uint32_t);
uint32_t entry_b(uint32_t, uint32_t);

int main(void) {
    uint32_t h = 0x9e3779b9u;
    for (uint32_t i = 0; i < 64; i++) {
        h = (h * 33u) ^ entry_a(i * 19u + 3u, (i & 7u) + 1u);
        h = (h * 33u) ^ entry_b(i * 29u + 5u, (i & 5u) + 1u);
    }
    printf("%u\n", h);
    return 0;
}
"""


def main() -> int:
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        return 77
    aircc, host_cc = sys.argv[1], sys.argv[2]
    env = dict(os.environ)
    env["AIR_ALLOC_VERIFY"] = "1"
    env["MALLOC_PERTURB_"] = "170"
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        src = tmp / "unit.c"
        caller = tmp / "caller.c"
        src.write_text(SOURCE)
        caller.write_text(CALLER)

        ref_bin = tmp / "ref"
        sp.run([host_cc, "-O2", str(src), str(caller), "-o", str(ref_bin)], check=True)
        expected = sp.check_output([str(ref_bin)], text=True).strip()

        for opt in ("-O3", "-O3-aggressive"):
            obj = tmp / f"unit_{opt.strip('-')}.o"
            binp = tmp / f"test_{opt.strip('-')}"
            sp.run([aircc, opt, "-c", str(src), "-o", str(obj)], check=True, env=env)
            dis = sp.check_output(["objdump", "-d", str(obj)], text=True)
            # Once dead calls in mid_dispatch are pruned and calls[fi] is rescanned,
            # round 2 propagates tag==42 into leaf_worker and eliminates 0x18697.
            assert "18697" not in dis, f"dead leaf_worker branch survived in {opt}"
            sp.run([host_cc, "-O2", str(obj), str(caller), "-o", str(binp)], check=True)
            got = sp.check_output([str(binp)], text=True).strip()
            assert got == expected, f"{opt}: expected {expected}, got {got}"
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
