#!/usr/bin/env python3
"""Compare PC-dependent locations across independently compiled Clang CUs."""
import argparse
import os
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

PROBE = """
extern int leaf(int);
__attribute__((noinline)) int FN(int PARAM) {
  volatile int local = leaf(PARAM + BIAS);
  return local + PARAM;
}
"""

CHECK = r"""
#include "elf_debug.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
  if (argc != 8) return 1;
  const char *why = "";
  ElfDbg *db = elf_dbg_open(argv[1], &why);
  if (!db) { fprintf(stderr, "%s\n", why); return 2; }
  const ElfDbgFunction *f = elf_dbg_function(db, argv[2]);
  if (!f) return 3;
  const uint64_t pc = strtoull(argv[4], NULL, 16);
  const uint64_t list = strtoull(argv[5], NULL, 16);
  const int reg = atoi(argv[6]);
  const uint64_t other = strtoull(argv[7], NULL, 16);
  for (size_t i = 0; i < f->nlocals; ++i) {
    if (strcmp(f->locals[i].name, argv[3])) continue;
    const ElfDbgLocalLoc *loc = &f->local_locs[i];
    ElfDbgLocalLoc at = {0};
    int ok = loc->kind == ELF_LOC_LOCLIST && loc->list_offset == list &&
             elf_dbg_local_at(db, loc, pc, &at) &&
             at.kind == ELF_LOC_REGISTER && at.reg == reg &&
             !elf_dbg_local_at(db, loc, other, &at);
    elf_dbg_close(db);
    return ok ? 0 : 4;
  }
  elf_dbg_close(db);
  return 5;
}
"""


def run(cmd):
    return sp.check_output([os.fspath(arg) for arg in cmd], text=True, timeout=30)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True)
    args = parser.parse_args()
    clang, readelf = shutil.which("clang"), shutil.which("readelf")
    if sys.platform != "linux" or not clang or not readelf:
        return 77
    source = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix="airdb-dwarf5-cus-") as directory:
        work = Path(directory)
        one, two, entry, check = (work / f"{n}.c" for n in ("one", "two", "entry", "check"))
        one.write_text(PROBE.replace("FN", "one").replace("PARAM", "alpha").replace("BIAS", "11"))
        two.write_text(PROBE.replace("FN", "two").replace("PARAM", "beta").replace("BIAS", "13"))
        entry.write_text("int one(int), two(int); int leaf(int x) { return x * 3; }"
                         "int main(void) { return one(4) != 49 || two(4) != 55; }")
        exe = work / "probe"
        run([clang, "-gdwarf-5", "-O2", one, two, entry, "-o", exe])
        run([exe])
        oracle = run([readelf, "--debug-dump=loc", exe])
        syms = run([readelf, "-sW", exe])
        check.write_text(CHECK)
        helper = work / "check"
        run([args.cc, "-std=c11", "-O2", "-I", source, "-I", source / "../../include",
             check, source / "elf_debug.c", "-o", helper])

        symbols = {name: int(re.search(rf"\s([0-9a-f]+)\s+\d+\s+FUNC\s+.*\s{name}$",
                                        syms, re.M).group(1), 16)
                   for name in ("one", "two")}
        ranges = [tuple(int(v, 16) for v in m[:3]) + (m[3],)
                  for m in re.findall(
                      r"^\s*([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+\(DW_OP_reg(\d+)\b",
                      oracle, re.M)]
        offsets = set()
        for f, var, other in (("one", "alpha", "two"), ("two", "beta", "one")):
            idx = next(i for i, row in enumerate(ranges) if row[1] == symbols[f])
            off, start, end, reg = ranges[idx]
            offsets.add(off)
            following = ranges[idx + 1]
            assert end == following[1] and following[3] != reg, (f, oracle)
            for pc, register in ((start, reg), (end - 1, reg), (end, following[3])):
                run([helper, exe, f, var, f"{pc:x}", f"{off:x}", register,
                     f"{symbols[other]:x}"])
        assert len(offsets) == 2, oracle
        print("DWARF5 multi-CU location lists: two distinct tables, six readelf checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
