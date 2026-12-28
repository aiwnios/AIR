#!/usr/bin/env python3
"""Replay nested macro expansion against an earlier AIRcc and optional host compilers.

The implementation-specific order of __COUNTER__ and whitespace inside
stringification are checked byte-for-byte against the supplied AIRcc. A
counter-free, stringify-free companion is compared token-for-token with the
host compilers. No generated files, caches or training data survive the run.
"""
import argparse
import os
from pathlib import Path
import random
import re
import subprocess
import tempfile

PRELUDE = """#define CAT0(a,b) a %:%: b
#define STR0(x) %:x
#define STR(x) STR0(x)
#define CAT(x,y) CAT0(x,y)
#define ID(x) x
#define EMPTY()
#define REPEAT(x) x x
#define PICK(a,b,c) c a c
#define PACK(q,...) q __VA_OPT__(__VA_ARGS__)
#define CALL(o,x) o(x)
#define OPEN ID(
#define A B
#define B A
#define DEFER ID
"""
LEAVES = ('token', '__COUNTER__', '42', 'EMPTY()', 'CAT(ok,ay)', 'A', '', '__VULCAN')
TOKEN = re.compile(rb'"(?:[^"\\]|\\.)*"|[a-zA-Z0-9_]+|\S')


def expr(rng, depth):
    if not depth:
        return rng.choice(LEAVES)
    kind = rng.randrange(9)
    child = lambda: expr(rng, depth - 1)
    if kind < 4:
        return ('ID', 'REPEAT', 'STR', 'DEFER')[kind] + '(' + child() + ')'
    if kind == 4:
        return 'PICK(' + ','.join(child() for _ in range(3)) + ')'
    if kind == 5:
        return 'CALL(DEFER,' + child() + ')'
    if kind == 6:
        return 'ID(' + child() + ')'
    if kind == 7:
        return 'PACK(' + child() + ',' + child() + ')'
    return '(' + child() + ')'


def run(cc, source, comments=False, host=False):
    mode = '-std=gnu2x' if host else '-std=gnu23'
    args = [cc, mode, '-E', '-P', *(['-C'] if comments else []), str(source)]
    p = subprocess.run(args, capture_output=True, env=dict(os.environ, SOURCE_DATE_EPOCH='1700000000'))
    if p.returncode:
        raise RuntimeError(f'{cc}, {source}: {p.stderr.decode(errors="replace")}')
    return p.stdout, p.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', required=True)
    parser.add_argument('--candidate', required=True)
    parser.add_argument('--host', action='append', default=[])
    options = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        source, pure = (Path(work) / name for name in ('test.c', 'pure.c'))
        for seed in range(24):
            rng = random.Random(seed)
            program = PRELUDE + ''.join(f'L{i} {expr(rng, 4)}\n' for i in range(130))
            source.write_text(program)
            for comments in (False, True):
                if run(options.candidate, source, comments) != run(options.baseline, source, comments):
                    raise ValueError(f'byte or diagnostic mismatch: seed {seed}, comments {comments}')
            pure.write_text(program.replace('__COUNTER__', '99').replace('STR0(x) %:x', 'STR0(x) x'))
            tokens = TOKEN.findall(run(options.candidate, pure)[0])
            for host in options.host:
                if TOKEN.findall(run(host, pure, host=True)[0]) != tokens:
                    raise ValueError(f'token mismatch: seed {seed}, {host}')
    print(f'3,120 expressions, 48 exact baseline comparisons, {24 * len(options.host)} host token comparisons')


if __name__ == '__main__':
    main()
