"""Large computed-goto body with escaped pairs and repeated inline leaves."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc = Path(sys.argv[1]).resolve()
n = 96
labels = ", ".join(f"&&L{i}" for i in range(n))
pairs = "\n".join(f"    Pair p{i} = {{x + {i}, x ^ {3 * i}}};" for i in range(n))
calls = "    x = step(x);\n" * 6
cases = "\n".join(f"""L{i}:
    mutate(&p{i}, x);
{calls}    a[{i % 4}] = p{i}.lo;
    return a[{i % 4}] + p{i}.hi + x + ((unsigned long)a & 31);""" for i in range(n))
source = f"""
typedef struct {{ unsigned long lo, hi; }} Pair;
extern void mutate(Pair *, unsigned);
static inline unsigned step(unsigned x) {{ return x * 33u + 17u; }}
unsigned long dispatch(unsigned index, unsigned x) {{
#ifdef DYNAMIC
    volatile unsigned long scratch[index + 1];
    scratch[index] = x;
    x = scratch[index];
#endif
    static void *table[] = {{{labels}}};
    _Alignas(32) volatile unsigned long a[4];
{pairs}
    goto *table[index];
{cases}
}}
"""
driver = f"""
#include <stdio.h>
typedef struct {{ unsigned long lo, hi; }} Pair;
extern unsigned long dispatch(unsigned, unsigned);
void mutate(Pair *p, unsigned x) {{
    p->lo ^= 7 * p->hi;
    p->hi += x;
}}
int main(void) {{
    unsigned long h = 0;
    for (unsigned i = 0; i < {n} * 8; ++i)
        h = h * 33 + dispatch(i % {n}, i * 1664525u + 1013904223u);
    printf("%lu\\n", h);
}}
"""

with tempfile.TemporaryDirectory() as td:
    def run(*cmd):
        return sp.check_output(cmd, cwd=td, text=True)

    Path(td, "unit.c").write_text(source)
    Path(td, "driver.c").write_text(driver)
    expected = {}
    for defines in ((), ("-DDYNAMIC",)):
        run("gcc", "-O2", *defines, "driver.c", "unit.c", "-o", "oracle")
        expected[defines] = run("./oracle")
    for flags in (("-O0",), ("-O2",), ("-O3", "-g0"), ("-O3", "-g"),
                  ("-O3", "-g", "-fno-inline"), ("-O3", "-g", "-DDYNAMIC"),
                  ("-O3", "-g", "-fasynchronous-unwind-tables")):
        run(cc, *flags, "-c", "unit.c", "-o", "unit.o")
        run("gcc", "driver.c", "unit.o", "-o", "app")
        defines = tuple(f for f in flags if f.startswith("-D"))
        assert run("./app") == expected[defines], flags
        if flags not in (("-O3", "-g"), ("-O3", "-g", "-fno-inline")):
            continue
        asm = run("objdump", "-d", "--no-show-raw-insn", "--disassemble=dispatch", "app")
        # Every pair escapes to a separately compiled writer. Allow stack space
        # for the pairs and bookkeeping, but not another pointer per pair.
        frame = re.search(r"sub\s+\$0x([0-9a-f]+),%rsp", asm)
        assert frame and int(frame[1], 16) < n * 24, flags
        assert ("<step>" in asm) == ("-fno-inline" in flags), flags
