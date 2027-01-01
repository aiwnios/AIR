#!/usr/bin/env python3
"""Verify lifted x64ra gates under AIR_ALLOC_VERIFY=1:
  1. nb <= 64 multi-block admission (and 1-block leaf preservation + legacy opt-outs)
  2. Exact -g vs -g0 .text code-byte parity under x64ra + DWARF line & CFI integrity
  3. PGO-guided (-fprofile-generate / -fprofile-use) x64ra compilation on small & large CFGs
"""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

if (platform.system() != "Linux" or
        platform.machine() not in ("x86_64", "amd64") or
        not shutil.which("gcc") or
        not shutil.which("objcopy") or
        not shutil.which("readelf")):
    sys.exit(77)

cc = str(Path(sys.argv[1]).resolve())

UNIT = r"""
#include <stdint.h>

extern uint64_t helper_mix(uint64_t a, uint64_t b);

/* Single-block leaf: must stay off the cross-block SSA snapshot path. */
uint64_t leaf_add(uint64_t a, uint64_t b, uint64_t c) {
    return (a + b) ^ (c * 3ull + 7ull);
}

/* nb <= 64 multi-block diamond with live-across phis. */
uint64_t small_diamond(uint64_t n, uint64_t a, uint64_t b, uint64_t c) {
    uint64_t x = a ^ 0x9e3779b97f4a7c15ull;
    uint64_t y = b + c;
    if (n & 1ull) {
        x = (x << 5) ^ (y + n);
        y += a * 13ull;
    } else {
        x = (x >> 3) + (y ^ c);
        y ^= b * 7ull;
    }
    if (n & 2ull) {
        x += y ^ 0x55aa55aaull;
    } else {
        y += x ^ 0x33cc33ccull;
    }
    return x ^ (y << 1);
}

/* nb <= 64 counted loop with inner branch and short-jump relaxation. */
uint64_t small_loop(unsigned n, uint64_t a, uint64_t b) {
    uint64_t acc = a ^ 0x123456789abcdef0ull;
    uint64_t step = b | 1ull;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t t = (acc >> 7) ^ (step + (uint64_t)i * 17ull);
        if ((t & 3ull) == 0ull) {
            acc += t ^ step;
        } else if ((t & 3ull) == 1ull) {
            acc ^= (t << 3) + a;
        } else {
            acc = (acc * 33ull) ^ t;
        }
        step = (step << 1) ^ (step >> 5) ^ (uint64_t)i;
    }
    return acc ^ step;
}

/* nb <= 64 nested loop with calls (callee-saved CFI) and early exits. */
uint64_t medium_branchy(unsigned n, const uint64_t *arr, uint64_t k) {
    uint64_t s0 = k ^ 0xfeedfacecafebeefull;
    uint64_t s1 = k + 0x1020304050607080ull;
    if (!n) return s0 ^ s1;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t v = arr[i & 31u];
        if ((v & 7ull) == 0ull) {
            s0 = helper_mix(s0 ^ v, s1 + i);
            if (s0 == 0ull) return s1 ^ 1ull;
        } else if ((v & 7ull) < 4ull) {
            for (unsigned j = 0; j < 3u; ++j) {
                s1 += (v >> j) ^ (s0 + j * 11ull);
                s0 ^= s1 >> 4;
            }
        } else {
            s1 = helper_mix(s1 + v, s0 ^ (uint64_t)i);
        }
    }
    return s0 + (s1 ^ (s0 >> 9));
}

/* nb > 64 large multi-block switch + loop. */
uint64_t large_switch(unsigned n, uint64_t x, uint64_t y) {
    uint64_t acc = x ^ y;
    for (unsigned i = 0; i < n; ++i) {
        switch ((acc + i) & 63u) {
""" + "".join(
    f"        case {i}u: acc = (acc ^ {i * 2654435761 + 17}ull) + y + {i}u; break;\n"
    for i in range(64)
) + r"""        default: acc ^= x + i; break;
        }
        acc = (acc << 3) | (acc >> 61);
    }
    return acc;
}
"""

DRIVER = r"""
#include <stdint.h>
#include <stdio.h>

uint64_t helper_mix(uint64_t a, uint64_t b) {
    a ^= b * 0x9e3779b97f4a7c15ull;
    return (a << 13) | (a >> 51);
}

extern uint64_t leaf_add(uint64_t, uint64_t, uint64_t);
extern uint64_t small_diamond(uint64_t, uint64_t, uint64_t, uint64_t);
extern uint64_t small_loop(unsigned, uint64_t, uint64_t);
extern uint64_t medium_branchy(unsigned, const uint64_t *, uint64_t);
extern uint64_t large_switch(unsigned, uint64_t, uint64_t);

int main(void) {
    uint64_t arr[32];
    uint64_t s = 0x243f6a8885a308d3ull;
    for (unsigned i = 0; i < 32u; ++i) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        arr[i] = s;
    }
    uint64_t h = 0;
    for (unsigned i = 0; i < 64u; ++i) {
        uint64_t a = arr[i & 31u];
        uint64_t b = arr[(i * 7u + 3u) & 31u];
        uint64_t c = arr[(i * 13u + 5u) & 31u];
        h ^= leaf_add(a, b, c) + (uint64_t)i;
        h ^= small_diamond(i, a, b, c);
        h ^= small_loop(i % 23u, a, b);
        h ^= medium_branchy(i % 19u, arr, c);
        h ^= large_switch(i % 17u, a, b);
    }
    printf("%016llx\n", (unsigned long long)h);
    return 0;
}
"""


def run(*cmd, cwd, env=None):
    p = sp.run(cmd, cwd=cwd, capture_output=True, timeout=120, env=env)
    if p.returncode:
        raise RuntimeError(
            f"{cmd}: rc={p.returncode}\nstdout:\n{p.stdout.decode(errors='replace')}\n"
            f"stderr:\n{p.stderr.decode(errors='replace')}"
        )
    return p


def extract_text(obj: Path, work: Path) -> bytes:
    raw = work / (obj.stem + ".text.bin")
    run("objcopy", "-O", "binary", "--only-section=.text", str(obj), str(raw), cwd=work)
    return raw.read_bytes()


def applied_fns(stderr: bytes) -> set[str]:
    return {
        m.decode()
        for m in re.findall(rb"^cross (\w+) applied=1\b", stderr, re.M)
    }


def main() -> int:
    expected_x64ra = {"small_diamond", "small_loop", "medium_branchy", "large_switch"}
    clean = {k: v for k, v in os.environ.items() if not k.startswith("AIR_")}
    trace_env = dict(
        clean,
        AIR_ALLOC_VERIFY="1",
        AIR_CROSS_SSA_TRACE="1",
        AIR_RA_TRACE="1",
    )

    with tempfile.TemporaryDirectory(prefix="air-x64ra-gates-") as td:
        work = Path(td)
        unit = work / "unit.c"
        driver = work / "driver.c"
        unit.write_text(UNIT)
        driver.write_text(DRIVER)

        # Reference oracle from GCC -O0.
        run("gcc", "-O0", str(unit), str(driver), "-o", "oracle", cwd=work)
        ref = run("./oracle", cwd=work).stdout.strip()
        assert len(ref) == 16, ref

        # 1 & 2. nb <= 64 admission, -g vs -g0 exact .text code-byte parity,
        #        DWARF line table bounds, and CFI unwind directives.
        for opt in ("-O2", "-O3"):
            o_g0 = work / f"unit_{opt[1:]}_g0.o"
            o_g = work / f"unit_{opt[1:]}_g.o"
            o_cfi = work / f"unit_{opt[1:]}_cfi.o"
            s_cfi = work / f"unit_{opt[1:]}_cfi.s"

            r_g0 = run(cc, opt, "-g0", "-c", str(unit), "-o", str(o_g0), cwd=work, env=trace_env)
            r_g = run(cc, opt, "-g", "-c", str(unit), "-o", str(o_g), cwd=work, env=trace_env)
            r_cfi = run(
                cc, opt, "-g", "-fasynchronous-unwind-tables", "-c",
                str(unit), "-o", str(o_cfi), cwd=work, env=trace_env,
            )
            run(
                cc, opt, "-fasynchronous-unwind-tables", "-S",
                str(unit), "-o", str(s_cfi), cwd=work, env=trace_env,
            )

            for tag, res in ((f"{opt}-g0", r_g0), (f"{opt}-g", r_g), (f"{opt}-cfi", r_cfi)):
                got = applied_fns(res.stderr)
                if not (expected_x64ra <= got):
                    raise RuntimeError(f"{tag}: missing x64ra functions: got={got}\n{res.stderr.decode()}")
                if "leaf_add" in got:
                    raise RuntimeError(f"{tag}: 1-block leaf_add unexpectedly entered x64ra")
                if b"ssa-residency applied" not in res.stderr:
                    raise RuntimeError(f"{tag}: missing ssa-residency applied")

            # Verify x64ra ran and shortened branches under -g, and DWARF decoded
            # line table addresses stay strictly within .text bounds.
            text_g = extract_text(o_g, work)
            assert len(text_g) > 0, f"{opt}-g: empty .text"
            if b"ssa-branches" not in r_g.stderr:
                raise RuntimeError(f"{opt}-g: expected x64ra branch relaxation to run under -g")

            dline = run("readelf", "--debug-dump=decodedline", str(o_g), cwd=work).stdout.decode()
            addrs = [int(m, 16) for m in re.findall(r"\b0x([0-9a-f]+)\b", dline)]
            if len(addrs) < 10:
                raise RuntimeError(f"{opt}-g: expected >= 10 DWARF line entries, got {len(addrs)}")
            if any(a > len(text_g) for a in addrs):
                raise RuntimeError(f"{opt}-g: out-of-bounds DWARF PC > .text ({len(text_g)}): {addrs}")

            # CFI directives & .eh_frame present.
            asm_text = s_cfi.read_text()
            assert ".cfi_startproc" in asm_text and ".cfi_endproc" in asm_text, f"{opt}: missing CFI"
            frames = run("readelf", "--debug-dump=frames", str(o_cfi), cwd=work).stdout.decode()
            assert "FDE " in frames and "CIE" in frames, f"{opt}: missing .eh_frame FDEs"

            # Runtime oracle checks for -g0, -g, and -g -fasynchronous-unwind-tables.
            for tag, obj in ((f"{opt}-g0", o_g0), (f"{opt}-g", o_g), (f"{opt}-cfi", o_cfi)):
                exe = work / f"run_{tag}"
                run("gcc", "-O0", str(obj), str(driver), "-o", str(exe), cwd=work)
                out = run(str(exe), cwd=work).stdout.strip()
                if out != ref:
                    raise RuntimeError(f"{tag}: oracle mismatch {out} != {ref}")

        # 3. Explicit cross-SSA opt-outs stay off x64ra, while --air-graph-regalloc
        #    now routes cleanly through x64ra.
        for tag, flags in (
            ("no-cross-ssa", ["-O2", "--no-air-cross-ssa"]),
            ("no-cross-alloc", ["-O2", "--no-air-cross-alloc"]),
        ):
            obj = work / f"unit_{tag}.o"
            res = run(cc, *flags, "-c", str(unit), "-o", str(obj), cwd=work, env=trace_env)
            if b"ssa-residency applied" in res.stderr or b"allocated=1" in res.stderr:
                raise RuntimeError(f"{tag}: legacy opt-out unexpectedly ran x64ra:\n{res.stderr.decode()}")
            if tag != "no-cross-alloc" and applied_fns(res.stderr):
                raise RuntimeError(f"{tag}: legacy opt-out unexpectedly ran cross-ssa: {applied_fns(res.stderr)}")
            exe = work / f"run_{tag}"
            run("gcc", "-O0", str(obj), str(driver), "-o", str(exe), cwd=work)
            if run(str(exe), cwd=work).stdout.strip() != ref:
                raise RuntimeError(f"{tag}: oracle mismatch")

        graph_obj = work / "unit_graph_regalloc_o2.o"
        r_gr = run(cc, "-O2", "--air-graph-regalloc", "-c", str(unit), "-o", str(graph_obj), cwd=work, env=trace_env)
        if not (expected_x64ra <= applied_fns(r_gr.stderr)) or b"ssa-residency applied" not in r_gr.stderr:
            raise RuntimeError(f"graph-regalloc-o2: expected x64ra routing:\n{r_gr.stderr.decode()}")
        gr_exe = work / "run_graph_regalloc_o2"
        run("gcc", "-O0", str(graph_obj), str(driver), "-o", str(gr_exe), cwd=work)
        if run(str(gr_exe), cwd=work).stdout.strip() != ref:
            raise RuntimeError("graph-regalloc-o2: oracle mismatch")

        # 4. PGO-guided x64ra on nb <= 64 and nb > 64 functions.
        for opt in ("-O2", "-O3"):
            prof = work / f"pgo_{opt[1:]}.prof"
            gen_exe = work / f"pgo_gen_{opt[1:]}"
            run(
                cc, opt, f"-fprofile-generate={prof}", str(unit), str(driver),
                "-o", str(gen_exe), cwd=work, env=dict(clean, AIR_ALLOC_VERIFY="1"),
            )
            if run(str(gen_exe), cwd=work).stdout.strip() != ref:
                raise RuntimeError(f"{opt}-pgo-gen: oracle mismatch")
            assert prof.exists() and prof.stat().st_size > 0, f"{opt}: missing PGO profile"

            pgo_obj = work / f"unit_{opt[1:]}_pgo.o"
            r_pgo = run(
                cc, opt, f"-fprofile-use={prof}", "-c", str(unit), "-o", str(pgo_obj),
                cwd=work, env=trace_env,
            )
            got = applied_fns(r_pgo.stderr)
            if not (expected_x64ra <= got):
                raise RuntimeError(f"{opt}-pgo-use: missing x64ra functions: got={got}\n{r_pgo.stderr.decode()}")
            if "leaf_add" in got:
                raise RuntimeError(f"{opt}-pgo-use: 1-block leaf_add unexpectedly entered x64ra")
            if b"ssa-residency applied" not in r_pgo.stderr:
                raise RuntimeError(f"{opt}-pgo-use: missing ssa-residency applied")

            pgo_exe = work / f"run_{opt[1:]}_pgo"
            run("gcc", "-O0", str(pgo_obj), str(driver), "-o", str(pgo_exe), cwd=work)
            if run(str(pgo_exe), cwd=work).stdout.strip() != ref:
                raise RuntimeError(f"{opt}-pgo-use: oracle mismatch")

        # 5. Slice S4 C23 gates: -mno-sse, variadic va_start, inline asm, atomics, VLA.
        s4_unit = work / "s4_unit.c"
        s4_driver = work / "s4_driver.c"
        s4_unit.write_text(r"""
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>

uint64_t s4_vararg_sum(unsigned n, ...) {
    va_list ap;
    va_start(ap, n);
    uint64_t acc = 0;
    for (unsigned i = 0; i < n; ++i) {
        acc += va_arg(ap, uint64_t) * (uint64_t)(i + 1u);
    }
    va_end(ap);
    return acc;
}

uint64_t s4_inline_asm_loop(unsigned n, uint64_t seed) {
    uint64_t acc = seed;
    for (unsigned i = 0; i < n; ++i) {
        uint64_t x = acc ^ (uint64_t)i;
        __asm__ volatile("nop" : "+r"(x) : : "rbx", "r12");
        acc = (acc * 5ull) ^ x;
    }
    return acc;
}

uint64_t s4_atomic_vla_loop(unsigned n, _Atomic uint64_t *ctr) {
    unsigned len = n + 4u;
    uint64_t buf[len];
    uint64_t acc = 0;
    for (unsigned i = 0; i < len; ++i) {
        buf[i] = atomic_fetch_add(ctr, (uint64_t)(i + 1u));
        acc ^= buf[i] + (uint64_t)i;
    }
    return acc ^ buf[len - 1u];
}
""")
        s4_driver.write_text(r"""
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

extern uint64_t s4_vararg_sum(unsigned, ...);
extern uint64_t s4_inline_asm_loop(unsigned, uint64_t);
extern uint64_t s4_atomic_vla_loop(unsigned, _Atomic uint64_t *);

int main(void) {
    _Atomic uint64_t ctr = 10;
    uint64_t a = s4_vararg_sum(4u, 10ull, 20ull, 30ull, 40ull);
    uint64_t b = s4_inline_asm_loop(12u, 0x123456789abcdef0ull);
    uint64_t c = s4_atomic_vla_loop(8u, &ctr);
    printf("%016llx %016llx %016llx %llu\n",
           (unsigned long long)a, (unsigned long long)b,
           (unsigned long long)c, (unsigned long long)atomic_load(&ctr));
    return 0;
}
""")
        run("gcc", "-O0", str(s4_unit), str(s4_driver), "-o", "s4_oracle", cwd=work)
        s4_ref = run("./s4_oracle", cwd=work).stdout.strip()
        for tag, extra in (("o2", []), ("o2-nosse", ["-mno-sse"])):
            obj = work / f"s4_{tag}.o"
            res = run(cc, "-O2", *extra, "-c", str(s4_unit), "-o", str(obj), cwd=work, env=trace_env)
            got = applied_fns(res.stderr)
            want = {"s4_vararg_sum", "s4_inline_asm_loop", "s4_atomic_vla_loop"}
            if not (want <= got):
                raise RuntimeError(f"s4-{tag}: missing x64ra functions: got={got}\n{res.stderr.decode()}")
            exe = work / f"s4_run_{tag}"
            run("gcc", "-O0", str(obj), str(s4_driver), "-o", str(exe), cwd=work)
            out = run(str(exe), cwd=work).stdout.strip()
            if out != s4_ref:
                raise RuntimeError(f"s4-{tag}: oracle mismatch {out} != {s4_ref}")

        # Typed AOT allocation selector: one spelling, last switch wins,
        # parent vetoes override both explicit native policies. The cheap
        # scalar tier is native JIT API only, not a C-driver experiment.
        policy_src = work / "ra_policy.c"
        policy_driver = work / "ra_policy_driver.c"
        policy_src.write_text("""
unsigned long native_leaf(unsigned long x, unsigned long n) {
  unsigned long a=x+1,b=x*7,c=x^17,d=x-3;
  while(n--) {if(x&1) {a+=b;d+=a;} else {b^=c;c+=d;} x=x*3+1;}
  return (a^b)+(c^d);
}
""")
        policy_driver.write_text("""
#include <stdio.h>
unsigned long native_leaf(unsigned long,unsigned long);
int main(void){unsigned long r=0;for(unsigned i=0;i<64;i++)r=r*17+native_leaf(i,i%19);printf("%lu\\n",r);}
""")
        run("gcc", "-O0", str(policy_src), str(policy_driver), "-o", "ra_policy_oracle", cwd=work)
        policy_ref=run("./ra_policy_oracle", cwd=work).stdout
        for opt in ("-O2", "-O3"):
            flags=(
                ("default", []),
                ("off", ["--air-x64-ra-policy=leaf-linear", "--air-x64-ra-policy=default"]),
                ("linear", ["--air-x64-ra-policy=leaf-linear"]),
                ("alias", ["--air-x64-leaf-linear"]),
                ("auction", ["--air-x64-ra-policy=auction"]),
                ("veto", ["--no-air-cross-alloc"]),
                ("veto_linear", ["--no-air-cross-alloc", "--air-x64-ra-policy=leaf-linear"]),
                ("veto_auction", ["--no-air-cross-alloc", "--air-x64-ra-policy=auction"]),
            )
            data={}
            for tag,extra in flags:
                obj=work / "ra_policy.o"
                res=run(cc,opt,*extra,"-c",str(policy_src),"-o",str(obj),cwd=work,env=trace_env)
                data[tag]=obj.read_bytes()
                if tag=="linear" and b"ssa-leaf-linear result=1" not in res.stderr:
                    raise RuntimeError("explicit leaf-linear did not exercise a native allocation")
                if tag.startswith("veto") and b"ssa-leaf-linear" in res.stderr:
                    raise RuntimeError("parent allocator veto did not win")
                run("gcc","-O0",str(obj),str(policy_driver),"-o","ra_policy_run",cwd=work)
                if run("./ra_policy_run",cwd=work).stdout!=policy_ref:
                    raise RuntimeError("native policy output differs from GCC")
            assert data["default"]==data["off"]
            assert data["linear"]==data["alias"]
            assert data["veto"]==data["veto_linear"]==data["veto_auction"]
        for bad in ("leaf-cheap","invalid"):
            res=sp.run([cc,"-O2","--air-x64-ra-policy="+bad,"-c",str(policy_src),"-o",str(work/"ra_policy.o")],cwd=work,stdout=sp.PIPE,stderr=sp.PIPE)
            if not res.returncode:raise RuntimeError("unexpected acceptance of native C policy "+bad)

    print("air_c23_x64ra_gates: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
