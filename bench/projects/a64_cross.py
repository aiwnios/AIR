"""Paired AArch64 AIRcc builds. QEMU is a correctness oracle only."""
import argparse
import csv
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

from run import CASES, positive, sha256, source_pin
from native_cross_policy import cross_options


def run(*cmd, **kwargs):
    return sp.run(cmd, check=True, capture_output=True, text=True, **kwargs)


def metrics(obj):
    sections = run('aarch64-linux-gnu-size', '-A', obj).stdout
    text = next(int(s.split()[1]) for s in sections.splitlines() if s.startswith('.text '))
    asm = run('aarch64-linux-gnu-objdump', '-d', obj).stdout
    frames = sum(bool(re.search(r'\[(?:sp|x29)(?:,|\])', s)) for s in asm.splitlines())
    return text, frames


def build(cc, flags, src, obj, mode, trace=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith('AIR_')}
    flags = list(flags)
    cross_options(cc, flags, env, ssa=True, alloc=mode == 'on', simd=True)
    if trace:
        env['AIR_CROSS_SSA_TRACE'] = '1'
    timing = obj.with_suffix('.time')
    # resource.getrusage(RUSAGE_CHILDREN) has a cumulative peak. Use GNU
    # time for per-child RSS and wait4 for sub-centisecond CPU resolution.
    import time
    start = time.monotonic()
    with sp.Popen(['/usr/bin/time', '-f', '%M', '-o', timing, cc,
                   '--target=aarch64-linux-gnu', *flags, '-c', src, '-o', obj],
                  env=env, stderr=sp.PIPE, text=True) as proc:
        log = proc.stderr.read()
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode:
            raise RuntimeError(log)
    wall = time.monotonic() - start
    cpu = usage.ru_utime + usage.ru_stime
    return (round(cpu * 1000, 3), round(wall * 1000, 3), int(timing.read_text())), log


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('baseline', 'candidate', 'source-root'):
        parser.add_argument('--' + key, type=Path, required=True)
    parser.add_argument('--cpu', type=int, required=True)
    parser.add_argument('--rounds', type=positive, default=6)
    parser.add_argument('--include', default='/usr/aarch64-linux-gnu/include')
    args = parser.parse_args()
    os.sched_setaffinity(0, {args.cpu})
    root = args.source_root
    modes = ['base', 'off', 'on']
    writer = csv.writer(sys.stdout, lineterminator='\n')
    writer.writerow('project level round mode cpu_ms wall_ms rss_kib text frames sha256 output'.split())
    for project, path, define in [('zlib', 'adler32.c', None), ('cjson', 'cJSON.c', 'JSON'),
                                  ('lz4', 'lib/lz4.c', 'LZ4')]:
        source_pin(root / project, project)
        src = root / project / path
        with tempfile.TemporaryDirectory() as work:
            tmp = Path(work)
            driver = tmp / 'main.o'
            gcc = 'aarch64-linux-gnu-gcc'
            run(gcc, '-O2', '-I' + str(src.parent), '-c', '-o', driver,
                *(['-DB_' + define, CASES / 'bench.c'] if define else [CASES / 'a64_adler.c']))

            def check(obj):
                exe = tmp / 'run'
                run(gcc, '-static', driver, obj, '-lm', '-o', exe)
                return run('qemu-aarch64', exe, '1', timeout=120).stdout.strip()

            for level in ('-O2', '-O3'):
                flags = [level, '-I' + args.include]
                run(gcc, *flags, '-c', src, '-o', tmp / 'gcc.o')
                oracle = check(tmp / 'gcc.o')
                data = {}
                for i in range(-1, args.rounds):
                    first = i % len(modes)
                    for mode in modes[first:] + modes[:first]:
                        obj = tmp / (mode + '.o')
                        cc = args.baseline if mode == 'base' else args.candidate
                        times, log = build(cc, flags, src, obj, mode, i < 0 and mode == 'on')
                        digest = sha256(obj)
                        if i < 0:
                            if mode == 'on':
                                lines = [s for s in log.splitlines() if s.startswith('cross-a64 ')]
                                print(project, level, len(lines), *lines, sep='\n', file=sys.stderr)
                            assert check(obj) == oracle
                            data[mode] = (*metrics(obj), digest)
                        else:
                            assert digest == data[mode][-1]
                            writer.writerow([project, level, i, mode, *times, *data[mode], oracle])
                    assert data['base'] == data['off']
                sys.stdout.flush()


if __name__ == '__main__':
    main()
