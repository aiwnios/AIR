#!/usr/bin/env python3
"""Exercise only AIR's lexer/preprocessor; a host CC builds the test executable."""
import os
from pathlib import Path
import subprocess as sp
import tempfile

ROOT = Path(__file__).resolve().parents[3]
SRC = ROOT / "tools/c23/frontend"
MAIN = r'''
#include "fe.h"
int main(int argc, char **argv) {
  FeOptions o = {.c23=true,.gnu=true,.hosted=true};
  for(int i=2;i<argc;++i) fe_strpush(&o.include_dirs,argv[i]);
  Tokens t=fe_pp(argv[1],fe_read(argv[1]),&o);
  for(size_t i=0;i<t.len;i++) if(t.data[i].kind!=T_EOF) puts(t.data[i].text);
  return fe_semantic_failed() ? 1 : 0;
}
'''

def main():
    with tempfile.TemporaryDirectory() as td:
        tmp=Path(td)
        (tmp/"main.c").write_text(MAIN)
        binary=tmp/"check"
        sp.run([os.environ.get("CC","cc"),"-std=gnu11","-I",str(SRC),
                *(str(SRC/(n+".c")) for n in ("common","lex","pp")),
                str(tmp/"main.c"),"-o",str(binary)],check=True)
        passed=0
        def check(name,source,expected=None,error=None):
            nonlocal passed
            path=tmp/(name+".c"); path.write_text(source)
            r=sp.run([binary,path,tmp/"i1",tmp/"i2"],text=True,capture_output=True)
            if error is not None:
                assert r.returncode!=0 and error in r.stderr,(name,r)
            else:
                assert r.returncode==0,(name,r.stderr)
                assert r.stdout.splitlines()==expected,(name,expected,r.stdout.splitlines())
            passed+=1

        # The closing ')' is supplied by the file, not by the replacement.
        check("rescan","#define F(x) x+x\n#define G F\nG\n(5) F(F(1))",["5","+","5","1","+","1","+","1","+","1"])
        check("cycle","#define A B\n#define B A\n#define F(x) x\nF(A) A B",["A","A","B"])
        check("raw","#define N 6\n#define X(y) #y y##z y\nX(N)",['"N"',"Nz","6"])
        check("place","#define C(x,y,z) x##y##z\nC(,,a) C(b,,) C(,c,) C(,,)",["a","b","c"])
        check("variadic","#define nothing\n#define A(x,...) x __VA_OPT__(, __VA_ARGS__)\nA(3) A(4,nothing) A(5,6,7)",["3","4","5",",","6",",","7"])
        check("vaquote","#define B(x,...) #__VA_OPT__(x ## __VA_ARGS__)\nB(a) B(a,b)",['""','"ab"'])
        check("gnumacro","#define A(x,tail...) x,##tail\nA(1) A(2,) A(3,4)",["1","2",",","3",",","4"])
        check("cond","#if (0 && 1/0) || ((0b1111 & 7) == 7 && (1?-4:7)<0)\nyes\n#elif UNKNOWN\n#error bad\n#endif",["yes"])
        check("conditional_unsigned","#if (-1 < 0U) || ((1 ? -1 : 0U) < 0)\n#error unsigned\n#endif\nok",["ok"])
        check("defined_macro","#define Z 2\n#define K defined\n#define TEST (K(Z) && Z>1)\n#if TEST\nyes\n#endif\n",["yes"])
        check("elif","#define K 1\n#ifdef OTHER\nno\n#elifndef K\nno\n#elifdef K\nyes\n#else\nno\n#endif",["yes"])
        check("loc",'#line 92 "alias.c"\n__FILE__ __LINE__ __COUNTER__ __COUNTER__',['"alias.c"',"92","0","1"])
        for d in ("i1","i2"): (tmp/d).mkdir()
        (tmp/"i1"/"a.h").write_text("#pragma once\nfirst\n#include_next <a.h>\n")
        (tmp/"i2"/"a.h").write_text("second\n")
        check("headers",'#define A <a.h>\n#if __has_include(A)\n#include A\n#include A\n#endif',["first","second"])
        # Defining a guard suppresses the entire header only when every token is
        # inside that guard; undefining it must cause the header to be re-read.
        (tmp/"guard.h").write_text("#ifndef G\n#define G\ntoken\n#endif\n")
        (tmp/"tail.h").write_text("#ifndef H\n#define H\nhead\n#endif\ntail\n")
        check("guards",'#include "guard.h"\n#include "guard.h"\n#undef G\n#include "guard.h"\n#include "tail.h"\n#include "tail.h"\n',["token","token","head","tail","tail"])
        check("continued","#define ROW(x,...) x __VA_ARGS__\nROW(1,\n#if 0\nwrong\n#else\na\n#endif\nb)\n",["1","a","b"])
        (tmp/"raw.bin").write_bytes(bytes((0,127,255)))
        check("resource",'#if __has_embed("raw.bin" limit(0)) != __STDC_EMBED_EMPTY__\n#error check\n#endif\n#embed "raw.bin" prefix({) suffix(})\n#embed "raw.bin" limit(0) if_empty(99)\n',["{","0",",","127",",","255","}","99"])
        check("offset",'#if __has_embed("raw.bin" gnu::offset(3)) != __STDC_EMBED_EMPTY__\n#error offset\n#endif\n#embed "raw.bin" gnu::offset(1) limit(1)\n',["127"])
        check("pragma",'#define A 42\n#define DO(x) _Pragma(#x)\nDO(push_macro("A"))\n#undef A\n#define A 22\nA\nDO(pop_macro("A"))\nA',['22','42'])
        check("features",'__has_c_attribute(__nodiscard__) __has_c_attribute(gnu::__packed__) __has_builtin(__builtin_offsetof) __has_attribute(vector_size)', ['202311','1','1','0'])
        for label,src,diag in [
            ("arity","#define X(a,b) a\nX(1)","too few arguments"),
            ("badpaste","#define X(a) a ## +\nX(9)","invalid paste"),
            ("badva","#define F(...) __VA_OPT__((", "unterminated"),
            ("badnest","#define F(...) __VA_OPT__(__VA_OPT__(x))","nested"),
            ("badcond","#if 0\n#else\n#else\n#endif","after '#else'"),
            ("badresource",'#embed "raw.bin" limit(1) limit(1)',"duplicate"),
        ]: check(label,src,error=diag)
        print(f"{passed} clean preprocessing tests passed")

if __name__=="__main__":
    main()
