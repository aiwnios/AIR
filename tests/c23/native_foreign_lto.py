#!/usr/bin/env python3
"""Exercise real vendor LTO objects in a mixed native AIR link, not fat fallbacks."""
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

air = str(Path(sys.argv[1]).resolve())
mode = sys.argv[2]
assert mode in ("gcc", "full", "thin")
gnu = mode == "gcc"
tools = ("gcc", "gcc-ar", "ld.bfd") if gnu else ("clang", "llvm-ar", "ld.lld")
missing = [t for t in (*tools, "readelf", "objdump") if not shutil.which(t)]
if missing:
    print("SKIP: missing", ", ".join(missing))
    sys.exit(77)
host, ar = map(shutil.which, tools[:2])
fuse = "-fuse-ld=" + ("bfd" if gnu else "lld")
lto = ["-O2", "-flto", "-fno-fat-lto-objects"] if gnu else ["-O2", "-flto=" + mode]
host_link = [host, *lto, fuse]
air_link = [air, "--air-linker=" + host, fuse]

with tempfile.TemporaryDirectory(prefix="air-foreign-lto-") as tmp:
    wd = Path(tmp)

    def call(*args, fail=False):
        result = sp.run(args, cwd=wd, text=True, capture_output=True, timeout=60)
        if (result.returncode != 0) != fail:
            raise AssertionError((args, result.returncode, result.stdout, result.stderr))
        return result.stdout + result.stderr

    def write(name, text):
        (wd / name).write_text(text)

    # Real external calls both ways. The callback crosses compiler ABIs and
    # native_bias has a seventh integer argument on the stack plus an FP arg.
    write("air.c", """
extern unsigned foreign_entry(unsigned, unsigned (*)(unsigned));
unsigned native_bias(unsigned a,unsigned b,unsigned c,unsigned d,unsigned e,
                     unsigned f,unsigned g,double h) {
    return a + 2*b + 3*c + 5*d + 7*e + 11*f + 13*g + (unsigned)h;
}
static unsigned cb(unsigned x) { return x ^ 97u; }
int main(int argc, char **argv) {
    unsigned x = (unsigned)argc;
    return foreign_entry(x,cb) != (((x*13u+5u)^97u) + 188u);
}
""")
    write("leaf.c", """
__attribute__((visibility("hidden"),always_inline))
unsigned foreign_leaf(unsigned x) { return x*13u+5u; }
""")
    write("entry.c", """
extern __attribute__((visibility("hidden"))) unsigned foreign_leaf(unsigned);
extern unsigned native_bias(unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,double);
__attribute__((noinline)) unsigned foreign_entry(unsigned x,unsigned (*cb)(unsigned)) {
    return native_bias(cb(foreign_leaf(x)),2,3,4,5,6,3,15.0);
}
""")
    write("poison.c", """
extern unsigned does_not_exist(void);
unsigned unselected_member(void) { return does_not_exist(); }
__attribute__((constructor)) static void register_member(void) { (void)does_not_exist(); }
""")
    write("probe.c", "int main(void){return 0;}\n")
    # Optional vendor install may genuinely lack its linker plugin. Only skip
    # setup failures for diagnostic patterns explicitly identifying missing tools.
    probe = sp.run([*host_link, "probe.c", "-o", "probe"], cwd=wd,
                   capture_output=True, text=True, timeout=60)
    if probe.returncode:
        if re.search(r"cannot find.*(?:lto-wrapper|lto1|liblto_plugin)|"
                     r"error trying to exec.*(?:lto-wrapper|lto1)|"
                     r"(?:unable to execute command|cannot execute).*ld", probe.stderr, re.I):
            print("SKIP: incomplete vendor installation:", probe.stderr)
            sys.exit(77)
        raise AssertionError(probe.stderr)

    call(air,"-O2","-c","air.c","-o","air.o")
    assert (wd/"air.o").read_bytes()[:4] == b"\x7fELF"
    for src in ("entry", "leaf", "poison"):
        call(host,*lto,"-c",src+".c","-o",src+".o")
    if gnu:
        sections = call("readelf","-SW","leaf.o")
        assert ".gnu.lto_" in sections, sections
        assert re.search(r"\s\.text\s+PROGBITS\s+\w+\s+\w+\s+0+\s", sections), sections
    else:
        for unit in ("entry.o","leaf.o"):
            assert (wd/unit).read_bytes()[:4] == b"BC\xc0\xde", unit

    call(ar,"rcs","libforeign.a","leaf.o","poison.o")
    def check(exe, inlined=True):
        for extra in ([],["1"],["1","2","3","4","5"]):
            call(str(wd/exe),*extra)
        asm = call("objdump","-d","--disassemble=foreign_entry",exe)
        assert "<foreign_entry>:" in asm and "<native_bias>" in asm, asm
        assert ("<foreign_leaf>" not in asm) == inlined, asm

    # A true native, separately compiled vendor reference retains the leaf call.
    call(host,"-O2","-fno-lto","-c","entry.c","-o","native-entry.o")
    call(host,"-O2","-fno-lto","-c","leaf.c","-o","native-leaf.o")
    call(host,fuse,"air.o","native-entry.o","native-leaf.o","-o","control")
    check("control",False)

    # Both possible link owners, direct AND lazy archive. Real vendor LTO must
    # remove a cross-vendor-TU call the native control cannot see through.
    for owner,cmd in (("vendor",host_link),("air",air_link)):
        for kind,tail in (("direct",["leaf.o"]),("archive",["-L.","-lforeign"])):
            exe = owner+"-"+kind
            call(*cmd,"air.o","entry.o",*tail,"-o",exe)
            check(exe)
    # Verify the archive really contained a failing member but lazy extraction
    # did not select it (archives must never be flattened or reordered).
    diag = call(*air_link,"air.o","entry.o","-Wl,--whole-archive","libforeign.a",
                "-Wl,--no-whole-archive","-o","bad",fail=True)
    assert "does_not_exist" in diag, diag

    if not gnu:
        name = "IR module,with space.bc"
        shutil.copyfile(wd/"leaf.o",wd/name)
        # Preserve commas/spaces and route .bc to LLD as raw IR. If a clang
        # driver instead consumes the .bc as source, cross-TU inlining is lost.
        call(*air_link,"air.o","entry.o",name,"-o","explicit-bc")
        check("explicit-bc")
        call(host,"--target=aarch64-linux-gnu",*lto,"-c","leaf.c","-o","aarch64.bc")
        diag = call(*air_link,"air.o","entry.o","aarch64.bc","-o","bad-target",fail=True)
        assert re.search("incompatible|different target|target triple mismatch",diag,re.I), diag
        (wd/"bad.bc").write_bytes(b"not LLVM bitcode")
        diag=call(*air_link,"air.o","bad.bc","-o","bad-format",fail=True)
        assert "expected LLVM bitcode" in diag, diag
        (wd/"truncated.o").write_bytes(b"BC\xc0\xde\0\0\0\0")
        call(*air_link,"air.o","truncated.o","-o","bad-module",fail=True)
    call(air,"-fuse-ld=unrecognized","air.o","-o","bad-linker",fail=True)
    print(f"{mode}: verified native control, vendor/AIR owning direct+archive links, "
          "native callbacks, cross-vendor-TU inlining, and negative controls")
