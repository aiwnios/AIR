"""Compare GCC's unused const diagnostic levels and logical source provenance."""
import os
import re
from pathlib import Path
import subprocess as sp
import sys
import tempfile


air, gcc = (str(Path(cc).resolve()) for cc in sys.argv[1:])
ENV = {**os.environ, "LC_ALL": "C"}


def run(cc, cwd, source, flags):
    p = sp.run([cc, "-std=gnu11", "-c", *flags, source, "-o", "check.o"],
               cwd=cwd, env=ENV, capture_output=True, text=True)
    names = set()
    for line in p.stderr.splitlines():
        if "warning:" in line or "error:" in line:
            match = re.search(r"'([a-z][a-z0-9_]*)'", line)
            if not match or "unused" not in line:
                raise AssertionError((cc, flags, p.stderr))
            names.add(match[1])
    return p.returncode, names, p.stderr


def check(cwd, source, flags, names=(), fail=False):
    for cc in (gcc, air):
        rc, got, log = run(cc, cwd, source, flags)
        if bool(rc) != fail or got != set(names):
            raise AssertionError((cc, source, flags, rc, got, names, log))


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    (root / "sys").mkdir()
    (root / "sys" / "vendor").write_text('''
#include "nested"
static const int sys_const = 1;
#define DEFINE_FROM_SYS(name) static const int name=2
''')
    (root / "sys" / "nested").write_text('static const int sys_nested = 1;\n')
    (root / "pragma").write_text('''
#pragma GCC system_header
static const int pragma_const = 1;
''')
    (root / "forced.input").write_text('static const int forced_const = 1;\n')
    (root / "a.c").write_text('''
static const int header_scalar = 1;
static const int header_array[] = {7};
static const struct {int x;} header_record = {7};
static const volatile int header_volatile = 7;
static int *const header_ptr = 0;
static const int *header_notconst;
static const int tentative;
#define MAKE(name) static const int name=2
#line 12 "main.c"
static const int header_renamed = 1;
''')
    (root / "main.c").write_text('''
#include "a.c"
#include <vendor>
#include "pragma"
static const int tentative = 2;
MAKE(main_macro);
DEFINE_FROM_SYS(main_from_sys_macro);
static const int primary = 1;
static const int main_array[] = {7};
static const int ignored __attribute__((unused)) = 1;
static const volatile int primary_volatile = 7;
#line 30 "renamed.h"
static const int main_renamed=1;
void use(void) { static const int block_const = 1; const int auto_const = 2; }
''')
    options = ["-include", "forced.input", "-isystem", "sys"]
    level1 = {"header_renamed", "tentative", "main_macro", "main_from_sys_macro", "primary", "main_array"}
    level2 = level1 | {"header_scalar", "header_array", "header_record", "header_ptr", "forced_const", "main_renamed"}
    other = {"header_notconst", "block_const", "auto_const"}
    for group in ("-Wall", "-Wunused", "-Wunused-variable"):
        check(d, "main.c", [*options, group], level1 | other)
    for mode in ("-Wunused-const-variable", "-Wunused-const-variable=2"):
        check(d, "main.c", [*options, "-Wno-unused-variable", mode], level2)
    check(d, "main.c", [*options, "-Wunused-const-variable=1"], level1)
    check(d, "main.c", [*options, "-Wall", "-Wno-unused-variable"])
    check(d, "main.c", [*options, "-Wno-unused-const-variable", "-Wall"], other)
    check(d, "main.c", [*options, "-Wall", "-Wunused-const-variable=0"], other)
    check(d, "main.c", [*options, "-Wno-unused", "-Wall"])

    (root / "original.i").write_text('''# 0 "original.c"
# 0 "<built-in>"
# 0 "<command-line>"
# 1 "forced.input" 1
static const int forced_const=1;
# 0 "<command-line>" 2
# 1 "original.c"
# 1 "header.c" 1
static const int header_scalar=1;
# 1 "original.c" 2
static const int primary=1;
# 1 "renamed.h"
static const int main_renamed=1;
# 1 "sys.c" 1 3
static const int sys_const=1;
''')
    check(d, "original.i", ["-Wall"], {"primary"})
    check(d, "original.i", ["-Wunused-const-variable=2"],
          {"primary", "main_renamed", "forced_const", "header_scalar"})
    (root / "warning.h").write_text('static const int header_scalar=1;\n')
    (root / "check.c").write_text('#include "warning.h"\n')
    check(d, "check.c", ["-Wall", "-Werror"])
    (root / "check.c").write_text('static const int primary=1;\n')
    check(d, "check.c", ["-Wall", "-Werror"], {"primary"}, fail=True)
    check(d, "check.c", ["-Wall", "-Werror", "-fsyntax-only"])
