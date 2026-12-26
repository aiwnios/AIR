"""Paired Linux AIRcc allocator measurements on the pinned project workloads."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from run import CASES, PROJECTS, WORK, matches, positive, project_specs, sha256, source_pin
from wide_flow import workload
from native_cross_policy import cross_options


def build(path, cc, mode, level, spec, trace=False, simd_march=None, support=()):
    define, inc, files, extra = spec
    env = {k: v for k, v in os.environ.items() if not k.startswith('AIR_')}
    report = path / 'report'
    flags = ['-std=gnu11', level, '-D_GNU_SOURCE', '-I' + str(inc)]
    if mode == 'gcc':
        # GCC's system headers require its real compiler version.
        flags.extend(flag for flag in extra if flag != '-U__GNUC__')
        flags.append('-ffp-contract=off')
    else:
        flags.extend(extra)
        env['AIR_OPT_REPORT'] = str(report)
        flags.extend(['--air-dom-gvn', '--air-simple-pre', '--air-licm'])
        simd = None
        if simd_march:
            flags.append('-march=' + simd_march)
            simd = mode == 'native'
            if mode == 'scalar':
                mode = 'prior'
        if trace and mode == 'native':
            env['AIR_CROSS_SSA_TRACE'] = '1'
            if simd_march:
                env['AIR_CV_TRACE'] = '1'
        cross_options(cc, flags, env,
                      ssa=True if mode in ('legacy', 'cross', 'native', 'prior') else None,
                      alloc=mode in ('native', 'prior') if mode in ('off', 'legacy', 'native', 'prior') else None,
                      simd=simd)
    objs = []
    wall = cpu = peak = 0
    for i, src in enumerate(files + ([CASES / 'bench.c'] if define else [])):
        obj = path / f'{i}.o'
        defs = ['-DB_' + define] if src == CASES / 'bench.c' else []
        # GNU time starts a small process before exec. Direct wait4 on
        # AIRcc would include the Python parent's pre-exec RSS high-water
        # mark, which can swamp the compiler after large disassemblies.
        rss = path / 'rss'
        start = time.monotonic()
        with subprocess.Popen(['/usr/bin/time', '-f', '%M', '-o', rss,
                               cc, *flags, *defs, '-c', src, '-o', obj], env=env) as proc:
            _, status, usage = os.wait4(proc.pid, 0)
            proc.returncode = os.waitstatus_to_exitcode(status)
            if proc.returncode:
                raise RuntimeError(proc.args)
        wall += time.monotonic() - start
        cpu += usage.ru_utime + usage.ru_stime
        peak = max(peak, int(rss.read_text().strip()))
        objs.append(obj)
    exe = path / 'exe'
    subprocess.run(['gcc', '-no-pie', *objs, *support, '-lm', '-ldl', '-lpthread', '-o', exe], check=True)
    size = int(subprocess.check_output(['size', exe]).splitlines()[1].split()[0])
    if simd_march:
        sections = subprocess.check_output(['size', '-A', exe]).splitlines()
        size = next(int(row.split()[1]) for row in sections if row.startswith(b'.text '))
    spills = frames = 0
    if mode != 'gcc':
        spills = sum(json.loads(line)['spills'] for line in report.read_text().splitlines())
        asm = subprocess.check_output(['objdump', '-d', '--no-show-raw-insn', '-M', 'intel', *objs])
        frames = sum((b'[rbp' in x or b'[rsp' in x) and b'lea ' not in x for x in asm.splitlines())
    digest = hashlib.sha256(b''.join(bytes.fromhex(sha256(o)) for o in objs)).hexdigest()
    return exe, [round(1000 * cpu, 3), round(1000 * wall, 3), peak, size, spills, frames, digest]


def execute(exe, args, project):
    start = time.monotonic()
    p = subprocess.run([exe, *args], cwd=exe.parent, capture_output=True, timeout=90, check=True)
    if project == 'tcc':
        return sha256(exe.parent / 'self.o'), 1000 * (time.monotonic() - start)
    return p.stdout.decode().strip(), 1000 * float(p.stderr.split(b'BENCH ')[1].split()[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('baseline', 'candidate', 'source-root'):
        parser.add_argument('--' + key, type=Path, required=True)
    parser.add_argument('--previous', type=Path, help='previous allocator binary for paired A/A')
    parser.add_argument('--cpu', type=int, required=True)
    parser.add_argument('--rounds', type=positive, default=3)
    parser.add_argument('--runs', type=positive, default=2)
    parser.add_argument('--before', action='store_true', help='pre-change baseline with A/A')
    parser.add_argument('--trace', action='store_true', help='diagnostic native trace on stderr')
    parser.add_argument('--project', action='append', choices=(*PROJECTS, 'tcc', 'stbtt', 'libdeflate', 'delta'))
    parser.add_argument('--simd-march', help='compare scalar allocator with SIMD at this -march; report linked .text')
    parser.add_argument('--simd-previous', type=Path, help='add previous SIMD compiler and repeat it for A/A')
    args = parser.parse_args()
    if not args.simd_march and (args.simd_previous or set(args.project or ()) & {'libdeflate', 'stbtt', 'delta'}):
        parser.error('the reduction workloads and --simd-previous require --simd-march')
    if args.simd_march:
        if args.before or args.previous:
            parser.error('--simd-march uses --baseline as the scalar allocator control')
        args.previous = args.baseline
    os.sched_setaffinity(0, {args.cpu})
    root = args.source_root.resolve()
    projects = args.project or ['sqlite', 'lua', 'tcc', *PROJECTS[:-2]]
    specs = project_specs(root, projects)
    work = dict(WORK, libdeflate=('libdeflate', ['48']), stbtt=('stbtt', ['256']))
    if 'tcc' in projects:
        files, flags, targs = workload(root, 'tcc')
        specs['tcc'] = (None, root / 'tcc', files, flags[1:])
        work['tcc'] = ('tcc', targs)
    lib = root / 'libdeflate'
    # Compile generic C matchfinders in every arm. AIRcc cannot use GCC's
    # intrinsic headers or claim the GCC version required by libdeflate.
    specs['libdeflate'] = (None, lib, [lib / 'lib/deflate_compress.c', lib / 'lib/utils.c'],
                           ['-U__AVX2__', '-U__SSE2__', '-U__GNUC__'])
    specs['stbtt'] = (None, root / 'stb', [CASES / 'stbtt_impl.c'], [])
    specs['delta'] = (None, root / 'sqlite', [CASES / 'ssa_sqldiff.c', CASES / 'ssa_rbu.c'], [])
    work['delta-lit'] = ('delta', ['0', '1024'])
    work['delta-copy'] = ('delta', ['1', '48'])
    writer = csv.writer(sys.stdout, lineterminator='\n')
    writer.writerow(['workload', 'level', 'round', 'mode', 'cpu_ms', 'wall_ms', 'rss_kib',
                     'text', 'spills', 'frames', 'objects', 'output', 'run', 'runtime_ms', 'oracle'])
    modes = ['base', 'off', 'cross'] + ([] if args.before else ['legacy', 'native', 'default'])
    if args.previous:
        modes.append('prior')
    if args.simd_march:
        modes = ['prior', 'scalar', 'native']
        if args.simd_previous:
            modes.append('prev')
    control = 'prev' if args.simd_previous else 'prior' if args.previous else 'cross'
    for project in projects:
        repo = {'stbtt': 'stb', 'delta': 'sqlite'}.get(project, project)
        source_pin(root / repo, repo)
        print(project, file=sys.stderr, flush=True)
        for level in ('-O2', '-O3'):
            with tempfile.TemporaryDirectory() as tmp:
                support = []
                if project in ('libdeflate', 'stbtt'):
                    # Keep the identical driver outside all timed library builds.
                    driver = Path(tmp) / 'driver.o'
                    subprocess.run(['gcc', '-O2', '-I' + str(specs[project][1]), '-DB_' + project.upper(),
                                    '-c', CASES / 'ssa_reductions.c', '-o', driver], check=True)
                    support = [driver] + (['-lz'] if project == 'libdeflate' else [])
                if project == 'delta':
                    driver = Path(tmp) / 'driver.o'
                    subprocess.run(['gcc', '-O2', '-c', CASES / 'ssa_delta.c', '-o', driver], check=True)
                    support = [driver, '-lsqlite3']
                oracle, _ = build(Path(tmp), 'gcc', 'gcc', level, specs[project], support=support)
                for i in range(args.rounds):
                    arms = {}
                    first = i % len(modes)
                    for mode in modes[first:] + modes[:first]:
                        path = Path(tmp) / (mode + str(i))
                        path.mkdir()
                        cc = args.baseline if mode in ('base', 'cross') else args.candidate
                        if mode == 'prior':
                            cc = args.previous
                        if mode == 'prev':
                            cc = args.simd_previous
                        policy = 'native' if mode == 'prev' else mode
                        if args.trace and policy == 'native':
                            print(project, level, i, mode, file=sys.stderr, flush=True)
                        arms[mode] = build(path, cc.resolve(), policy, level, specs[project],
                                           args.trace, args.simd_march, support)
                    for left, right in [('base', 'off'), ('base', 'default'), ('cross', 'legacy'), ('prior', 'scalar')]:
                        if right in arms and arms[left][1][-1] != arms[right][1][-1]:
                            raise RuntimeError(f'{project} {level} {right} object mismatch')
                    for name, (pr, argv) in work.items():
                        if project != pr:
                            continue
                        if pr == 'lua':
                            argv = [CASES / 'lua.lua', *argv]
                        if pr == 'minimp3':
                            argv = [*argv, root / 'minimp3/vectors/l3-test45.bit']
                        ref, _ = execute(oracle, argv, pr)
                        expected = None
                        for j in range(-1, args.runs):
                            order = [*arms, 'aa']
                            if (j + i) % 2:
                                order.reverse()
                            for arm in order:
                                exe, metrics = arms[control if arm == 'aa' else arm]
                                out, ms = execute(exe, argv, pr)
                                if expected is None:
                                    expected = out
                                if out != expected or not matches(name, out, ref):
                                    raise RuntimeError((name, level, arm, out, expected, ref))
                                if j >= 0:
                                    writer.writerow([name, level, i, arm, *metrics, out, j, round(ms, 4), ref])
                            sys.stdout.flush()


if __name__ == '__main__':
    main()
