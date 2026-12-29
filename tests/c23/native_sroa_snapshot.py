"""Private copy snapshots, nested updates, conservative refusals and target gates."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

ON = "--air-c-sroa-snapshot"
OFF = "--no-air-c-sroa-snapshot"
HEADER = r"""
typedef unsigned long U;
typedef struct { U first; struct { U lo, hi; } inner; } Triple;
extern void *memcpy(void *, const void *, U);
"""

CASES = r"""
__attribute__((noinline))
void swap(Triple *a, Triple *b) {
    Triple t = *a;
    *a = *b;
    *b = t;
}
__attribute__((noinline))
void update(Triple *dst, const Triple *src, U x) {
    Triple t = *src;
    t.inner.hi = x;
    *dst = t;
}
__attribute__((noinline))
void replace(Triple *dst, Triple *src, U x) {
    Triple t = *src;
    t.inner.lo = x;
    *src = *dst;
    t.inner.lo = x + 1;
    *dst = t;
}
__attribute__((noinline))
void stage(unsigned char *dst, U x) {
    U v[1];
    v[0] = x + 17;
    memcpy(dst, v, sizeof v);
}
__attribute__((noinline))
U checked(U x) {
    U v[2];
    v[0] = x; v[1] = x + 1;
    __builtin_add_overflow(x, 2UL, v);
    return 10 * v[0] + v[1];
}
__attribute__((noinline))
U truth(U x) {
    U v[2];
    v[0] = x; v[1] = x + 1;
    v[(_Bool)2] = x + 3;
    return 10 * v[0] + v[1];
}
"""

DRIVER = r"""
extern int printf(const char *, ...);
int main(void) {
    Triple a = {1, {2, 3}}, b = {4, {5, 6}};
    unsigned char buf[10] = {23,0,0,0,0,0,0,0,0,42};
    for (U i = 0; i < 20; ++i) {
        swap(&a, i % 3 ? &b : &a);
        update(i & 1 ? &a : &b, &a, i * 123 + 7);
        replace(&b, i % 4 ? &a : &b, i * 97);
        stage(buf + 1, i - 21);
        printf("%lu %lu %lu %lu %lu %lu %lu %lu ", a.first, a.inner.lo, a.inner.hi,
               b.first, b.inner.lo, b.inner.hi, checked(i), truth(i));
        for (int j = 0; j < 10; j++) printf("%02x", (unsigned)buf[j]);
        printf("\n");
    }
}
"""

NEGATIVE = r"""
extern void escape(Triple *);
extern void barrier(void);
extern U *published;
void escapes(Triple *dst, Triple *src) {
    Triple t = *src; escape(&t); *dst = t;
}
void captured(Triple *dst, Triple *src) {
    Triple t = *src; published = &t.inner.lo; *dst = t;
}
void across_call(Triple *dst, Triple *src) {
    Triple t = *src; barrier(); *dst = t;
}
void twice(Triple *dst, Triple *src) {
    Triple t = *src; dst[0] = t; dst[1] = t;
}
void branch(Triple *dst, Triple *src, U x) {
    Triple t = *src; if (x) t.inner.hi = x; *dst = t;
}
U read_after(Triple *dst, Triple *src) {
    Triple t = *src; *dst = t; return t.inner.lo;
}
void abi_home(Triple *dst, Triple t) { *dst = t; }
typedef struct { U v[3]; } Array;
void indexed(Array *dst, Array *src, U x) {
    Array t = *src; t.v[x % 3] = 4; *dst = t;
}
typedef struct { U a; unsigned b,c; U d; } Partial;
void partial(Partial *dst, Partial *src) {
    Partial t = *src; t.c = 9; *dst = t;
}
typedef struct { U a; struct { volatile U v; U w; } inner; } Vol;
void vol(Vol *dst, Vol *src) { Vol t = *src; *dst = t; }
typedef struct { U a; struct { _Atomic(U) v; U w; } inner; } Atom;
void atom(Atom *dst, Atom *src) { Atom t = *src; *dst = t; }
void bytes(unsigned char *dst, U x) {
    U v[1]; v[0] = x; v[0] += 17; memcpy(dst, v, 8);
}
void volatile_bytes(unsigned char *dst, U x) {
    volatile U v[1]; v[0] = x; memcpy(dst, (const void *)v, 8);
}
void captured_bytes(unsigned char *dst, U x) {
    U v[1]; v[0] = x; published = v; memcpy(dst, v, 8);
}
"""


def main(aircc, host):
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        src, obj, app = (root / n for n in ("snap.c", "snap.o", "app"))

        def compile_obj(*flags):
            sp.run([aircc, *flags, "-c", src, "-o", obj], check=True)
            return obj.read_bytes()

        def run(*cmd, emulator=()):
            sp.run([*cmd, "-o", app], check=True)
            return sp.check_output([*emulator, app])

        def refs(name):
            code = sp.check_output(["objdump", "-d", "--no-show-raw-insn",
                                    "--disassemble=" + name, obj], text=True)
            assert f"<{name}>:" in code
            return sum("(" in line and not re.search(r"\b(lea|nop)", line)
                       for line in code.splitlines() if "\t" in line)

        src.write_text(HEADER + CASES + DRIVER)
        for tier in ("-O0", "-O2", "-O3"):
            ref = run(host, tier, src)
            off = compile_obj(tier)
            assert compile_obj(tier, ON, OFF) == off == compile_obj(tier, OFF)
            before = {name: refs(name) for name in ("swap", "update", "replace", "stage")}
            assert run(aircc, obj) == ref
            on = compile_obj(tier, ON)
            assert compile_obj(tier, OFF, ON) == on
            assert run(aircc, obj) == ref
            if tier == "-O0":
                assert off == on
            else:
                for name, count in before.items():
                    if tier == "-O2" and name != "stage":
                        assert refs(name) == count, (tier, name)
                    else:
                        assert refs(name) < count, (tier, name)
                if tier == "-O3":
                    assert refs("update") == 5  # two source loads, three stores

        for flag in ("-g", "-fasynchronous-unwind-tables", "--no-air-c-scoped-mem2reg",
                     "--no-air-cross-ssa", "--no-air-cross-alloc", "--air-schedule=fast"):
            assert compile_obj("-O3", flag, ON) == compile_obj("-O3", flag, OFF)

        for arch in ("aarch64", "riscv64"):
            target = arch + "-linux-gnu"
            cc, qemu = shutil.which(target + "-gcc"), shutil.which("qemu-" + arch)
            flags = ("--target=" + target, "-ffreestanding", "-O3")
            assert compile_obj(*flags, OFF) == compile_obj(*flags, ON)
            if cc and qemu:
                assert run(cc, "-static", obj, emulator=[qemu]) == ref
                print(arch, "QEMU output matches host")

        src.write_text(HEADER + NEGATIVE)
        for tier in ("-O2", "-O3"):
            assert compile_obj(tier, ON) == compile_obj(tier, OFF), tier


if __name__ == "__main__":
    main(*sys.argv[1:])
