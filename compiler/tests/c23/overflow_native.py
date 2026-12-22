#!/usr/bin/env python3
"""Verify native GNU checked arithmetic against Python integers and GCC."""
import argparse
from pathlib import Path
import random
import subprocess
import tempfile

WORD = (1 << 64) - 1
OPS = ("add", "sub", "mul")
# Each combination describes (precision, signed), independently for both
# operands and the result; sizes deliberately straddle both limb boundaries.
SMALL, B9, U9, I32, B33, I64, U64, B65, U65, I97, U97, I128, U128 = (
    (8, True), (9, True), (9, False), (32, True), (33, True), (64, True),
    (64, False), (65, True), (65, False), (97, True), (97, False), (128, True), (128, False),
)
SHAPES = (
    (SMALL, SMALL, SMALL), (SMALL, U9, B9), (U9, U9, U9), (I32, B9, SMALL),
    (I32, I64, I32), (I32, U64, U64), (I64, U64, I64), (U64, I64, SMALL),
    (U64, U64, U64), (I64, I64, I64), (B33, U64, B33),
    (U64, I64, U65), (U64, U64, I128), (B65, U65, B65), (U65, U65, B9),
    (I97, U97, I97), (U97, U97, U97), (I97, I128, I32), (U128, U128, U128),
    (I128, I128, I128), (I128, U128, U128), (I128, U128, I128), (U128, I128, U65),
)


def storage(shape):
    bits, signed = shape
    return (("signed " if signed else "unsigned ") + {8:"char",32:"int",64:"long"}[bits]
            if bits in (8,32,64)
            else ("signed " if signed else "unsigned ") + f"_BitInt({bits})")


def limbs(n):
    return n & WORD, (n >> 64) & WORD


def mask(shape):
    return (1 << shape[0]) - 1


def bounds(shape):
    bits, signed = shape
    return (-(1 << (bits-1)), (1 << (bits-1))-1) if signed else (0, (1 << bits)-1)


def candidates():
    code = ["""
#define JOIN_(a,b) a##b
#define JOIN(a,b) JOIN_(a,b)
typedef unsigned __int128 Raw;
static unsigned calls[3];
static volatile signed char narrow;
static int left(void){++calls[0];return -4;}
static unsigned long right(void){++calls[1];return 4096;}
static volatile signed char *address(void){++calls[2];return &narrow;}
int JOIN(PREFIX,sequencing)(void){
    int old=7;
    int overflow=__builtin_sub_overflow(left(),right(),address());
    if(!overflow||narrow!=-4||calls[0]!=1||calls[1]!=1||calls[2]!=1)return 1;
    if(__builtin_mul_overflow(old,9,&old)||old!=63)return 2;
    return 0;
}
"""]
    for i, (l,r,d) in enumerate(SHAPES):
        code.append(f'''
void JOIN(PREFIX,f{i})(const unsigned long *in, unsigned operation, unsigned long *out) {{
    {storage(l)} a=({storage(l)}){("((Raw)in[1]<<64 | in[0])" if l[0]>64 else "in[0]")};
    {storage(r)} b=({storage(r)}){("((Raw)in[3]<<64 | in[2])" if r[0]>64 else "in[2]")};
    volatile {storage(d)} result=0;
    _Bool overflow;
    switch(operation){{
        case 0:overflow=__builtin_add_overflow(a,b,&result);break;
        case 1:overflow=__builtin_sub_overflow(a,b,&result);break;
        default:overflow=__builtin_mul_overflow(a,b,&result);break;
    }}
    Raw raw=(Raw)result;
    out[0]=overflow;
    out[1]=(unsigned long)raw & 0x{limbs(mask(d))[0]:x}ul;
    out[2]=(unsigned long)(raw>>64) & 0x{limbs(mask(d))[1]:x}ul;
}}
''')
    for s, sign in ((0,"s"),(1,"u")):
        for i, width in enumerate(("","l","ll")):
            typ=("unsigned" if s else "signed")+(" int" if not i else " long" if i==1 else " long long")
            for j, op in enumerate(OPS):
                name=f"__builtin_{sign}{op}{width}_overflow"
                code.append(f'''
void JOIN(PREFIX,g{s*9+i*3+j})(const unsigned long *in, unsigned long *out) {{
    {typ} a=({typ})in[0], b=({typ})in[2], x;
    out[0]={name}(a,b,&x);
    out[1]=(unsigned long)x;
    out[2]=0;
}}''')
    return "".join(code)


def cases(shape, count, seed):
    rng = random.Random(seed)
    (l,r,d) = shape
    def edges(sh):
        lo,hi=bounds(sh)
        return sorted({x for x in (lo,lo+1,hi-1,hi,0,1,-1,2,-2,
                                   (1<<32)-1,1<<32,(1<<64)-1,1<<64)
                       if lo<=x<=hi})
    for a in edges(l):
        for b in edges(r):
            yield a,b
    lo,hi=bounds(l);lo2,hi2=bounds(r)
    for i in range(count):
        a,b=rng.randint(lo,hi),rng.randint(lo2,hi2)
        if i%4==0:b=rng.randint(max(lo2,-3),min(hi2,3))
        elif i%4==1:a=rng.randint(max(lo,-3),min(hi,3))
        yield a,b


def oracle(count, ref):
    source = ["#include <stdio.h>\n"]
    if ref:
        source.append(r"""
/* Released GCC through 16.2 can miss overflow for (2^64-1) * 2^64
   into signed _BitInt(65). Independently check this exact false negative
   with an unsigned 128-bit product, which fits and needs no overflow builtin.
   No exception applies to AIR, to other operands, or to the stored bits. */
static int gcc_mixed_65_overflow(const unsigned long *in, const unsigned long *got,
                                 const unsigned long *expected) {
    if (in[0] != ~0ul || in[1] || in[2] || in[3] != 1 || got[0] != 0 ||
        expected[0] != 1 || got[1] != expected[1] || got[2] != expected[2])
        return 0;
    unsigned __int128 product = (unsigned __int128)in[0] * ((unsigned __int128)in[3] << 64);
    unsigned long hi = (unsigned long)(product >> 64);
    return hi != 0 && (unsigned long)product == expected[1] && (hi & 1) == expected[2];
}
""")
    for prefix in ("air_","gcc_") if ref else ("air_",):
        for i in range(len(SHAPES)):
            source.append(f"void {prefix}f{i}(const unsigned long *,unsigned,unsigned long *);\n")
        source.append(f"int {prefix}sequencing(void);\n")
        for i in range(18):
            source.append(f"void {prefix}g{i}(const unsigned long *,unsigned long *);\n")
    funcs = ("air_","gcc_") if ref else ("air_",)
    source += ["int main(void){unsigned long r[3];\n"]
    source += [f"if({prefix}sequencing())return 3;\n" for prefix in funcs]
    total = 0

    def cwords(data):
        return ",".join(f"0x{x:x}ul" for x in data)

    for i,shape in enumerate(SHAPES):
        lo,hi=bounds(shape[2]); data=[]
        for a,b in cases(shape,count,0xC230+i):
            vals=[a+b,a-b,a*b]
            data.append("{{"+cwords(limbs(a)+limbs(b))+"},{"+
                        ",".join("{"+cwords((int(not lo<=v<=hi),)+limbs(v&mask(shape[2])))+"}"
                                 for v in vals)+"}},\n")
        total+=len(data)*3
        source += ['{static const struct {unsigned long in[4], out[3][3];} data[]={\n',
                   *data, "};\nfor(unsigned n=0;n<sizeof(data)/sizeof(data[0]);n++){\n",
                   "for(unsigned op=0;op<3;op++){\n"]
        for prefix in funcs:
            source.append(f"{prefix}f{i}(data[n].in,op,r);\n")
            if prefix == "gcc_" and shape == (B65, U65, B65):
                source.append(r"""
if (op == 2 && r[0] != data[n].out[op][0] && gcc_mixed_65_overflow(data[n].in, r, data[n].out[op])) {
    fputs("GCC mixed 65-bit multiply false negative: checked the exact 128-bit product instead\n", stderr);
    r[0] = 1;
}
""")
            source += [f'for(unsigned j=0;j<3;j++)if(r[j]!=data[n].out[op][j]){{fprintf(stderr,'
                       f'"{prefix} generic {i} case %u op %u word %u: got %lx expected %lx\\n",'
                       f'n,op,j,r[j],data[n].out[op][j]);return 1;}}\n']
        source.append("}}}\n")
    for s in (0,1):
        for i,bits in enumerate((32,64,64)):
            ty=(bits,not s);lo,hi=bounds(ty)
            for op in range(3):
                n=s*9+i*3+op
                for a,b in cases((ty,ty,ty),8,0xFF00+n):
                    v=(a+b,a-b,a*b)[op]
                    result=v&mask(ty)
                    if ty[1] and result>>(bits-1):result|=WORD^mask(ty)
                    total+=1
                    source.append("{ unsigned long w[]={"+cwords(limbs(a)+limbs(b))+"};\n")
                    for prefix in funcs:
                        source.append(f'{prefix}g{n}(w,r); if(r[0]!={int(not lo<=v<=hi)} || r[1]!=0x{result:x}ul)'
                                      f'{{fprintf(stderr,"{prefix} typed {n} failed\\n");return 2;}}\n')
                    source.append("}\n")
    source.append("return 0;}\n")
    return "".join(source),total


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to native aircc")
    parser.add_argument("--gcc", default="gcc", help="reference compiler and linker")
    parser.add_argument("--oracle-only", action="store_true", help="skip GCC compilation of candidate operations")
    parser.add_argument("--random", type=int, default=128)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-overflow-native-") as directory:
        root=Path(directory)
        (root/"ops.c").write_text(candidates(),encoding="ascii")
        h,total=oracle(args.random,not args.oracle_only)
        (root/"oracle.c").write_text(h,encoding="ascii")

        def run(*cmd):
            subprocess.run(cmd, check=True, cwd=root)

        run(args.gcc,"-O2","-c","oracle.c","-o","oracle.o")
        for opt in ("-O0","-O2"):
            run(args.cc,"-std=gnu23",opt,"-DPREFIX=air_","-c","ops.c","-o","air.o")
            objects=["oracle.o","air.o"]
            if not args.oracle_only:
                run(args.gcc,"-std=gnu23",opt,"-DPREFIX=gcc_","-c","ops.c","-o","gcc.o")
                objects.append("gcc.o")
            run(args.gcc,*objects,"-o","test")
            run(root/"test")
            print(f"{opt}: {total} cases matched Python" + (" and GCC" if not args.oracle_only else ""))


if __name__=="__main__":
    main()
