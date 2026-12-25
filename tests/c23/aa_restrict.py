#!/usr/bin/env python3
"""Exercise the actual on/off/default alias policy through the native driver."""
import pathlib
import re
import subprocess as sp
import sys
import tempfile


# Compile f on its own: a same-TU caller could inline or fold away the access
# that the native executable is meant to check.
FIXTURES = {
    "disjoint": (
        "int f(int *restrict a,int *restrict b){int x=*a; *b=42; return x+*a;}",
        "extern int f(int *,int *);",
        "int p=n,q=0; if(f(&p,&q)!=2*n || p!=n || q!=42) return 1;",
    ),
    "overlap": (
        """unsigned f(unsigned *restrict p){
               unsigned x=*p; *((unsigned char *)p+1)=0; return x+*p;
           }""",
        "extern unsigned f(unsigned *);",
        """unsigned v=(unsigned)n*2654435761u, before=v, after=v;
           ((unsigned char *)&after)[1]=0;
           if(f(&v)!=before+after || v!=after) return 2;""",
    ),
    "escape": (
        "extern void poke(int *); int f(int *restrict a){int x=*a; poke(a); return x+*a;}",
        "extern int f(int *); void poke(int *q){*q=42;}",
        "int p=n; if(f(&p)!=n+42 || p!=42) return 3;",
    ),
    "unknown": (
        "int f(int *a,int *b){int x=*a; *b=42; return x+*a;}",
        "extern int f(int *,int *);",
        """int p=n,q=0; if(f(&p,&p)!=n+42 || p!=42) return 4;
           p=n; if(f(&p,&q)!=2*n || p!=n || q!=42) return 5;""",
    ),
}


def run(*args, cwd):
    return sp.check_output(args, cwd=cwd, text=True, timeout=60)


def main():
    if len(sys.argv) < 2:
        print("usage: aa_restrict.py <aircc> [gcc]", file=sys.stderr)
        return 2
    aircc = str(pathlib.Path(sys.argv[1]).resolve())
    gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"
    on, off = "--air-strict-aliasing", "--no-air-strict-aliasing"
    with tempfile.TemporaryDirectory(prefix="aa-restrict-") as td:
        d = pathlib.Path(td)
        for name, (source, decl, checks) in FIXTURES.items():
            (d/"unit.c").write_text(source+"\n")
            (d/"driver.c").write_text(decl+"\nint main(void){for(int n=-2048;n<2048;n++){"
                                      +checks+"}return 0;}\n")
            run(gcc, "-O2", "unit.c", "driver.c", "-o", "oracle", cwd=d)
            run(d/"oracle", cwd=d)
            for tier in ("-O2", "-O3"):
                code = {}
                for tag, flags in (("default", ()), ("off", (off,)), ("on", (on,)),
                                   ("on-off", (on,off)), ("off-on", (off,on))):
                    run(aircc, tier, *flags, "-c", "unit.c", "-o", "unit.o", cwd=d)
                    code[tag] = (d/"unit.o").read_bytes()
                    if tag in ("default","off","on"):
                        run(gcc, "-O2", "driver.c", "unit.o", "-o", "verify", cwd=d)
                        run(d/"verify", cwd=d)
                    if name == "disjoint" and tag in ("off","on"):
                        dis = run("objdump", "-d", "--no-show-raw-insn", "--disassemble=f",
                                  "unit.o", cwd=d)
                        # f has only two memory objects and one store. Count
                        # memory-source instructions, not symbol/debug text.
                        loads = re.findall(r"\b(?:mov\w*|add\w*)\s+\([^)]*\),", dis)
                        assert len(loads) == (2 if tag=="off" else 1), (tier,tag,dis)
                assert code["default"]==code["on"]==code["off-on"], (name,tier,"default/on")
                assert code["off"]==code["on-off"], (name,tier,"last negative")
                if name in ("escape","unknown"):
                    assert code["off"]==code["on"], (name,tier,"unexpected forwarding")
    print("aa_restrict: explicit off/on, O2/O3 defaults and 4096 inputs per fixture passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
