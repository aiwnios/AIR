#!/usr/bin/env python3
"""Normal Clang machine code consuming global arrays lowered through LLVM."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
clang = shutil.which("clang")
if not clang or not shutil.which("readelf") or not shutil.which("objdump"):
    print("SKIP: requires Clang, readelf and objdump")
    sys.exit(77)

producer = r'''
unsigned char prefix = 0xC5;
unsigned char source[16] = {9, 0xAC, 0xDE, 18, 8, 3, 5, 6, 9, 0, 0xFF, 3, 56, 1, 13, 19};
unsigned char output[16];
unsigned int word_array[4] = {1, 2, 3, 4};
unsigned char small[15] = {0x13};
unsigned char big[17] = {0x99};
unsigned char large_align[17] __attribute__((aligned(64))) = {0x77};
const unsigned char const_array[16] = {0xC2};
unsigned char matrix[2][8] = {{0x12},{0x34}};
unsigned char *reloc_array[2] = {source + 2, output + 3};
struct __attribute__((packed)) row { unsigned char tag, subarray[16]; };
struct row packaged = {0x57, {0xFC, 0xA1}};
static unsigned char local_static[16] = {0x5E};
unsigned char *local_address(void) { return local_static; }
'''
consumer = r'''
extern unsigned char prefix, source[16], output[16], small[15], big[17], large_align[17];
extern const unsigned char const_array[16];
extern unsigned char matrix[2][8];
extern unsigned char *reloc_array[2], *local_address(void);
extern unsigned int word_array[4];
struct __attribute__((packed)) row { unsigned char tag, subarray[16]; };
extern struct row packaged;
typedef unsigned char vector16 __attribute__((vector_size(16)));

__attribute__((noinline)) void peer_transfer(void) {
  vector16 v;
  __builtin_memcpy(&v,source,16);
  v ^= (vector16){13,13,13,13,13,13,13,13,13,13,13,13,13,13,13,13};
  __builtin_memcpy(output,&v,16);
}
int main(void) {
  const unsigned char initial[16] = {9,0xAC,0xDE,18,8,3,5,6,9,0,0xFF,3,56,1,13,19};
  for(unsigned i=0;i<16;++i) {
    if(source[i]!=initial[i]||output[i]!=0)return 1;
  }
  peer_transfer();
  for(unsigned i=0;i<16;++i)if(output[i]!=(initial[i]^13))return 2;
  if((unsigned long)local_address()%16||*local_address()!=0x5E)return 3;
  if(reloc_array[0]!=source+2||reloc_array[1]!=output+3)return 4;
  if(prefix!=0xC5||word_array[3]!=4||small[0]!=0x13||big[0]!=0x99||
     large_align[0]!=0x77||const_array[0]!=0xC2||matrix[1][0]!=0x34||
     sizeof packaged!=17||packaged.tag!=0x57||packaged.subarray[1]!=0xA1)return 5;
  return 0;
}
'''

align = {"prefix": 1, "source": 16, "output": 16, "word_array": 16, "small": 1,
         "big": 16, "large_align": 64, "const_array": 16, "matrix": 16,
         "reloc_array": 16, "packaged": 1}
size = {"prefix": 1, "source": 16, "output": 16, "word_array": 16, "small": 15,
        "big": 17, "large_align": 17, "const_array": 16, "matrix": 16,
        "reloc_array": 16, "packaged": 17}
with tempfile.TemporaryDirectory(prefix="air-llvm-array-") as directory:
    work = Path(directory)
    (work / "producer.c").write_text(producer)
    (work / "peer.c").write_text(consumer)
    def run(*args):
        p = sp.run(args, cwd=work, capture_output=True, text=True, timeout=30)
        assert p.returncode==0, (args,p.returncode,p.stdout,p.stderr)
        return p.stdout

    run(aircc, "-O2", "-S", "-emit-llvm", "producer.c", "-o", "producer.ll")
    ir = (work / "producer.ll").read_text()
    # Check contract before native transfer; chance ELF placement alone can
    # mask an insufficient LLVM alignment. A packed struct is not an array.
    for name,value in align.items():
        definition = re.search(r'^@(?:"'+name+r'"|'+name+r') = .*$', ir, re.M)
        assert definition and definition[0].endswith(f", align {value}"), (name,value,ir)

    run(aircc, "-O2", "-c", "-emit-llvm", "producer.c", "-o", "producer.bc")
    assert (work / "producer.bc").read_bytes()[:4] == b"BC\xc0\xde"
    run(clang, "-O2", "-fno-lto", "-c", "producer.bc", "-o", "producer.o")
    run(clang, "-O2", "-fno-lto", "-c", "peer.c", "-o", "peer.o")
    asm = run("objdump", "-dr", "--disassemble=peer_transfer", "peer.o")
    assert re.search(r"\b(?:v?movaps|v?movdqa(?:32|64)?)\b", asm), asm
    assert "source" in asm and "output" in asm, asm
    assert (work / "producer.o").read_bytes()[:4] == b"\x7fELF"
    assert (work / "peer.o").read_bytes()[:4] == b"\x7fELF"

    def check_elf(path, relocatable):
        symtab=run("readelf","-Ws",path)
        sections=run("readelf","-SW",path)
        by_index={int(i):int(a) for i,a in re.findall(
            r"^\s*\[\s*(\d+)\]\s+\S+.*\s(\d+)\s*$", sections, re.M)}
        for name,value in align.items():
            entry = next(line.split() for line in symtab.splitlines() if
                         line.split()[-1:] == [name] and line.split()[3:5] == ["OBJECT","GLOBAL"])
            assert int(entry[1],16)%value==0 and int(entry[2])==size[name], (name,entry)
            if relocatable:
                assert by_index[int(entry[6])]>=value, (name,entry,sections)

    check_elf("producer.o", True)
    run(clang, "-fno-lto", "producer.o", "peer.o", "-o", "combined")
    check_elf("combined", False)
    run("./combined")
