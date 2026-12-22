"""Whole volatile records fail closed, without rejecting qualified member accesses."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile


cc = Path(sys.argv[1]).resolve()
objdump = shutil.which("objdump")
if not objdump:
    sys.exit(77)

TYPES = """
typedef unsigned long U;
struct pair { U a,b; };
struct outer { struct pair inner; };
struct big { U data[17]; };
union word { U bits; double fp; };
"""
NEGATIVES = {
    "dest": ("void f(volatile struct pair *p, const struct pair *q) { *p=*q; }", "stores"),
    "source": ("void f(struct pair *p, const volatile struct pair *q) { *p=*q; }", "reads"),
    "initializer": ("U f(const volatile struct pair *p) { struct pair x=*p; return x.a; }", "reads"),
    "discard": ("U f(const volatile struct pair *p) { (void)*p; return 42; }", "reads"),
    "bare": ("U f(const volatile struct pair *p) { *p; return 42; }", "reads"),
    "return": ("struct pair f(const volatile struct pair *p) { return *p; }", "reads"),
    "nested": ("void f(volatile struct outer *p, const struct pair *q) { p->inner=*q; }", "stores"),
    "union": ("U f(const volatile union word *p) { (void)*p; return 42; }", "reads"),
    "big": ("void f(volatile struct big *p, const struct big *q) { *p=*q; }", "stores"),
}
POSITIVE = r"""
U members(volatile struct outer *p) {
  p->inner.a=23;
  (void)p->inner.a;
  return p->inner.a;
}
volatile U *address(volatile struct outer *p) { return &p->inner.b; }
U unevaluated(volatile struct outer *p) { return sizeof *p; }
U union_member(volatile union word *p) { return p->bits; }
void ordinary(struct pair *p, const struct pair *q) { *p=*q; }
int main(void) {
  volatile struct outer v;
  volatile union word u;
  u.bits=29;
  struct pair a={3,5}, b={7,11};
  ordinary(&a,&b);
  return members(&v)!=23 || union_member(&u)!=29 || address(&v)!=&v.inner.b ||
         unevaluated(&v)!=sizeof v || a.a!=7 || a.b!=11;
}
"""


def run(*argv, reject=None):
    p = sp.run(argv, capture_output=True, text=True, timeout=30)
    if reject is not None:
        if p.returncode == 0 or f"whole volatile struct/union {reject} are not implemented" not in p.stderr:
            raise AssertionError((argv, p.returncode, p.stdout, p.stderr))
    elif p.returncode != 0:
        raise AssertionError((argv, p.returncode, p.stdout, p.stderr))
    return p.stdout


def guest_accesses(obj, name):
    text = run(objdump, "-d", "-Mintel", obj)
    m = re.search(rf"<{name}>:\n(.*?)(?:\n\n|\Z)", text, re.S)
    if not m:
        raise AssertionError(f"missing {name}")
    out = []
    for line in m[1].splitlines():
        ins = line.split("\t")[-1].split(None, 1)
        if len(ins) < 2 or not ins[0].startswith("mov"):
            continue
        for i, arg in enumerate(ins[1].split(",")):
            mem = re.fullmatch(r"\s*(\w+) PTR \[([^\]]+)\]\s*", arg)
            if mem and not mem[2].startswith(("rbp", "rsp", "rip")):
                out.append(("read" if i else "write", mem[1]))
    return out


with tempfile.TemporaryDirectory(prefix="air-c23-volatile-record-") as tmp:
    wd = Path(tmp)
    src, obj, exe = (wd/n for n in ("probe.c", "probe.o", "probe"))
    # Covers both the default path and the explicit later private copy rewrite.
    for flags in (("-O0",), ("-O2", "--no-air-c-private-copy-loop"),
                  ("-O2", "--air-c-private-copy-loop")):
        for name, (body, expected) in NEGATIVES.items():
            target = wd/f"rejected-{name}.o"
            src.write_text(TYPES + body + "\n")
            run(cc, *flags, "-c", src, "-o", target, reject=expected)
            if target.exists():
                raise AssertionError(f"published output for unsupported {name}")
        src.write_text(TYPES + POSITIVE)
        for assembler in ("-fno-integrated-as", "-fintegrated-as"):
            run(cc, *flags, assembler, "-c", src, "-o", obj)
            expected = {
                "members": [(k, "QWORD") for k in ("write", "read", "read")],
                "union_member": [("read", "QWORD")], "address": [], "unevaluated": [],
            }
            for name, want in expected.items():
                got = guest_accesses(obj, name)
                if got != want:
                    raise AssertionError((flags, assembler, name, got, want))
            run(cc, obj, "-o", exe)
            run(exe)
print("whole volatile record boundaries: 27 rejects; six exact member-order, address and ordinary-copy executions")
