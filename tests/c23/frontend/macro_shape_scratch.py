#!/usr/bin/env python3
"""Exercise nested macro scratch checkout and deep declarator spill."""
import pathlib
import subprocess as sp
import sys
import tempfile

cc=sys.argv[1]
with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    lines=["#define ZERO() 17", "#define ID(x) (x)",
           "#define PAIR(x,y) ((x)+(y))",
           "#define MANY(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p) (a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p)",
           "#define SEVEN(a,b,c,d,e,f,g) (a+b+c+d+e+f+g)",
           "#define EIGHT(a,b,c,d,e,f,g,h) (a+b+c+d+e+f+g+h)",
           "#define SAVED(x) (x+2)",
           '#pragma push_macro("SAVED")',
           "#undef SAVED",
           "#define SAVED(x) (x+100)"]
    lines += [f"#define M{i}(x) ((x)+{i})" for i in range(600)]
    lines += ['#pragma pop_macro("SAVED")', "int main(void) {"]
    # Checked-out outer arguments survive nested expansions using both
    # the small-block cache and heap fallback.
    lines += ["if(PAIR(ID(ZERO()), SAVED(M599(3)))!=621)return 1;",
              "if(PAIR(SEVEN(1,2,3,4,5,6,7), EIGHT(1,2,3,4,5,6,7,8))!=64)return 2;",
              "if(MANY(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,PAIR(8,8))!=136)return 3;"]
    # A pointer chain with >2+8+8 operations spills into multiple blocks;
    # every shape is consumed before the declaration returns.
    for n in (1,2,3,10,11,19,24):
        lines += [f"int {'*'*n}p{n}=0;", f"if(p{n})return 4;"]
    # Nested function-pointer parameter declarators retain their own chain
    # while the enclosing signature is still being parsed.
    lines += ["int (*(*f)(int (*)(int *, int **)))(int ***)=0;",
              "if(f)return 5; return 0;}"]
    src=d/"scratch.c";src.write_text("\n".join(lines)+"\n")
    for opt in ("-O0","-O2","-O3"):
        exe=d/"test"
        sp.run([cc,"-std=gnu23",opt,str(src),"-o",str(exe)],check=True)
        sp.run([str(exe)],check=True)

    # An optimized lookup must still distinguish operators, ordinary
    # reserved-looking identifiers, redefined macros and short prefixes.
    src.write_text("""\
#define CALL(x) x
#define EMPTY
#define _Purple 8
#define __attribute_like 19
#define __h 3
#define __i 4
#define __V 5
#define __P 6
#define COUNTER() __COUNTER__
#define ARG(...) 1 __VA_OPT__(+__VA_ARGS__)
#if !__has_include("scratch.c")
#error expected our own source
#endif
#line 45 "scratch-virtual.c"
static_assert(__LINE__==45);
static_assert(CALL(_Purple+__attribute_like+__h+__i+__V+__P)==45);
static_assert(COUNTER()==0 && COUNTER()==1 && ARG(2)==3);
typedef int Aligned __attribute__((aligned(16)));
static_assert(_Alignof(Aligned)==16);
int f(int, char *);
int main(void) { return 0; }
""")
    sp.run([cc,"-std=gnu23","-fsyntax-only",str(src)],check=True)
    for definition,expected in [("-D1=2\n/*","unterminated block comment"),
                                ("-D1=2","#define expects an identifier")]:
        result=sp.run([cc,"-E","-P",definition,str(src)],capture_output=True,text=True)
        if result.returncode==0 or expected not in result.stderr:
            raise AssertionError((definition,expected,result.stderr))
    src.write_text("#define __THROW\nextern int x __THROW;\n")
    output=sp.check_output([cc,"-E","-P",str(src)],text=True)
    if "extern int x ;" not in output:
        raise AssertionError(("empty macro whitespace",output))
    # Exercise the inline conditional stack's heap spill and unwind, while
    # a saved definition survives many later macro arena allocations.
    src.write_text('#define ARENA_SAVED 7\n#pragma push_macro("ARENA_SAVED")\n'
                   '#undef ARENA_SAVED\n#define ARENA_SAVED 8\n' +
                   ''.join(f'#define ARENA_M{i}(x) ((x)+{i})\n' for i in range(900)) +
                   '#if 1\n'*80 + 'int first=ARENA_SAVED;\n' + '#endif\n'*80 +
                   '#pragma pop_macro("ARENA_SAVED")\nint second=ARENA_SAVED;\n')
    output=sp.check_output([cc,"-E","-P",str(src)],text=True)
    if "int first=8;" not in output or "int second=7;" not in output:
        raise AssertionError(("conditional spill / saved macro",output))
    dump=sp.check_output([cc,"-E","-dM",str(src)],text=True)
    if "#define ARENA_SAVED 7" not in dump or "#define ARENA_M899(x)" not in dump:
        raise AssertionError(("macro dump after arena spill",dump))
    src.write_text("int foo(unknown_type *);\n")
    if sp.run([cc,"-std=c23","-fsyntax-only",str(src)],capture_output=True).returncode==0:
        raise AssertionError("an undeclared parameter type was accepted")

    # A replacement may end with a function macro name or even its opening
    # parenthesis. The argument then continues in caller storage. Exercise
    # both sides of typical expansion-buffer boundaries; neither argument
    # delimiters nor #/__VA_OPT__ may modify the shared caller spelling.
    for count in (1, 254, 255, 256, 257, 1025):
        words = " ".join(f"x{i}" for i in range(count))
        src.write_text(
            "#define ID(x) x\n#define ALIAS ID\n#define OPEN ID(\n"
            "#define TWICE(x) x x\n#define ARG(...) __VA_OPT__(__VA_ARGS__)\n"
            "#define SECOND(x,y) y\n#define CAT(x,y) x##y\n"
            f'ALIAS({words})\nOPEN {words})\nSECOND((x,y),{words})\n'
            "TWICE(__COUNTER__) ARG(__COUNTER__) __COUNTER__\n"
            "ID(CAT(,start) CAT(end,) CAT(,))\n"
        )
        out = sp.check_output([cc, "-std=c23", "-E", "-P", str(src)], text=True)
        assert out.split() == words.split() * 3 + ["0", "0", "1", "2", "start", "end"], count

    # Substitution must prescan in *first-use* order, exactly once per
    # referenced argument, never for an unused argument. A later caller
    # token may complete the function call that a parameter supplies.
    src.write_text(
        "#define SHUFFLE(ignore,b,c) c b c\n"
        "#define APPLY(f,x) f(x)\n#define ID(x) x\n#define OPEN ID(\n"
        "#define LAST(a,b,c) a b c\n#define STR(x) %:x\n"
        "#define CAT(x,y) x %:%: y\n"
        "SHUFFLE(__COUNTER__,__COUNTER__,__COUNTER__) __COUNTER__\n"
        "APPLY(ID,42) OPEN 7) LAST(left,,right) STR(a  b) CAT(fi,nal)\n"
    )
    out = sp.check_output([cc, "-std=c23", "-E", "-P", str(src)], text=True)
    assert out.split() == ["0","1","0","2","42","7","left","right",'"a','b"',"final"], out

    # Crossing the inline-argument limit must not change first-use order,
    # even with repeated/empty/unused arguments and nested function calls.
    src.write_text(
        "#define FOUR(a,b,c,d) d b d b a c\n"
        "#define FIVE(a,b,c,d,e) e b e c d\n#define PASS(x) x\n"
        "FOUR(__COUNTER__,__COUNTER__,,__COUNTER__)\n"
        "FIVE(__COUNTER__,PASS(__COUNTER__),,__COUNTER__,PASS(__COUNTER__)) __COUNTER__\n"
    )
    out = sp.check_output([cc, "-std=c23", "-E", "-P", str(src)], text=True)
    assert out.split() == ["0","1","0","1","2","3","4","3","5","6"], out

    # Push snapshots of both undecoded and decoded definitions. The
    # replacement's first-use plan must remain correct when pop restores
    # the header, even after the original plan was prepared in between.
    src.write_text(
        '#define ORDER(a,b,c) c a c\n#pragma push_macro("ORDER")\n'
        'ORDER(__COUNTER__,__COUNTER__,__COUNTER__)\n'
        '#undef ORDER\n#define ORDER(a,b,c) b b\n'
        'ORDER(__COUNTER__,__COUNTER__,__COUNTER__)\n'
        '#pragma pop_macro("ORDER")\n'
        'ORDER(__COUNTER__,__COUNTER__,__COUNTER__)\n'
        '#pragma push_macro("ORDER")\n#undef ORDER\n'
        '#pragma pop_macro("ORDER")\n'
        'ORDER(__COUNTER__,__COUNTER__,__COUNTER__) __COUNTER__\n'
    )
    out = sp.check_output([cc, "-std=c23", "-E", "-P", str(src)], text=True)
    assert out.split() == ["0","1","0","2","2","3","4","3","5","6","5","7"], out

    # These are definition-time errors even when the macro is never used.
    # Digraph spellings must take the same validator as '#' and '##'.
    for body, diagnostic in [
        ("F(x) x %:%:", "## at edge"),
        ("F(x) %: 0", "# expects a macro parameter"),
        ("F(...) __VA_OPT__(__VA_OPT__(3))", "__VA_OPT__ cannot be nested"),
    ]:
        src.write_text(f"#define {body}\n")
        p = sp.run([cc,"-std=c23","-E","-P",str(src)],capture_output=True,text=True)
        assert p.returncode and diagnostic in p.stderr, (body, p.stderr)

    # At equal length and private index hash, both spellings must remain
    # distinct. These pairs collide in the little-endian fast identifier
    # index; on another byte order they remain valid spelling tests.
    pairs = [
        ("qptoo", "qsxsk"), ("qaovjkdh", "qnirfgfm"),
        ("qfcxltltxohk", "qieuofxuniyb"),
        ("qpmzktnwhxmyisrt", "qsddbbaqeczuhdoq"),
        ("qvflntuxldhmvkyhtin", "qtqovnnzjpafpcymrrr"),
    ]
    for n in range(2, 33):
        name = "x" * n
        for offset in range(n):
            alternate = name[:offset] + "y" + name[offset + 1:]
            pairs.append((name, alternate))
    lines = []
    for left, right in pairs:
        lines.extend([f"#define {left} 42", f"#define {right} 17",
                      f"#if {left} != 42 || {right} != 17", "#error identifier alias",
                      "#endif", f"#undef {left}", f"#undef {right}"])
    src.write_text("\n".join(lines) + "\n")
    sp.run([cc, "-std=c23", "-E", "-P", str(src), "-o", str(d / "ident.i")], check=True)
