#!/usr/bin/env python3
"""Public AIR PCH protocol, equivalence, local invalidation and refusal tests."""
from pathlib import Path
import os, subprocess as sp, sys, tempfile

if not sys.platform.startswith("linux"):
    raise SystemExit(77)
cc = str(Path(sys.argv[1]).resolve())
base_env = dict(os.environ, LC_ALL="C", TZ="UTC", SOURCE_DATE_EPOCH="1700000000")

def run(*a, fail=False, contains=None):
    p = sp.run([cc, *map(str,a)], capture_output=True, env=base_env)
    if (p.returncode == 0) == fail or (contains and contains not in p.stderr):
        raise AssertionError((a,p.returncode,p.stdout[-200:],p.stderr[-1000:]))
    return p.stdout, p.stderr

with tempfile.TemporaryDirectory(prefix="air-pch-witness-") as work:
    os.chdir(work)
    for d in ("first","second","inner"):
        Path(d).mkdir()
    Path("second/selected.h").write_text("#define PICK 5\n")
    Path("inner/once.h").write_text("#pragma once\nenum { ONCE_VALUE = 13 };\n")
    h=Path("prefix.h")
    h.write_text(r"""#ifndef PREFIX_H
#define PREFIX_H
#include "inner/once.h"
#include <selected.h>
#if __has_include(<later.h>)
#define PROBE 1
#else
#define PROBE 0
#endif
#define ST1(x) #x
#define ST(x) ST1(x)
#define CAT1(x,y) x##y
#define CAT(x,y) CAT1(x,y)
#define F(a, ...) ((a) __VA_OPT__(+__VA_ARGS__))
#define REDEF 100
#undef REDEF
#define REDEF (PICK + FLAG)
#undef REMOVE_ME
#define DELAY(t) t
#define ARRAY_N 4
typedef int row[ARRAY_N];
static const int seen_counter=__COUNTER__;
#line 100 "prefix-logical.h"
enum { P_LINE = __LINE__, P_LEVEL = __INCLUDE_LEVEL__ };
#endif
""")
    Path("unit.c").write_text(r"""#include "prefix.h"
#include "inner/once.h"
#ifdef REMOVE_ME
#error lost undef
#endif
#ifndef PREFIX_H
#error missing guard
#endif
_Static_assert(F(3,5) == 8 && F(19) == 19 && REDEF == 12 && PROBE == 0, "macros");
_Static_assert(ONCE_VALUE == 13 && P_LINE == 100 && P_LEVEL == 0, "locations");
int CAT(x,y)=__COUNTER__;
const char *v=ST(REDEF);
int f(row *r) { return (*r)[0]+xy; }
""")
    opts=["-std=gnu23","-O2","-DFLAG=7","-DREMOVE_ME=1","-Ifirst","-Isecond"]
    make=lambda extra=():run(*opts,*extra,"-x","c-header",h,"-o","unit.pch")
    text=["-include",h];pch=["-include-pch","unit.pch"]
    make()
    for mode in (["-E"],["-E","-dM"],["-fsyntax-only"],["-M","-MT","unit.o"],
                 ["-MM","-MP","-MT","unit.o"]):
        assert run(*opts,*mode,*text,"unit.c")==run(*opts,*mode,*pch,"unit.c")
    for mode in ("-c","-S"):
        run(*opts,"-g",mode,"-MD","-MT","unit.o","-MF","ordinary.d",*text,"unit.c","-o","ordinary.out")
        run(*opts,"-g",mode,"-MD","-MT","unit.o","-MF","loaded.d",*pch,"unit.c","-o","loaded.out")
        assert Path("ordinary.out").read_bytes()==Path("loaded.out").read_bytes()
        assert Path("ordinary.d").read_bytes()==Path("loaded.d").read_bytes()
    # One fresh driver invocation linking a source uses the same frontend reader.
    Path("main.c").write_text("int main(void){return REDEF!=12;}\n")
    run(*opts,*pch,"main.c","-o","app")
    assert sp.run(["./app"]).returncode==0
    # A matched artifact preserves diagnostics and source provenance downstream.
    Path("bad.c").write_text("int bad(void) { return F(3,NO_SUCH_NAME); }\n")
    assert run(*opts,*text,"-fsyntax-only","bad.c",fail=True)==run(*opts,*pch,"-fsyntax-only","bad.c",fail=True)
    for extra in (["-UFLAG","-DFLAG=11"],["-std=c11"],["-Iinner"],["-funsigned-char"],["-Wundef"]):
        run(*opts,*extra,*pch,"-c","unit.c",fail=True,contains=b"incompatible AIR PCH")
    run(*opts,*text,*pch,"-c","unit.c",fail=True,contains=b"other forced includes")
    # Same size and even restored mtime do not hide a changed file.
    f=Path("second/selected.h"); saved=f.read_bytes(); mark=f.stat()
    f.write_bytes(saved.replace(b"5",b"6"));os.utime(f,ns=(mark.st_atime_ns,mark.st_mtime_ns))
    run(*opts,*pch,"-c","unit.c",fail=True,contains=b"stale AIR PCH input")
    f.write_bytes(saved)
    # A new higher-priority header or a previously missing probe invalidates.
    for name in ("first/selected.h","second/later.h"):
        f=Path(name);f.write_text("#define PICK 99\n")
        run(*opts,*pch,"-c","unit.c",fail=True,contains=b"stale AIR PCH include search")
        f.unlink()
    old=Path("unit.pch").read_bytes()
    for name,data in (("bad-magic",b"not an AIR file"),("truncated",old[:-31]),
                      ("damaged",old[:60]+bytes([old[60]^4])+old[61:]),("extra",old+b"junk")):
        Path(name).write_bytes(data)
        run(*opts,"-include-pch",name,"-c","unit.c",fail=True,contains=b"AIR PCH")
    # Failure does not replace an older artifact. Unsupported volatile prefix
    # effects must be rejected only when actually executed, not when defined.
    for code,diag in (('const char *q=__TIME__;',b"time-dependent"),('const char *q=__BASE_FILE__;',b"__BASE_FILE__"),
                      ('#pragma pack(push,1)',b"unsupported pragma"),('#warning prefix message',b"emitted diagnostics"),
                      ('#error no PCH',b"no PCH"),('#embed "second/selected.h"',b"embed resource")):
        Path("invalid.h").write_text(code+"\n")
        run(*opts,"-x","c-header","invalid.h","-o","unit.pch",fail=True,contains=diag)
        assert Path("unit.pch").read_bytes()==old
    Path("alias").hardlink_to(h)
    run(*opts,"-x","c-header",h,"-o","alias",fail=True,contains=b"aliases a source")
    assert h.read_text().startswith("#ifndef")
    # The unclosed prefix target stack intentionally continues in the TU.
    Path("target.h").write_text("#pragma GCC push_options\n#pragma GCC target(\"avx2\")\n"
      "#ifndef __AVX2__\n#error missing avx2\n#endif\n#define INSIDE __AVX2__\n")
    Path("target.c").write_text("enum { v=INSIDE };\n#pragma GCC pop_options\n"
      "#ifdef __AVX2__\n#error leaked target\n#endif\nint f(void){return v;}\n")
    for mode in ([],["-E"]):
        run(*opts,*mode,"-x","c-header","target.h","-o","target.pch")
        for arm,flags in (("t",["-include","target.h"]),("p",["-include-pch","target.pch"])):
            run(*opts,*mode,*flags,"-c","target.c","-o",arm+".out")
        assert Path("t.out").read_bytes()==Path("p.out").read_bytes()
    Path("mode.h").write_text("#pragma GCC system_header\nint k;\n")
    run(*opts,"-x","c-header","mode.h","-o","mode.pch")
    run(*opts,"-E","-include-pch","mode.pch","main.c",fail=True,contains=b"matching -E mode")
    run(*opts,"-E","-x","c-header","mode.h","-o","mode.pch")
    assert run(*opts,"-E","-include","mode.h","main.c")==run(*opts,"-E","-include-pch","mode.pch","main.c")
print("AIR PCH: public creation, object/assembly/PP/macro/dependency parity, staleness and refusal checks passed")
