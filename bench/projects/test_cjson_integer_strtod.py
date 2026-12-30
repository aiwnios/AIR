#!/usr/bin/env python3
"""Audit the exact conversion objects and executables from a completed run.py run."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess as sp
import tempfile

VARIANT = 'cjson-integer-strtod'
ORACLE = Path(__file__).resolve().parent / 'tests' / 'cjson_integer_strtod_oracle.c'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('run', type=Path, help='run.py output directory')
    p.add_argument('--locale', dest='locales', action='append', help='extra locale (uninstalled locales skip)')
    args = p.parse_args()
    root = args.run.resolve()
    result = json.loads((root / 'results.json').read_text())
    if not result['success']:
        p.error('run.py did not pass')
    last = result['selection']['compile_rounds'] - 1
    builds = [b for b in result['builds'] if b['round'] == last and b['project'] in ('cjson', VARIANT)]
    if not any(b['project'] == VARIANT for b in builds):
        p.error('select --workload cjson-integer-strtod or --project cjson --cjson-integer-strtod')
    host = result['tools']['gcc']['path']
    with tempfile.TemporaryDirectory(prefix='cjson-oracle-') as d:
        d = Path(d)
        counter = d / 'count.so'
        sp.run([host, '-shared', '-fPIC', '-DCJSON_AUDIT_PRELOAD', ORACLE, '-ldl', '-o', counter], check=True)
        for b in builds:
            variant = b['project'] == VARIANT
            directory = root / 'build' / b['project'] / f"{b['compiler']}-O{b['level']}" / str(last)
            app = directory / 'app'
            assert hashlib.sha256(app.read_bytes()).hexdigest() == b['executable_sha256']
            proc = sp.run([app, '6'], env={**os.environ, 'LD_PRELOAD': str(counter)}, check=True, capture_output=True, text=True)
            assert proc.stdout.strip() == '3071904000'
            # Four numeric values per row (digits inside the name are not JSON numbers).
            assert f"AUDIT_LIBC_STRTOD {0 if variant else 6 * 32000 * 4}" in proc.stderr.splitlines()
            print(b['project'], b['compiler'], b['level'], 'corpus dispatch OK', flush=True)
            if not variant:
                continue
            [(i, tu)] = [(i, tu) for i, tu in enumerate(b['translation_units'])
                         if Path(tu['source']).name == 'cjson_integer_strtod.c']
            obj = directory / f'{i}.o'
            assert hashlib.sha256(obj.read_bytes()).hexdigest() == tu['object_sha256']
            # Intercept only the fallback inside a TEST COPY of the measured object.
            sp.run(['objcopy', '--redefine-sym', 'strtod=audit_real', obj, d / 'probe.o'], check=True)
            sp.run([host, '-O2', '-frounding-math', '-fno-builtin-strtod', '-DAUDIT_ENTRY=cjson_bench_integer_strtod',
                    ORACLE, d / 'probe.o', '-lm', '-o', d / 'oracle'], check=True)
            for loc in dict.fromkeys(['C', *(args.locales or [])]):
                proc = sp.run([d / 'oracle', loc])
                if proc.returncode == 77 and loc != 'C':
                    print('SKIP unavailable locale', loc)
                else:
                    proc.check_returncode()


if __name__ == '__main__':
    main()
