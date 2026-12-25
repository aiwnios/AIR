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
