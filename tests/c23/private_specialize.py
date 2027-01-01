"""Differential and structural checks for intra-TU constant specialization and
readonly internal scalar CirData folding."""
import os
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

SOURCE = r"""
#include <stdint.h>

/* Sub-pass A: TU-internal readonly scalar CirData (folded directly to imm). */
static const uint32_t kShift = 6u;
static const int32_t kBias = -17;
static const uint32_t kTable[4] = { 11u, 29u, 47u, 73u };

/* Negative controls for Sub-pass A: volatile const and mutable static. */
static const volatile uint32_t kVolShift = 3u;
static uint32_t gMutable = 5u;

uint32_t shift_fold(uint32_t x) {
    return (x >> kShift) + (uint32_t)kBias + kTable[2];
}

uint32_t data_neg_controls(uint32_t x, uint32_t bump) {
    gMutable += bump;
    return (x >> kVolShift) + gMutable;
}

/* Sub-pass B: all-callers private constant argument propagation. */
static uint32_t all_same_helper(uint32_t x, int mode) {
    uint32_t acc = x;
    if (mode == 7) {
        acc = (acc * 33u) ^ 0x55aa1234u;
    } else {
        acc = (acc * 99991u) + 1234567u;
    }
    return acc + (uint32_t)mode;
}

uint32_t call_all_same_a(uint32_t x) { return all_same_helper(x + 1u, 7); }
uint32_t call_all_same_b(uint32_t x) { return all_same_helper(x ^ 9u, 7); }

/* Sub-pass C: selective constant-argument cloning for distinct branch modes. */
static uint32_t multi_mode_worker(uint32_t x, uint32_t n, int mode) {
    uint32_t acc = x;
    for (uint32_t i = 0; i < n; i++) {
        switch (mode) {
        case 1:
            acc = (acc * 3u + i) ^ (acc >> 5);
            break;
        case 2:
            acc = (acc * 7u - i) ^ (acc >> 3);
            break;
        default:
            acc = (acc + i * 13u) ^ 0x13579bdfu;
            break;
        }
    }
    return acc;
}

uint32_t run_mode_1(uint32_t x, uint32_t n) { return multi_mode_worker(x, n, 1); }
uint32_t run_mode_2(uint32_t x, uint32_t n) { return multi_mode_worker(x, n, 2); }
uint32_t run_mode_dyn(uint32_t x, uint32_t n, int m) { return multi_mode_worker(x, n, m); }

/* Negative control for Sub-pass B/C: address-taken static function. */
static uint32_t addr_taken_helper(uint32_t x, int flag) {
    return flag ? (x * 5u + 1u) : (x * 11u + 3u);
}

typedef uint32_t (*HelperFn)(uint32_t, int);
HelperFn get_addr_taken(void) { return addr_taken_helper; }
uint32_t call_addr_taken_const(uint32_t x) { return addr_taken_helper(x, 1); }

/* Negative control: weak function (may be overridden by caller TU). */
__attribute__((weak)) uint32_t weak_worker(uint32_t x, int flag) {
    return flag ? x + 100u : x + 200u;
}
uint32_t call_weak_const(uint32_t x) { return weak_worker(x, 1); }
"""

CALLER = r"""
#include <stdint.h>
#include <stdio.h>

typedef uint32_t (*HelperFn)(uint32_t, int);
uint32_t shift_fold(uint32_t);
uint32_t data_neg_controls(uint32_t, uint32_t);
uint32_t call_all_same_a(uint32_t);
uint32_t call_all_same_b(uint32_t);
uint32_t run_mode_1(uint32_t, uint32_t);
uint32_t run_mode_2(uint32_t, uint32_t);
uint32_t run_mode_dyn(uint32_t, uint32_t, int);
HelperFn get_addr_taken(void);
uint32_t call_addr_taken_const(uint32_t);
uint32_t call_weak_const(uint32_t);

/* Override weak_worker to verify constant specialization never devirtualizes weak defs. */
uint32_t weak_worker(uint32_t x, int flag) {
    return flag ? (x ^ 0xdeadbeefu) : (x ^ 0x12345678u);
}

int main(void) {
    uint32_t h = 0x12345678u;
    HelperFn fn = get_addr_taken();
    for (uint32_t i = 0; i < 64; i++) {
        h ^= shift_fold(i * 193u + 7u);
        h = (h * 31u) ^ data_neg_controls(i * 97u, i & 3u);
        h = (h * 31u) ^ call_all_same_a(i);
        h = (h * 31u) ^ call_all_same_b(i);
        h = (h * 31u) ^ run_mode_1(i + 3u, (i & 7u) + 1u);
        h = (h * 31u) ^ run_mode_2(i + 5u, (i & 7u) + 1u);
        h = (h * 31u) ^ run_mode_dyn(i + 9u, (i & 7u) + 1u, (int)(i % 4u));
        h = (h * 31u) ^ fn(i + 11u, (int)(i & 1u));
        h = (h * 31u) ^ call_addr_taken_const(i + 13u);
        h = (h * 31u) ^ call_weak_const(i + 17u);
    }
    printf("%u\n", h);
    return 0;
}
"""


# Same initial FNV-1a bucket at all table capacities <= 256. The first
# callee participates in 4 distinct masks/tuples (2,*, or *,2, or 2,2 or
# 2,3). Identical values at different parameter positions must not match.
TUPLE_SOURCE = r"""
#include <stdint.h>
static uint32_t variant_hash_1(uint32_t x, uint32_t n, int mode, int twist) {
  for(uint32_t i=0;i<n;i++) {
    if(mode==2) x=(x*3u+i)^(x>>5); else x=(x*7u-i)^(x>>3);
    if(twist==2) x^=0x9e3779b9u; else x+=i*13u+(uint32_t)twist;
  }
  return x;
}
static uint32_t variant_hash_30(uint32_t x, uint32_t n, int mode) {
  for(uint32_t i=0;i<n;i++) {
    if(mode==2) x=(x*11u+i)^(x>>9); else x=(x*17u-i)^(x>>7);
  }
  return x;
}
uint32_t variant_a(uint32_t x,uint32_t n,int t){return variant_hash_1(x,n,2,t);}
uint32_t variant_b(uint32_t x,uint32_t n,int m){return variant_hash_1(x,n,m,2);}
uint32_t variant_c(uint32_t x,uint32_t n){return variant_hash_1(x,n,2,2);}
uint32_t variant_d(uint32_t x,uint32_t n){return variant_hash_1(x,n,2,3);}
uint32_t variant_dyn(uint32_t x,uint32_t n,int m,int t){return variant_hash_1(x,n,m,t);}
uint32_t collision_a(uint32_t x,uint32_t n){return variant_hash_30(x,n,2);}
uint32_t collision_b(uint32_t x,uint32_t n,int m){return variant_hash_30(x,n,m);}
"""

TUPLE_CALLER = r"""
#include <stdint.h>
#include <stdio.h>
uint32_t variant_a(uint32_t,uint32_t,int);
uint32_t variant_b(uint32_t,uint32_t,int);
uint32_t variant_c(uint32_t,uint32_t);
uint32_t variant_d(uint32_t,uint32_t);
uint32_t variant_dyn(uint32_t,uint32_t,int,int);
uint32_t collision_a(uint32_t,uint32_t);
uint32_t collision_b(uint32_t,uint32_t,int);
int main(void) {
  uint32_t h=1;
  for(uint32_t i=0;i<64;i++) {
    uint32_t n=i&7u;
    int a=(int)(i%7u)-2,b=(int)(i%5u)-1;
    h=h*33u+variant_a(i,n,b);
    h=h*33u+variant_b(i,n,a);
    h=h*33u+variant_c(i,n);
    h=h*33u+variant_d(i,n);
    h=h*33u+variant_dyn(i,n,a,b);
    h=h*33u+collision_a(i,n);
    h=h*33u+collision_b(i,n,a);
  }
  printf("%u\n",h);
  return 0;
}
"""

def check_tuples(aircc, host_cc, tmp, env):
    src, caller = tmp / "tuples.c", tmp / "tuple_driver.c"
    src.write_text(TUPLE_SOURCE)
    caller.write_text(TUPLE_CALLER)
    ref = tmp / "tuple_ref"
    sp.run([host_cc, "-O2", str(src), str(caller), "-o", str(ref)], check=True)
    expected = sp.check_output([str(ref)])
    for opt in ("-O3", "-O3-aggressive"):
        asm, obj, exe = tmp / "tuples.s", tmp / "tuples.o", tmp / "tuples"
        sp.run([aircc, opt, "-S", str(src), "-o", str(asm)], check=True, env=env)
        variants = set(re.findall(r"variant_hash_1__air_spec_[0-9]+", asm.read_text()))
        assert len(variants) == 4, (opt, variants)
        sp.run([aircc, opt, "-c", str(src), "-o", str(obj)], check=True, env=env)
        sp.run([host_cc, "-O2", str(obj), str(caller), "-o", str(exe)], check=True)
        assert sp.check_output([str(exe)]) == expected, opt


def main() -> int:
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        return 77
    aircc, host_cc = sys.argv[1], sys.argv[2]
    env = dict(os.environ)
    env["AIR_ALLOC_VERIFY"] = "1"
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        # Exercise the actual depth calculation against the interval oracle;
        # module-level output alone cannot expose every distinct block weight.
        fixture = pathlib.Path(__file__).resolve().with_name("private_specialize_depths.c")
        probe = tmp / "depths"
        sp.run([host_cc, "-std=gnu11", "-O2", "-I", str(fixture.parents[2] / "include"),
                str(fixture), "-o", str(probe)], check=True)
        sp.run([str(probe)], check=True)
        src = tmp / "unit.c"
        caller = tmp / "caller.c"
        src.write_text(SOURCE)
        caller.write_text(CALLER)

        ref_bin = tmp / "ref"
        sp.run([host_cc, "-O2", str(src), str(caller), "-o", str(ref_bin)], check=True)
        expected = sp.check_output([str(ref_bin)], text=True).strip()

        for opt in ("-O3", "-O3-aggressive"):
            asm = tmp / f"unit_{opt.strip('-')}.s"
            obj = tmp / f"unit_{opt.strip('-')}.o"
            binp = tmp / f"test_{opt.strip('-')}"
            sp.run([aircc, opt, "-S", str(src), "-o", str(asm)], check=True, env=env)
            asm_text = asm.read_text()

            # Sub-pass A: shift_fold must NOT reference kShift or kBias (both folded to imms).
            m = re.search(r'"?shift_fold"?:\n(.*?)(?:\n\.size\s+"?shift_fold"?|\Z)', asm_text, re.S)
            assert m, f"shift_fold missing in {opt} asm"
            body = m.group(1)
            for sym in ("kShift", "kBias"):
                assert sym not in body, f"{sym} not folded in shift_fold ({opt}):\n{body}"

            # Sub-pass C: multi_mode_worker specialized clones must exist and be called.
            assert "multi_mode_worker__air_spec_" in asm_text, (
                f"expected specialized clone of multi_mode_worker in {opt}"
            )
            # Negative control: address-taken helper must NOT be cloned.
            assert "addr_taken_helper__air_spec_" not in asm_text, (
                f"address-taken helper must not be cloned in {opt}"
            )

            sp.run([aircc, opt, "-c", str(src), "-o", str(obj)], check=True, env=env)
            dis = sp.check_output(["objdump", "-d", str(obj)], text=True)
            # Sub-pass B: all_same_helper dead branch constant 99991 (0x18697) must be eliminated.
            assert "18697" not in dis, f"dead constant 99991 (0x18697) survived in {opt}"
            sp.run([host_cc, "-O2", str(obj), str(caller), "-o", str(binp)], check=True)
            got = sp.check_output([str(binp)], text=True).strip()
            assert got == expected, f"mismatch under {opt}: got={got!r} expected={expected!r}"
        check_tuples(aircc, host_cc, tmp, env)
        # Negative direct-CIR operations are tested structurally, never executed.
        unit = pathlib.Path(__file__).with_name("readonly_index_facts.c")
        probe = tmp / "readonly-index-facts"
        sp.run([host_cc, "-std=gnu11", "-O2", "-I", str(unit.parents[2] / "include"),
                str(unit), "-o", str(probe)], check=True)
        sp.run([str(probe)], check=True)
        sp.run([sys.executable, "-B", str(unit.with_name("readonly_scalar_table.py")),
                aircc, host_cc], check=True, env=env)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
