"""Select typed native cross features, with historic binary compatibility.

New AIRcc ignores legacy activation-environment variables. Benchmarks may
compare a prior compiler which predates the switches; only that executable
gets old variables. Capability probes are cached and outside timed builds.
"""
from functools import lru_cache
import subprocess as sp


@lru_cache(maxsize=None)
def has_cross_switches(cc):
    p = sp.run([str(cc), '-###', '-O2', '--air-cross-ssa', '-x', 'c', '-c',
                '/dev/null', '-o', '/dev/null'], capture_output=True, text=True,
               timeout=10)
    return p.returncode == 0 and '--air-cross-ssa' in p.stdout + p.stderr


def cross_options(cc, flags, env, *, ssa=None, alloc=None, simd=None, loans=None):
    requests = [('ssa', 'AIR_CROSS_SSA', ssa),
                ('alloc', 'AIR_CROSS_SSA_ALLOC', alloc),
                ('simd', 'AIR_CROSS_SSA_SIMD', simd),
                ('loop-loans', 'AIR_CROSS_SSA_LOOP_LOANS', loans)]
    if all(value is None for _, _, value in requests):
        return
    typed = has_cross_switches(str(cc))
    for suffix, key, value in requests:
        env.pop(key, None)
        if value is None:
            continue
        if typed:
            flags.append(('--air-cross-' if value else '--no-air-cross-') + suffix)
        else:
            env[key] = '1' if value else '0'
