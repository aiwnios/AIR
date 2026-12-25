#!/usr/bin/env python3
"""Independent review of AIR's CIR globals through IR, ELF and vendor LTO.

Usage: llvm_globals_review.py /path/to/aircc [LLVM emission flags...]
This suite is deliberately outside CMake until the emitter contract is reviewed.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
flags = sys.argv[2:] or ["-emit-llvm", "-c", "-flto=thin"]
clang = os.getenv("CLANG") or shutil.which("clang")
gcc = os.getenv("GCC") or shutil.which("gcc")
if not clang or not gcc or not shutil.which("ld.lld"):
    print("SKIP: LLVM globals test needs clang, GCC and LLD", file=sys.stderr)
    sys.exit(77)

POSITIVE = r'''
typedef unsigned long word;
unsigned char zero[257];
unsigned char values[8] __attribute__((aligned(32))) = {0, '\\', '"', 0xCA, 0xFE, 0, 'Q', 0xFF};
const unsigned char const_values[5] = {0xC3, 0xA9, 0, 7};
unsigned char *cursor = values + 3;
unsigned char *one_past = values + 8;
word address_word = (word)(values + 6);
struct __attribute__((packed)) entry {
  unsigned char first;
  unsigned char *address;
  unsigned short code;
  const unsigned char *tail;
  unsigned char last;
};
struct entry record = {0xA7, values+4, 0xD551, const_values+1, 0xBE};
static unsigned private_word = 73;
unsigned *find_private(void) { return &private_word; }
static unsigned f(unsigned x) { return x*3+1; }
unsigned (*function_pointer)(unsigned) = f;
unsigned target(unsigned x) { return f(x); }
'''
NATIVE = r'''
#include <stddef.h>
#include <stdint.h>
extern unsigned char zero[], values[], *cursor, *one_past;
extern unsigned long address_word;
extern const unsigned char const_values[];
extern unsigned (*function_pointer)(unsigned);
extern unsigned target(unsigned);
extern unsigned *find_private(void);
static unsigned private_word=19;
struct __attribute__((packed)) entry {
  unsigned char first;
  unsigned char *address;
  unsigned short code;
  const unsigned char *tail;
  unsigned char last;
};
extern struct entry record;
int main(void) {
  const unsigned char fixture[8]={0,'\\','"',0xCA,0xFE,0,'Q',0xFF};
  for(unsigned i=0;i<257;++i) if(zero[i])return 1;
  for(unsigned i=0;i<8;++i) if(values[i]!=fixture[i])return 2;
  if((uintptr_t)values%32 || const_values[2] || const_values[4] || const_values[0]!=0xC3) return 3;
  if(cursor!=values+3 || one_past!=values+8 || address_word!=(uintptr_t)(values+6)) return 4;
  if(sizeof(record)!=20||record.address!=values+4||record.tail!=const_values+1||
     record.first!=0xA7||record.code!=0xD551||record.last!=0xBE) return 5;
  if(find_private()==&private_word||*find_private()!=73||private_word!=19)return 6;
  if(function_pointer(43)!=130 || target(43)!=130) return 7;
  zero[256]=0x52; *cursor=0x5A; *find_private()=81;
  if(zero[256]!=0x52||values[3]!=0x5A||*find_private()!=81||private_word!=19)return 8;
  return 0;
}
'''

cases = {
    # Tests also pass if an intentionally unsupported construct is rejected
    # without publishing an artifact. Acceptance requires the actual semantics.
    "visibility": (r'''
unsigned vis_hidden __attribute__((visibility("hidden"))) = 31;
unsigned vis_protected __attribute__((visibility("protected"))) = 57;
unsigned vis_default = 59;
''', None),
    "internal-visibility": (r'''
unsigned vis_internal __attribute__((visibility("internal"))) = 31;
''', None),
    "weak-definition": (r'''
unsigned x __attribute__((weak))=31;
unsigned read_x(void){return x;}
''', r'''
unsigned x=57;
unsigned read_x(void);
int main(void){return read_x()!=57;}
'''),
    "weak-undefined": (r'''
extern unsigned absent __attribute__((weak));
unsigned *weak_address(void){return &absent;}
''', r'''
unsigned *weak_address(void);
int main(void){return weak_address()!=0;}
'''),
    "aliases": (r'''
unsigned aliased=31;
extern unsigned alias __attribute__((alias("aliased")));
unsigned *alias_address=&alias;
''', r'''
extern unsigned aliased, alias, *alias_address;
int main(void){return &aliased!=&alias||alias_address!=&aliased||*alias_address!=31;}
'''),
    "tls": (r'''
_Thread_local unsigned tls_token=31;
unsigned *tls_address(void){return &tls_token;}
''', r'''
#include <pthread.h>
extern _Thread_local unsigned tls_token;
unsigned *tls_address(void);
static void *thread(void *unused) {
    (void)unused;
    if(tls_address()!=&tls_token||tls_token!=31)return (void *)1;
    tls_token=88;
    return *tls_address()==88?(void *)0:(void *)1;
}
int main(void) {
    pthread_t tid; void *result;
    if(tls_address()!=&tls_token||tls_token!=31)return 1;
    tls_token=77;
    if(pthread_create(&tid,0,thread,0)||pthread_join(tid,&result)||result)return 2;
    return tls_token!=77||*tls_address()!=77;
}
'''),
    "extern-data": (r'''
extern unsigned ext_data[3];
unsigned *ext_ref=ext_data+1;
unsigned *ext_address(void){return ext_data+2;}
unsigned load_external(void){return ext_data[1];}
''', r'''
unsigned ext_data[3]={5,31,57};
extern unsigned *ext_ref;
unsigned *ext_address(void); unsigned load_external(void);
int main(void){return ext_ref!=ext_data+1||ext_address()!=ext_data+2||load_external()!=31;}
'''),
    "extern-tls": (r'''
extern _Thread_local unsigned external_tls;
unsigned *external_tls_address(void){return &external_tls;}
''', r'''
_Thread_local unsigned external_tls=9;
unsigned *external_tls_address(void);
int main(void){return external_tls_address()!=&external_tls||*external_tls_address()!=9;}
'''),
    "extern-addr-function": (r'''
extern unsigned external_fn(unsigned);
unsigned (*ext_pointer)(unsigned) = external_fn;
''', r'''
unsigned external_fn(unsigned x){return x*6+5;}
extern unsigned (*ext_pointer)(unsigned);
int main(void){return ext_pointer(7)!=47||ext_pointer!=external_fn;}
'''),
    "extern-direct-function": (r'''
extern unsigned external_fn(unsigned);
unsigned (*ext_pointer)(unsigned) = external_fn;
unsigned invoke(unsigned x){return external_fn(x);}
''', r'''
unsigned external_fn(unsigned x){return x*6+5;}
extern unsigned (*ext_pointer)(unsigned);
unsigned invoke(unsigned);
int main(void){return ext_pointer(7)!=47||ext_pointer!=external_fn||invoke(7)!=47;}
'''),
    "two-private-addresses": (r'''
static unsigned duplicate=73;
unsigned *left(void){return &duplicate;}
''', r'''
extern unsigned *left(void);
static unsigned duplicate=41;
unsigned *right(void){return &duplicate;}
int main(void){return left()==right()||*left()!=73||*right()!=41;}
'''),
    "used": (r'''
static unsigned pinned __attribute__((used))=31;
''', None),
    "retain": (r'''
static unsigned pinned __attribute__((retain,used))=31;
''', None),
    "explicit-section": (r'''
const unsigned pinned __attribute__((section(".air.test.global")))=31;
''', None),
    "narrow-relocation": (r'''
unsigned obj=5;
unsigned narrowed=(unsigned)(unsigned long)&obj;
''', r'''
extern unsigned obj, narrowed;
int main(void){return narrowed!=(unsigned)(unsigned long)&obj;}
'''),
}


REQUIRED = {"visibility", "extern-data",
            "extern-direct-function", "two-private-addresses"}
REJECTION = {
    "weak-definition": r"weak|storage/linkage",
    "internal-visibility": r"visibility",
    "weak-undefined": r"weak",
    "aliases": r"aliases?",
    "tls": r"thread-local|TLS",
    "extern-tls": r"thread-local|TLS",
    "extern-addr-function": r"classify|function address",
    "used": r"attribute|\bused\b",
    "retain": r"attribute|retain",
    "explicit-section": r"section",
    "narrow-relocation": r"full-width|narrow|not a constant",
}

with tempfile.TemporaryDirectory(prefix="air-llvm-globals-review-") as root:
    work = Path(root)
    def run(*cmd, require=True):
        p = sp.run(cmd, cwd=work, capture_output=True, text=True, timeout=60)
        if require and p.returncode:
            raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
        return p

    def emit(source):
        path = source + ".ir"
        (work / path).write_bytes(b"preserved")
        p = run(aircc, "-O2", *flags, source+".c", "-o", path, require=False)
        if p.returncode:
            assert (work / path).read_bytes() == b"preserved", (source, p.stderr)
            assert p.stderr.strip(), (source, p.returncode)
            return p.stderr.strip()
        assert (work / path).stat().st_size>0
        # Both LLVM assembly and BC can be verified and printed by clang.
        run(clang, "-Wno-override-module", "-x", "ir", "-S", "-emit-llvm", path, "-o", source+".ll")
        run(clang, "-Wno-override-module", "-x", "ir", "-c", path, "-o", source+".o")
        return None

    def elf_type(source, name, size=None, binding=None, visibility=None, kind="OBJECT"):
        syms = run("readelf", "-Ws", source+".o").stdout
        records = [line.split() for line in syms.splitlines() if line.split()[-1:] == [name]]
        assert len(records)==1, (source,name,syms)
        _, _, got_size, got_type, got_bind, got_vis, ndx, got_name = records[0]
        if size is not None: assert int(got_size)==size, records
        if binding is not None: assert got_bind==binding, records
        if visibility is not None: assert got_vis==visibility, records
        assert got_type==kind, records
        assert ndx!="UND", records

    def link(source, peer, *, run_lto=False):
        (work / (source + "-peer.c")).write_text(peer)
        # Native ELF validity after lowering through LLVM.
        opts = ["-no-pie"] if source=="narrow-relocation" else []
        run(gcc, "-O2", *opts, source+"-peer.c", source+".o", "-pthread", "-o", "native")
        run("./native")
        if run_lto:
            if source.startswith("extern-") and source.endswith("function"):
                ir = (work / (source+".ll")).read_text()
                assert not re.search(r'^@(?:"external_fn"|external_fn)\s*=',ir,re.M), ir
            mode = "full" if "-flto=full" in flags else "thin"
            air_input = source + ".ir"
            if (work / air_input).read_bytes()[:4] != b"BC\xc0\xde":
                air_input = source + ".bc"
                run("llvm-as", source+".ll", "-o", air_input)
            run(clang, "-flto="+mode, "-O2", "-c", source+"-peer.c", "-o", "peer.o")
            run(clang, "-flto="+mode, "-fuse-ld=lld", "peer.o",
                "-Xlinker", air_input, "-pthread", "-o", "vendor-lto")
            run("./vendor-lto")

    (work / "bytes.c").write_text(POSITIVE)
    error = emit("bytes")
    assert not error, error
    for name, size in (("zero",257),("values",8),("const_values",5),("cursor",8),
                       ("one_past",8),("address_word",8),("record",20)):
        elf_type("bytes", name, size=size, binding="GLOBAL")
    link("bytes", NATIVE, run_lto=True)
    print("PASS bytes, zero-fill, alignment, unaligned packed relocations, function-pointer initializer and vendor LTO")

    for name,(source,peer) in cases.items():
        (work / (name+".c")).write_text(source)
        reject=emit(name)
        if reject:
            assert name not in REQUIRED, (name,reject)
            assert re.search(REJECTION[name],reject,re.I), (name,reject)
            print("REJECT",name,":",reject.splitlines()[-1])
            continue
        if peer:
            link(name,peer,run_lto=name not in ("narrow-relocation",))
            if name=="tls":
                elf_type(name,"tls_token",size=4,binding="GLOBAL",kind="TLS")
            if name=="weak-definition":
                elf_type(name,"x",size=4,binding="WEAK")
        elif name=="visibility":
            for suffix in ("hidden","protected","default"):
                elf_type(name,"vis_"+suffix,size=4,binding="GLOBAL",visibility=suffix.upper())
        elif name=="internal-visibility":
            elf_type(name,"vis_internal",size=4,binding="GLOBAL",visibility="INTERNAL")
        elif name in ("used","retain"):
            elf_type(name,"pinned",size=4,binding="LOCAL")
            if name=="retain":
                sections=run("readelf","-SW",name+".o").stdout
                assert re.search(r"\.data\.pinned\s+PROGBITS.*\b[A-Z]*R[A-Z]*\b",sections),sections
        elif name=="explicit-section":
            sections=run("readelf","-SW",name+".o").stdout
            assert ".air.test.global" in sections, sections
        print("PASS",name)
