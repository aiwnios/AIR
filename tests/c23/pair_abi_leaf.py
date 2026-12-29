"""Cross-TU SysV register pairs, including padding and rejected escapes."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

air, gcc = (str(Path(x).resolve()) for x in sys.argv[1:3])
header = """
typedef unsigned long U;
typedef struct { U key; int delta; unsigned char tag; signed char bias; unsigned short rank; } Row;
typedef struct { U key; unsigned char tag; } Padded;
typedef struct { U low, high; } Words;
typedef struct { U key; volatile int v; } Volatile;
typedef struct { U key; _Atomic int v; } Atomic;
typedef struct { double x; U y; } Mixed;
Row choose(Row,Row);
Padded pick(Padded,Padded);
Words third(Words,Words,Words);
Words pressure(Words,Words,Words);
Words stack(Words,Words,Words,Words);
Words edit(Words);
Words identity(Words);
Words escape(Words);
Volatile qualified(Volatile);
Atomic atomic_field(Atomic);
Mixed mixed(Mixed);
void mutate(U *);
"""
defs = """
Row choose(Row a, Row b) {
    if (a.delta < b.delta || a.bias > b.bias) return a;
    if (a.rank == b.rank || a.tag < b.tag || b.key == a.key) return b;
    return (Row){.key=0xabcdef0123456789UL,.bias=-12,.rank=55000,.delta=-32};
}
Padded pick(Padded x, Padded y) {
    if (!x.tag) return y;
    if (!y.tag) return x;
    return (Padded){.tag=239};
}
Words third(Words x, Words y, Words z) {
    if (!z.high) return x;
    if (x.low < y.high) return z;
    return y;
}
Words pressure(Words x, Words y, Words z) {
    if ((x.low+y.high)*(x.high^z.low)+(z.high-y.low)*(x.high|y.high) >
        ((x.high*z.high)^(x.low*y.low))) return z;
    if ((x.low+y.low)^(x.high+z.high)) return y;
    return x;
}
Words stack(Words a, Words b, Words c, Words d) { if (d.high) return d; return c; }
/* Its entry also contains argument bindings. The terminal-only return
   fold must decline, leaving both memory result stores live. */
Words identity(Words a) { return a; }
Words edit(Words a) { a.high ^= a.low; return a; }
Words escape(Words a) { mutate(&a.high); return a; }
Volatile qualified(Volatile a) { return a; }
Atomic atomic_field(Atomic a) { return a; }
Mixed mixed(Mixed a) { return a; }
"""
main = """
extern int printf(const char *,...);
void mutate(U *x) { *x += 877; }
int main(void) {
    U h=17;
    for (unsigned i=0;i<8192;i++) {
        U x=h*6364136223846793005UL+i, y=x^(x>>17);
        Row a={x,x>>15,x,x>>8,x>>40}, b={y,y>>18,y,y>>12,y>>45};
        Row r=choose(a,b);
        Padded p=pick((Padded){x,i%2},(Padded){y,i%3});
        Words w={x,y}, t={~x,~y}, z={h,x}, q=third(w,t,z), u=stack(z,w,t,q);
        h=(h*31+r.key)^r.delta^((U)r.tag<<23)^((U)r.bias<<31)^r.rank^p.key^p.tag;
        Words same=identity(w);
        h+=pressure(w,t,z).high;
        h^=u.low+q.high+edit(w).high+escape(t).high+same.low+same.high;
        h+=qualified((Volatile){x,i}).v+mixed((Mixed){1.25,y}).y;
    }
    printf("%016lx\\n",h);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)

    def run(*cmd):
        return sp.check_output(cmd, cwd=d, text=True)

    (d / "defs.c").write_text(header + defs)
    (d / "main.c").write_text(header + main)
    run(gcc, "-O2", "main.c", "defs.c", "-o", "ref")
    want = run("./ref")
    for opt in ("-O2", "-O3"):
        for caller, callee in ((air, gcc), (gcc, air), (air, air)):
            run(caller, opt, "-c", "main.c", "-o", "main.o")
            run(callee, opt, "-c", "defs.c", "-o", "defs.o")
            run(gcc, "main.o", "defs.o", "-o", "test")
            assert run("./test") == want, (caller, callee, opt)
        for name in ("pick", "choose"):
            asm = run("objdump", "-d", "--disassemble=" + name, "defs.o")
            assert "<" + name + ">:" in asm and not re.search(r"%[er](bp|sp)|\bpush", asm), asm

    # An expensive expression with six incoming words should keep the
    # conventional frame. Check the actual code against the opt-out.
    pressure = defs[defs.index("Words pressure("):defs.index("Words stack(")]
    (d / "pressure.c").write_text(header + pressure)
    for opt in ("-O2", "-O3"):
        for suffix, flags in [("default", []), ("off", ["--no-air-c-direct-scalar-homes"])]:
            run(air, opt, *flags, "-c", "pressure.c", "-o", suffix + ".o")
            run("objcopy", "-O", "binary", "-j", ".text", suffix + ".o", suffix)
        assert (d / "default").read_bytes() == (d / "off").read_bytes() != b""
    for flags, enabled in [(("-O2",), True), (("-O3",), True), (("-O0",), False),
                           (("-O2", "--no-air-c-direct-scalar-homes"), False),
                           (("-O2", "-fasynchronous-unwind-tables"), False)]:
        run(air, *flags, "-fverbose-asm", "-S", "defs.c", "-o", "out.s")
        got = set(re.findall(r"AIR pair ABI leaf (\w+):", (d / "out.s").read_text()))
        assert got == ({"choose", "pick", "third", "identity"} if enabled else set()), (flags, got)
print("SysV pair ABI checks passed", want.strip())
