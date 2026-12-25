#!/usr/bin/env python3
"""Exercise scratch lifetimes and slab/growth boundaries through aircc."""
import pathlib
import subprocess as sp
import sys
import tempfile

cc = sys.argv[1]
with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    lines = []
    # Direct, near-inline-limit, and spilled anonymous-member paths. Each
    # parent opts into a failed lookup through an earlier anonymous sibling.
    for depth in (0, 1, 7, 8, 9, 17, 33):
        body = "int value;"
        for i in range(depth-1, -1, -1):
            body = f"struct {{ int other_{depth}_{i}; }}; int pad_{depth}_{i}; struct {{ {body} }};"
        lines += [f"struct D{depth} {{ {body} }};",
                  f"static struct D{depth} v{depth} = {{.value={depth+7}}};"]
    # Wide and nested records retain their own per-field layout input; a late
    # packed attribute changes the placement of members already parsed.
    for n in (7,8,9,16,17,32,33,65):
        lines += [f"struct W{n} {{ char lead;",
                  f"struct {{ char c; unsigned v; }} __attribute__((packed)) inner;"]
        lines += [f"unsigned x{i};" for i in range(n)]
        lines += ["} __attribute__((packed));",
                  f"_Static_assert(sizeof(struct W{n})==6+4*{n}, \"size\");",
                  f"_Static_assert(__builtin_offsetof(struct W{n},x{n-1})==6+4*{n-1}, \"offset\");"]
    # The compact alignment code must distinguish no attribute from aligned(1),
    # and decode stronger powers of two without truncation.
    lines += ["struct A { char a; int b __attribute__((aligned(1)));",
              "  char c __attribute__((aligned(256))); } __attribute__((packed));",
              "_Static_assert(__builtin_offsetof(struct A,b)==1, \"packed member\");",
              "_Static_assert(__builtin_offsetof(struct A,c)==256, \"aligned member\");"]
    lines += ["static inline int add_home(int x) { int y=x+1; return y*2; }",
              "static int many(int x) {"]
    # Large binding namespace, AST slabs, >64 virtual homes and >128
    # lowering homes; cross-block lifetime and repeated inlining.
    for i in range(300):
        lines += [f"int a{i}=x+{i};"]
    lines += ["if(x&1){"]
    for i in range(300):
        lines += [f"a{i}+=3;"]
    lines += ["}", "int s=0;"]
    for i in range(300):
        lines += [f"s+=add_home(a{i});"]
    lines += ["return s;}", "static int scoped(int x){int s=0;"]
    # Repeated sibling scopes have identically named local variables and tags.
    for i in range(600):
        lines += [f"{{typedef int T; struct Tag {{ T n; }}; struct Tag same={{x+{i}}}; s+=same.n;}}"]
    lines += ["return s;}", "int main(int argc,char **argv){(void)argv;"]
    for depth in (0, 1, 7, 8, 9, 17, 33):
        lines += [f"if(v{depth}.value!={depth+7} || __builtin_offsetof(struct D{depth},value)!={depth*2}*sizeof(int))return 1;"]
    lines += ["if(many(argc)!=(300*(argc+1+(argc&1)*3)+299*300/2)*2)return 2;",
              "if(scoped(argc)!=600*argc+599*600/2)return 3; return 0;}"]
    c = d / "stage.c"
    c.write_text("\n".join(lines)+"\n")
    for opt in ("-O0", "-O1", "-O2", "-O3"):
        exe = d / "test"
        sp.run([cc, "-std=gnu23", opt, str(c), "-o", str(exe)], check=True)
        for args in ([], ["one"], ["one","two"]):
            sp.run([str(exe), *args], check=True)

    # A missing lookup after a path longer than the inline buffer must
    # diagnose, not reuse an earlier candidate or dereference freed storage.
    bad = d / "missing.c"
    bad.write_text("struct D { " + "struct {"*20 + "int good;" + "};"*20 +
                   "}; int f(struct D *p){return p->missing;}\n")
    r=sp.run([cc,"-std=gnu23","-fsyntax-only",str(bad)],capture_output=True,text=True)
    assert r.returncode and "unknown field 'missing'" in r.stderr,r.stderr
