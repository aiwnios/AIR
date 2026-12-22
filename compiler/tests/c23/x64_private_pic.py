"""Private-data PIC selection must not bind weak/external/TLS symbols locally."""
from pathlib import Path
import os, re, subprocess as sp, sys, tempfile
cc, host = (str(Path(x).resolve()) for x in sys.argv[1:])
def run(*args):
    return sp.check_output(args, text=True)
def reltext(obj):
    s = run("readelf","-rW",obj)
    return s.split("Relocation section '.rela.text'",1)[1].split("Relocation section",1)[0]
with tempfile.TemporaryDirectory() as d:
    os.chdir(d)
    source = """
static volatile long private_data[3] = {11, 23, 31};
long public_data = 1;
extern long provider;
extern long optional __attribute__((weak));
static _Thread_local long tls = 7;
long *addr(void) { return (long *)&private_data[2]; }
long local(void) { return private_data[1] + private_data[2]; }
long external(void) { return public_data + provider + (&optional ? optional : 0); }
long threadlocal(void) { return ++tls; }
"""
    Path("symbols.c").write_text(source)
    Path("main.c").write_text("""
extern long *addr(void); extern long local(void),external(void),threadlocal(void);
long public_data = 100, provider = 13;
int main(void) {
  if (*addr() != 31 || local() != 54 || external() != 113 || threadlocal() != 8) return 1;
  *addr() = 99;
  return local() != 122 || threadlocal() != 9;
}""")
    run(cc,"-std=gnu11","-O2","-fPIC","-c","symbols.c","-o","symbols.o")
    rs=reltext("symbols.o")
    assert re.search(r"R_X86_64_PC32\s+\S+ (?:private_data|\.data)(?:\s|$)",rs),rs
    assert re.search(r"OBJECT\s+LOCAL\s+\S+\s+\d+\s+private_data$",run("readelf","-sW","symbols.o"),re.M)
    assert "R_X86_64_TLSGD" in rs and ".data.rel.ro.local" in rs,rs
    run(host,"-shared","-Wl,-z,text","symbols.o","-o","libtest.so")
    assert "TEXTREL" not in run("readelf","-dW","libtest.so")
    run(host,"-fPIE","-pie","-Wl,-E","main.c","-L.","-ltest","-Wl,-rpath,$ORIGIN","-o","app")
    run("./app")
    # Explicit section placement can put otherwise-private data outside the
    # usual rel32 window. Keep the existing slot for that spelling.
    Path("placed.c").write_text('static volatile long private_x __attribute__((section(".separate")))=3; long get(void){return private_x;}')
    run(cc,"-std=gnu11","-O2","-fPIC","-c","placed.c","-o","placed.o")
    rs=reltext("placed.o")
    assert ".data.rel.ro.local" in rs and not re.search(r"R_X86_64_PC32\s+\S+ (?:private_x|\.separate)(?:\s|$)",rs),rs
    # Retain implicitly creates named sections even without section(...).
    # They may be placed far from text by an ordinary linker script.
    Path("retained.c").write_text("""
static volatile long private_i __attribute__((retain)) = 7;
static volatile long private_z __attribute__((retain));
static const volatile long private_ro __attribute__((retain)) = 11;
long retained(void) { return private_i + private_z + private_ro; }
""")
    run(cc,"-std=gnu11","-O2","-fPIC","-c","retained.c","-o","retained.o")
    rs=reltext("retained.o")
    assert len(re.findall(r"R_X86_64_PC32\s+\S+ \.data\.rel\.ro\.local(?:\s|$)",rs)) == 3,rs
    assert not re.search(r"R_X86_64_PC32\s+\S+ (?:private_|\.(?:data|bss|rodata)\.private_)",rs),rs
    sections=run("readelf","-SW","retained.o")
    slots=run("readelf","-rW","retained.o").split("Relocation section '.rela.data.rel.ro.local'",1)[1]
    for section in (".data.private_i", ".bss.private_z", ".rodata.private_ro"):
        assert re.search(re.escape(section)+r"\s+.*\s+[AW]*R\s",sections),sections
        assert re.search(r"R_X86_64_64\s+\S+ "+re.escape(section)+r"\s",slots),slots
    Path("far-placement.ld").write_text("""
SECTIONS {
  .far_data 0x100000000 : {
    *(.data.private_i) *(.bss.private_z) *(.rodata.private_ro)
  }
}
INSERT AFTER .bss;
""")
    run(host,"-shared","-Wl,-z,text","-Wl,-T,far-placement.ld","retained.o","-o","retained.so")
    assert re.search(r"\.far_data\s+\S+\s+0*100000000\b",
                     run("readelf","-SW","retained.so"))
    assert "TEXTREL" not in run("readelf","-dW","retained.so")
    # Opaque assembler can change a supposedly internal symbol's binding.
    for n, asm in enumerate(('__asm__(".text");','void assembly(void) { __asm__(".text"); }')):
        Path("fallback.c").write_text("static volatile long x=4; long f(void){return x;}\n"+asm)
        name=f"fallback{n}.o"
        run(cc,"-std=gnu11","-O2","-fPIC","-c","fallback.c","-o",name)
        rs=reltext(name)
        assert ".data.rel.ro.local" in rs and not re.search(r"R_X86_64_PC32\s+\S+ (?:x|\.data)(?:\s|$)",rs),rs
