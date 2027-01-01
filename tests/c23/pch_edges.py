#!/usr/bin/env python3
"""Distinct prefix dialect/include/UCN/expansion replay cases."""
import hashlib
import os
import pathlib
import subprocess as sp
import sys
import tempfile

if not sys.platform.startswith("linux"):
    raise SystemExit(77)
cc = str(pathlib.Path(sys.argv[1]).resolve())
env = dict(os.environ, LC_ALL='C', TZ='UTC', SOURCE_DATE_EPOCH='1700000000')
with tempfile.TemporaryDirectory(prefix="air-pch-edge-") as tmp:
 os.chdir(tmp); P=pathlib.Path; [P(d).mkdir() for d in ['one','two','sub']]
 P('one/next.h').write_text('#pragma once\n#define FIRST 11\n#include_next <next.h>\n'); P('two/next.h').write_text('#ifndef NEXT2\n#define NEXT2\n#define SECOND 7\n#endif\n')
 P('sub/h.h').write_text('#pragma once\n#define SUB 19\nstatic const int sub_level=__INCLUDE_LEVEL__;\n'); P('alias.h').symlink_to('sub/h.h')
 P('prefix.h').write_text(r'''#ifndef P_H
#define P_H
#include <next.h>
#include "sub/h.h"
#define DELAYED(x) x
#define CONCAT(a,b) a##b
#define DFILE __FILE__
#define DBASE __BASE_FILE__
#define DCNT __COUNTER__
#define UCN \u03b1
#define STR1(x) #x
#define STR(x) STR1(x)
static const int pref_counter=__COUNTER__;
static const char prefix_file[]=__FILE__;
#line 300 "p-logical.h"
static const int pref_line=__LINE__;
#endif
''')
 P('unit.c').write_text(r'''#include "alias.h"
#include <next.h>
int UCN=FIRST+SECOND+SUB;
int CONCAT(a,b)=DCNT;
const char *n=DFILE,*b=DBASE,*u=STR(UCN);
int f(void){return pref_counter+pref_line+sub_level+ab+\u03b1;}
''')
 def run(a,fail=False):
  p=sp.run([cc,*a],env=env,capture_output=True,timeout=20); assert (p.returncode!=0)==fail,(a,p.returncode,p.stderr); return p.stdout,p.stderr
 checks=0
 for std in ['gnu11','gnu23','c23']:
  for misc in [[],['-fmacro-prefix-map='+tmp+'=/src']]:
   opts=['-std='+std,'-O3','-Ione','-Itwo',*misc]; run([*opts,'-x','c-header','prefix.h','-o','prefix.pch']);
   for mode in [['-E'],['-E','-dM'],['-M'],['-MM'],['-fsyntax-only']]:
    a=run([*opts,*mode,'-include','prefix.h','unit.c']);b=run([*opts,*mode,'-include-pch','prefix.pch','unit.c']);assert a==b,(std,misc,mode,a[1],b[1]);checks+=1
   for mode in [['-c'],['-S'],['-g','-c']]:
    a=run([*opts,*mode,'-include','prefix.h','unit.c','-o','same.out']);h1=hashlib.sha256(P('same.out').read_bytes()).digest();b=run([*opts,*mode,'-include-pch','prefix.pch','unit.c','-o','same.out']);h2=hashlib.sha256(P('same.out').read_bytes()).digest();assert (a,h1)==(b,h2),(std,misc,mode,a,b);checks+=1
 print('independent source-level replay comparisons:',checks)

# A serialized immutable definition is replayed through the real macro table.
# Test a function macro not invoked while producing the prefix, both before
# and after its first lazy recipe has been built in the consumer. Reusing an
# argument is not permission to prescan an unused argument or rescan an
# active argument twice. An eager-validation operator still fails at creation.
with tempfile.TemporaryDirectory(prefix="air-pch-recipe-") as tmp:
 os.chdir(tmp); P = pathlib.Path
 P("lazy.h").write_text("#pragma once\n#define ORDER(a,b,c) c a c\n#define SAVED(x) x x\n")
 P("use.c").write_text(
   '#pragma push_macro("ORDER")\n'
   'ORDER(__COUNTER__,__COUNTER__,__COUNTER__)\n'
   '#undef ORDER\n#define ORDER(a,b,c) b b\n'
   'ORDER(__COUNTER__,__COUNTER__,__COUNTER__)\n'
   '#pragma pop_macro("ORDER")\n'
   'ORDER(__COUNTER__,__COUNTER__,__COUNTER__)\n'
   '#pragma push_macro("ORDER")\n#undef ORDER\n#pragma pop_macro("ORDER")\n'
   'ORDER(__COUNTER__,__COUNTER__,__COUNTER__) __COUNTER__\n'
   'SAVED(ready)\n')
 expected="0 1 0 2 2 3 4 3 5 6 5 7 ready ready".split()
 for std in ["gnu11","c23","gnu23"]:
  flags=["-std="+std,"-O3"]
  sp.run([cc,*flags,"-x","c-header","lazy.h","-o","lazy.pch"],env=env,capture_output=True,check=True)
  for opt in (["-include","lazy.h"],["-include-pch","lazy.pch"]):
   q=sp.run([cc,*flags,"-E","-P",*opt,"use.c"],env=env,capture_output=True,text=True,check=True)
   assert q.stdout.split()==expected and not q.stderr,(std,opt,q.stdout,q.stderr)
 P("invalid.h").write_text("#define UNCALLED(a) a ##\n")
 q=sp.run([cc,"-x","c-header","invalid.h","-o","invalid.pch"],env=env,capture_output=True)
 assert q.returncode and b"replacement list" in q.stderr and not P("invalid.pch").exists()
 print("PCH lazy macro recipe: deferred/first use, repeated/unused arguments, push/pop and eager rejection passed")

# Packed bodies are not decoded by an untouched macro, but a redefinition,
# first expansion, saved header, or dump must see the same immutable tokens.
with tempfile.TemporaryDirectory(prefix="air-pch-packed-body-") as tmp:
 os.chdir(tmp); P=pathlib.Path
 P("packed.h").write_text(r"""#define DORMANT(a) ((a)+13)
#define SAME(x) ((x)+2)
#define DIFFERENT(x) ((x)+3)
#define UCN_BODY(\u03b1) (\u03b1)
#define LOC_BODY(x) x __LINE__ __FILE__
#define STR_BODY(x) #x
#define PASTE_BODY(x) x##tail
#define CHECK_VA(a,...) a __VA_OPT__(+__VA_ARGS__)
""")
 P("use.c").write_text(r"""#define SAME(x) ((x)+2)
#define DIFFERENT(x) ((x)+4)
#pragma push_macro("UCN_BODY")
#undef UCN_BODY
#define UCN_BODY(x) x x
#pragma pop_macro("UCN_BODY")
SAME(5) DIFFERENT(6) UCN_BODY(ready)
LOC_BODY(at) STR_BODY(a b) PASTE_BODY(pre) CHECK_VA(1,2)
""")
 for mode in [["-E","-P"],["-E","-dM"]]:
  # Prefix output mode must match when the source has mode-dependent pragmas.
  sp.run([cc,"-x","c-header","packed.h","-o","packed.pch"],env=env,capture_output=True,check=True)
  result=[]
  for prefix in [["-include","packed.h"],["-include-pch","packed.pch"]]:
   q=sp.run([cc,*mode,*prefix,"use.c"],env=env,capture_output=True,check=True)
   result.append((q.stdout,q.stderr))
  assert result[0]==result[1],mode
 print("PCH packed dormant-body first use, exact redefinition warnings, UCN/loc, dump and eager operators passed")
