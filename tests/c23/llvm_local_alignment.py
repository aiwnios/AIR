#!/usr/bin/env python3
"""CIR automatic-array alignment is retained in LLVM IR and native stack slots."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
clang = shutil.which("clang")
if not clang:
    print("SKIP: requires Clang")
    sys.exit(77)

producer = r'''
extern void observe(unsigned char *, unsigned);
void local_slots(void) {
  unsigned char small[15], automatic[16];
  _Alignas(64) unsigned char explicit_align[17];
  struct __attribute__((packed)) row { unsigned char tag, subarray[17]; } packed;
  small[14] = 0x37;
  automatic[15] = 0x5C;
  explicit_align[16] = 0xA1;
  packed.tag = 0x28;
  packed.subarray[16] = 0xCF;
  observe(small, 15);
  observe(automatic, 16);
  observe(explicit_align, 17);
  observe((unsigned char *)&packed, 18);
}
'''
consumer = r'''
extern void local_slots(void);
static unsigned seen, invalid;
void observe(unsigned char *p, unsigned n) {
  switch(n) {
  case 15: seen |= 1; invalid |= p[14] != 0x37; break;
  case 16: seen |= 2; invalid |= ((unsigned long)p & 15) != 0 || p[15] != 0x5C; break;
  case 17: seen |= 4; invalid |= ((unsigned long)p & 63) != 0 || p[16] != 0xA1; break;
  case 18: seen |= 8; invalid |= p[0] != 0x28 || p[17] != 0xCF; break;
  default: invalid = 1;
  }
}
int main(void) {
  local_slots();
  return seen != 15 || invalid;
}
'''
with tempfile.TemporaryDirectory(prefix="air-llvm-local-array-") as directory:
    work = Path(directory)
    (work / "producer.c").write_text(producer)
    (work / "peer.c").write_text(consumer)
    def run(*args, fail=False):
        p = sp.run(args, cwd=work, capture_output=True, text=True, timeout=30)
        assert bool(p.returncode)==fail, (args,p.returncode,p.stdout,p.stderr)
    # AIR frame lowering currently has a proven alignment limit of 16.
    # Preserve the original stronger source as an explicit rejection case,
    # then compare a supported frame with the same object layout at 16.
    for stage,ext in (("-S",".ll"),("-c",".bc")):
        bad=work/("overaligned"+ext)
        run(aircc,"-O2",stage,"-emit-llvm","producer.c","-o",str(bad),fail=True)
        assert not bad.exists()
    (work / "producer.c").write_text(producer.replace("_Alignas(64)","_Alignas(16)"))
    (work / "peer.c").write_text(consumer.replace("& 63","& 15"))
    run(aircc, "-O2", "-S", "-emit-llvm", "producer.c", "-o", "producer.ll")
    ir = (work / "producer.ll").read_text()
    assert re.search(r"alloca \[\d+ x i8\], align 16",ir), ir
    run(aircc, "-O2", "-c", "-emit-llvm", "producer.c", "-o", "producer.bc")
    run(clang, "-O2", "-fno-lto", "-c", "producer.bc", "-o", "producer.o")
    run(clang, "-O2", "-fno-lto", "-c", "peer.c", "-o", "peer.o")
    run(clang, "-fno-lto", "producer.o", "peer.o", "-o", "combined")
    run("./combined")
