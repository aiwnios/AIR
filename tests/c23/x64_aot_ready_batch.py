#!/usr/bin/env python3
"""Native C23 ready-cohort ownership, IPRA ordering and output parity."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

SOURCE = r"""#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
typedef struct { uint64_t x,y; } pair;
volatile uint64_t counter=9;
_Thread_local uint64_t tls=13;
static __attribute__((noinline)) uint64_t base(uint64_t a) {
    for(unsigned i=0;i<11;++i){ a=(a+32u)^(a>>3); }
    return a;
}
static __attribute__((noinline)) uint64_t left(uint64_t a) { return base(a)+tls; }
static __attribute__((noinline)) uint64_t right(uint64_t a) { return base(a)^counter; }
static __attribute__((noinline)) uint64_t independent(uint64_t a) { return (a+1)*11; }
static __attribute__((noinline)) pair aggregate(uint64_t a) { return (pair){a,a^91}; }
static __attribute__((noinline)) uint64_t vararg(unsigned n,...) {
    va_list ap;va_start(ap,n);uint64_t v=0;
    for(unsigned i=0;i<n;++i)v+=va_arg(ap,uint64_t);
    va_end(ap);return v;
}
static __attribute__((noinline)) uint64_t withasm(uint64_t a) {
#ifdef READY_INLINE_ASM
    __asm__ volatile("" : "+r"(a) : : "memory");
#endif
    return a+15;
}
static __attribute__((noinline)) uint64_t finish(uint64_t a) {
    pair p=aggregate(a);return vararg(3,p.x,p.y,left(a)+right(a))+independent(a)+withasm(a);
}
int main(void) {
    uint64_t h=0;
    for(unsigned j=0;j<32768;++j){tls+=j%7;counter+=(j&3);h=h*31+finish(j*17u+9);}
    printf("%llu\n",(unsigned long long)h);
}
"""

def run(argv, env):
    r = subprocess.run(argv, env=env, capture_output=True, timeout=60, check=True)
    trace = [s for s in r.stderr.splitlines() if s.startswith(b"AIR_READY_BATCH ")]
    diag = [s for s in r.stderr.splitlines() if not s.startswith(b"AIR_READY_BATCH ")]
    return r.stdout, diag, trace


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--air", required=True)
    parser.add_argument("--ref", required=True)
    args = parser.parse_args()
    env = {k:v for k,v in os.environ.items()
           if not k.startswith(("AIR_C23_AOT_READY_BATCH", "AIR_IPRA_TRACE"))}
    env.update(LC_ALL="C", SOURCE_DATE_EPOCH="1700000000",
               AIR_CUDA_COPROC="0", AIR_IPRA_TRACE="1")
    cases = (
        ([], {}, True),
        (["-fasynchronous-unwind-tables", "-fPIC"], {}, True),
        (["-fno-asynchronous-unwind-tables", "-fPIE"], {}, True),
        ([], {"AIRCC_INTERNAL_AS":"0"}, True),
        ([], {"AIR_ALLOC_VERIFY":"1"}, True),
        (["-g"], {}, False),
        (["-fverbose-asm"], {}, False),
        (["-DREADY_INLINE_ASM=1"], {}, False),
    )
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        source = root / "batch.c"
        source.write_text(SOURCE)
        reference = root / "ref"
        run([args.ref, "-O2", str(source), "-o", str(reference)], env)
        expected = run([str(reference)], env)[0]
        for tier in ("-O2", "-O3"):
            for flags, settings, admitted in cases:
                for kind in ("-c", "-S"):
                    artifact = root / ("batch.o" if kind == "-c" else "batch.s")
                    argv = [args.air, tier, *flags, kind, str(source), "-o", str(artifact)]
                    plain = run(argv, dict(env, **settings, AIR_C23_AOT_READY_BATCH="0"))
                    old = artifact.read_bytes()
                    queued = run(argv, dict(env, **settings, AIR_C23_AOT_READY_BATCH="1",
                                            AIR_C23_AOT_READY_BATCH_TRACE="1"))
                    assert old == artifact.read_bytes(), (tier, flags, kind)
                    assert plain[:2] == queued[:2], (tier, flags, kind)
                    assert bool(queued[2]) == admitted, (tier, flags, queued[2])
                    if admitted and tier == "-O3":
                        assert b"AIR_READY_BATCH dependency=1" in queued[2], queued[2]
                    if kind == "-c":
                        exe = root / "test"
                        run([args.ref, str(artifact), "-o", str(exe)], env)
                        assert run([str(exe)], env)[0] == expected
        print("ready batch: 32 exact object/assembly comparisons, GCC runtime oracle passed")


if __name__ == "__main__":
    main()
