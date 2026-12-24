#!/usr/bin/env python3
"""Lossless source, PP provenance and real typed C frontend integration."""
import json
import pathlib
import subprocess
import sys
import tempfile

fmt, frontend, cc = map(str, sys.argv[1:4])

def run(args, data=None, expected=0):
    p = subprocess.run(args, input=data, capture_output=True, timeout=30)
    assert p.returncode == expected, (args, p.returncode, p.stderr.decode(errors='replace'))
    return p.stdout

with tempfile.TemporaryDirectory() as work:
    root = pathlib.Path(work)
    original = root / 'original.c'
    formatted = root / 'formatted.c'
    source = b'''#define S(x) #x
#define PASS(x) x
#define CAT(a,b) a##b
#define SET(x) do { \\
  x = 4; \\
} while (0)
extern int puts(const char *);
/* keep this comment */
int f(int x,int y){int a=1; if(x>0){a=x+y;}else{a=0;}return a;}
int main(void){int q=0;SET(q);const char *v=S(foo+bar);puts(v);puts(S(PASS(a + b)));return f(q,2)!=6 || CAT(q, )!=4;}
'''
    original.write_bytes(source)
    for switches in ([], ['--semantic']):
        out = run([fmt, *switches, str(original)])
        assert out != source and b'/* keep this comment */' in out
        assert b'S(foo+bar)' in out and b'S(PASS(a + b))' in out
        assert b'#define SET(x) do { \\\n  x = 4; \\\n} while (0)' in out
        formatted.write_bytes(out)
        assert run([fmt, *switches, str(formatted)]) == out
        run([fmt, *switches, '--check', str(original)], expected=1)
        run([fmt, *switches, '--check', str(formatted)])
        for p in (original, formatted):
            # The frontend actually parses both versions independently.
            run([frontend, '-fsyntax-only', str(p)])
            binary = root / 'program'
            run([cc, '-std=gnu11', str(p), '-o', str(binary)])
            assert run([str(binary)]) == b'foo+bar\nPASS(a + b)\n'
        if switches:
            assert b'int f(int x, int y) {' in out and b'if (x > 0) {' in out
            assert b'a = x + y;' in out
    records = [json.loads(x) for x in run([fmt,'--semantic-tokens', str(original)]).splitlines()]
    raw = {x['id']:x for x in records if x['view']=='lex'}
    assert all(x['trivia_begin']<=x['begin']<x['end'] for x in raw.values())
    assert all(x['matching'] in raw for x in raw.values() if 'matching' in x)
    assert any(x['view']=='pp' and x['raw_id'] is None and x['spelling']=='"foo+bar"' for x in records)
    assert any(x['view']=='parse' and x['end_pp']>x['first_pp'] for x in records)
    assert any(x['view']=='semantic' and x['name']=='f' for x in records)
    assert any(x['view']=='semantic' and x['name']=='a' and x['scope']=='local' and x['owner']=='f' for x in records)
    assert any(x['view']=='semantic' and x['name']=='x' and x['scope']=='parameter' and x['owner']=='f' for x in records)
    assert any(x['view']=='semantic_expr' and x.get('type_bits')==32 for x in records)
    # Real parser body events, nested controls with dangling else, case labels,
    # record/enum declarations and initializer designators. Only verified
    # nested control bodies receive new compound-statement braces.
    layout = root/'layout.c'
    layout.write_bytes(b"""#define P(x) ((x)>0)
#define STR(x) #x
extern int puts(const char *);
typedef struct{int x;int y;} Pair;
enum{A,B,C};
static Pair pairs[]={{.x=1,.y=2},{.x=3,.y=4}};
int f(int x){int a=0;
for(int i=0;i<2;++i)if(P(i))a+=i;else if(i==0)a--;else a++;
while(x>0)if(P(x))x--;else break;
do x++;while(x<3);
switch(x){case A: a++;break;case B:case C: a+=2;break;default:goto out;}
out:return a;
}
int main(void){puts(STR(foo+bar)); return f(4)!=0 || pairs[1].y!=4;}
""")
    out = run([fmt,'--semantic',str(layout)])
    assert b'typedef struct {\n  int x;\n  int y;\n} Pair;' in out
    assert b'enum { A, B, C };' in out
    assert b'{{.x = 1, .y = 2}, {.x = 3, .y = 4}};' in out
    assert b'for (int i = 0; i < 2; ++i) {\n    if (P(i))\n      a += i;\n    else if (i == 0)\n      a--;\n    else\n      a++;\n  }\n  while (x > 0) {' in out
    assert b'  do\n    x++;\n  while (x < 3);' in out
    assert b'  switch (x) {\n  case A:\n    a++;\n    break;\n  case B:\n  case C:' in out
    assert b'\nout:\n  return a;' in out
    assert b'STR(foo+bar)' in out
    formatted.write_bytes(out)
    assert run([fmt,'--semantic',str(formatted)])==out
    run([fmt,'--semantic','--check',str(layout)],expected=1)
    run([fmt,'--semantic','--check',str(formatted)])
    for source_path in (layout,formatted):
        run([frontend,'-fsyntax-only',str(source_path)])
        binary=root/'layout_test'
        run([cc,'-std=gnu11',str(source_path),'-o',str(binary)])
        assert run([str(binary)])==b'foo+bar\n'
    # Nested scope/else binding, real do-tail versus an unrelated while,
    # and conservative no-rewrite controls for conditional/macro source.
    nested = root/'nested.c'
    nested.write_bytes(b"""#define IF(z) if(z)
#define RUN(z) while(z) --z;
int f(int a,int b){int x=0;
if(a) if(b)x=1;else x=2;
if(a) while(b>0)b--;else x+=4;
for(int i=0;i<2;++i) for(int j=0;j<2;++j) if(i!=j)x++;
do if(b)x++;else x--;while(++b<3);
while(x<3)x++;
if(a) IF(b)x++;
if(a) RUN(b)
if(a)
#if ENABLE
while(b>0)b--;
#else
while(b>1)b--;
#endif
return x+b;
}
extern int printf(const char *,...);
int main(void){for(int a=0;a<2;a++)for(int b=0;b<4;b++)printf("%d ",f(a,b));}
""")
    oracle = None
    for macro in ('0','1'):
        out = run([fmt,'--semantic','-DENABLE='+macro,str(nested)])
        assert b'if (a) {\n    if (b)\n      x = 1;\n    else\n      x = 2;\n  }' in out
        assert b'if (a) {\n    while (b > 0)\n      b--;\n  } else\n    x += 4;' in out
        assert b'for (int i = 0; i < 2; ++i) {\n    for (int j = 0; j < 2; ++j) {\n      if (i != j)\n        x++;\n    }\n  }' in out
        assert b'do {\n    if (b)\n      x++;\n    else\n      x--;\n  } while (++b < 3);\n  while (x < 3)\n    x++;' in out
        assert b'if (a) {\n    IF' not in out and b'if (a) {\n    RUN' not in out
        assert b'if (a)\n#if ENABLE' in out
        formatted.write_bytes(out)
        assert run([fmt,'--semantic','-DENABLE='+macro,str(formatted)])==out
        for source_path in (nested,formatted):
            run([frontend,'-fsyntax-only','-DENABLE='+macro,str(source_path)])
            binary=root/'nested_test'
            run([cc,'-std=gnu11','-DENABLE='+macro,str(source_path),'-o',str(binary)])
            result=run([str(binary)])
            if source_path==nested: oracle=result
            else: assert result==oracle
    # Hosted semantic mode locates bundled/system headers without -I flags.
    hosted = root/'hosted.c'
    hosted.write_bytes(b'#include <ctype.h>\nint f(int x){if(x>0 && isspace(x))return 1;return 0;}\n')
    hosted_out=run([fmt,'--semantic',str(hosted)])
    assert b'if (x > 0 && isspace(x))\n    return 1;' in hosted_out
    # The 80-column budget packs long flat tables instead of an entry per
    # line. Nested rows and explicit blank groups survive the same pass.
    style=root/'style.c'
    style.write_bytes(b"""#define STR0(x) #x
#define STR(x) STR0(x)
#if 1
# define A 1
# define LONGER 2
# define OBJ (3)
# define FN(x) ((x)+1)
# define CONT(if) \\
 # if
# define LAST 7
#endif
extern int puts(const char *);
static int ones[512] = {
"""+b'1,\n'*512+b"""};
static int matrix[2][4] = {
{1,2,3,4},
{5,6,7,8},
};
static int grouped[] = {1,2,3,

4,5,6};
static int*pointer(int* x){return x;}
static int long_arguments(int x,int y,int z,int w,int a,int b,int c,int d,int e,int f,int g,int h,int i){if(x>0 && y>0 && z>0 && w>0 && a>0 && b>0 && c>0 && d>0 && e>0 && f>0 && g>0 && h>0 && i>0)return 5;return 0;}
static int assembly(int x){__asm__ volatile("" : "+r"(x) : : "memory");return x;}
int main(void){int sum=0;for(int i=0;i<512;i++)sum+=ones[i];puts(STR(A+FN(3)));puts(CONT(ok));return sum!=512||matrix[1][3]!=8||grouped[5]!=6||*pointer(&sum)!=512||assembly(3)!=3||LONGER!=2||OBJ!=3||LAST!=7;}
""")
    out=run([fmt,'--semantic',str(style)])
    lines=out.splitlines(); array_start=lines.index(b'static int ones[512] = {'); array_end=lines.index(b'};',array_start)
    assert 18<=array_end-array_start-1<=30 and all(len(l)<=80 for l in lines[array_start:array_end+1])
    assert b'{1, 2, 3, 4},\n  {5, 6, 7, 8},' in out
    assert b'3,\n\n  4, 5, 6' in out
    assert b'#  define A ' in out and b'#  define LONGER ' in out and b'#  define LAST 7' in out
    assert b'# define CONT(if) '+bytes([92,10])+b' # if' in out
    assert b'\n\nstatic int *pointer(int *x) {' in out
    assert b'__asm__ volatile(""\n' in out and b': "+r"(x)\n' in out and b': "memory");' in out
    formatted.write_bytes(out)
    assert run([fmt,'--semantic',str(formatted)])==out
    for source_path in (style,formatted):
        run([frontend,'-fsyntax-only',str(source_path)])
        binary=root/'style_test'
        run([cc,'-std=gnu11',str(source_path),'-o',str(binary)])
        result=run([str(binary)])
        if source_path==style: oracle=result
        else: assert result==oracle
    lint=root/'lint.c'
    lint.write_bytes(b'int f(int x){\n if (x=2)\n   x++;\n   x--;\n return x;\n}\n')
    p=subprocess.run([fmt,'--semantic','--check',str(lint)],capture_output=True,timeout=30)
    assert p.returncode==1 and b'assignment in condition' in p.stderr and b'indented like the unbraced body' in p.stderr
    # Token spelling and physical source bytes are distinct, including line splices.
    crlf = b'\xef\xbb\xbf#define M(x) x \\\r\n + 1\r\nint main(void){int a=1; return M(a);}\r\n'
    out = run([fmt, '-'], crlf)
    assert out.startswith(b'\xef\xbb\xbf#define M(x) x \\\r\n + 1\r\n')
    assert run([fmt, '-'], out)==out
    malformed = b'int f(void) {\n#if A\n{\n#endif\nreturn 1;\n}\n'
    assert run([fmt,'-'], malformed)==malformed
    original.chmod(0o640)
    run([fmt,'--write',str(original)])
    assert original.stat().st_mode & 0o777 == 0o640
    run([fmt,'--check',str(original)])
    link = root/'link.c'
    link.symlink_to(formatted)
    formatted.write_bytes(source)
    p=subprocess.run([fmt,'--write',str(link)],capture_output=True)
    assert p.returncode and formatted.read_bytes()==source
print('AIRbrush roundtrip, macro, typed provenance, execution and atomic-write controls passed')
