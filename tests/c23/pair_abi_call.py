"""Private two-word call results, rejected destinations and spill pressure."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

air, gcc = (str(Path(x).resolve()) for x in sys.argv[1:3])
header = """
typedef unsigned long U;
typedef struct { U key; unsigned delta; unsigned char tag; } Row;
typedef struct { U key; volatile unsigned tag; } Vol;
typedef struct { U key; _Atomic unsigned tag; } Atom;
typedef struct { U key; double value; } Mixed;
Row produce(U);
Row varied(U,...);
Vol qualified(U);
Atom atomic_field(U);
Mixed mixed(U);
void mutate(unsigned *);
"""
lib = """
Row produce(U x) { return (Row){x*6364136223846793005UL, x>>15, (x>>7)&15}; }
Row varied(U x,...) { return produce(x); }
Vol qualified(U x) { return (Vol){x, x>>23}; }
Atom atomic_field(U x) { return (Atom){x*73, x}; }
Mixed mixed(U x) { return (Mixed){~x, x&255}; }
void mutate(unsigned *d) { *d ^= 0x12345678; }
"""
unit = """
U select_row(U x, Row *out) {
    for (U j=0;j<13;j++) {
        Row r=produce(x+j*93);
        if (r.tag!=out->tag) *out=r;
    }
    return out->key+out->delta;
}
U pressure(U a,U b,U c,U d,U e,U f,Row *out) {
    U g=a+b,h=b+c,i=c+d,j=d+e,k=e+f,l=f+a;
    for (U t=0;t<7;t++) {
        Row p=produce(a+c+e+t);
        if (p.tag!=out->tag) *out=p;
        a ^= p.key + p.tag + g*h + i*j + k*l + a*c + b*d + e*f;
    }
    return a;
}
U rejected(U x) {
    U acc=0;
    for (U j=0;j<3;j++) {
        Row a=produce(x+j);
        mutate(&a.delta);
        Row b=varied(x+j,x);
        Vol v=qualified(x+j);
        Atom t=atomic_field(x+j);
        Mixed m=mixed(x+j);
        acc+=a.delta+b.tag+v.tag+t.key+m.key;
    }
    return acc;
}
"""
driver = r"""
extern int printf(const char *,...);
U select_row(U,Row *);
U pressure(U,U,U,U,U,U,Row *);
U rejected(U);
int main(void) {
    U h=19;
    Row row={0};
    for (U j=0;j<4096;j++) {
        h+=select_row(h,&row);
        h^=pressure(h,row.key,j,h+j,row.delta,h*j,&row)+rejected(h);
    }
    printf("%016lx\n",h);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)

    def run(*cmd):
        return sp.check_output(cmd, cwd=d, text=True)

    for name, src in (("unit", unit), ("lib", lib), ("driver", driver)):
        (d / (name + ".c")).write_text(header + src)
    run(gcc, "-O2", "unit.c", "lib.c", "driver.c", "-o", "ref")
    want = run("./ref")
    run(gcc, "-O2", "-c", "driver.c", "-o", "driver.o")
    for opt in ("-O2", "-O3"):
        for caller, callee in ((air, gcc), (gcc, air), (air, air)):
            run(caller, opt, "-c", "unit.c", "-o", "unit.o")
            run(callee, opt, "-c", "lib.c", "-o", "lib.o")
            run(gcc, "driver.o", "unit.o", "lib.o", "-o", "test")
            assert run("./test") == want, (caller, callee, opt)

        # The conditional copy to *out stays. Only the initial copy disappears.
        run(air, opt, "--no-air-c-direct-scalar-homes", "-c", "unit.c", "-o", "off.o")
        for name in ("select_row", "pressure", "rejected"):
            actual, baseline = [run("objdump", "-d", "--disassemble=" + name, o)
                                for o in ("unit.o", "off.o")]
            assert "<" + name + ">:" in actual
            expected = 0 if name == "rejected" else 2
            assert baseline.count("movdqu") - actual.count("movdqu") == expected, (actual, baseline)
        if opt == "-O3":
            spills = []
            for flags in ([], ["--no-air-c-direct-scalar-homes"]):
                run(air, opt, *flags, "-S", "-fverbose-asm", "unit.c", "-o", "out.s")
                asm = (d / "out.s").read_text()
                spills.append(int(re.search(r"AIR remat pressure: .*spill_slots=(\d+)", asm)[1]))
            assert spills[0] <= spills[1], spills
print("SysV pair call checks passed", want.strip())
