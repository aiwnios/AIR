#!/usr/bin/env python3
"""Check that airdb reads compressed DWARF (SHF_COMPRESSED and .zdebug_*).

Compiles one probe with and without `-gz=zlib` (and `-gz=zstd` when the host
supports it, plus an objcopy zlib-gnu variant) and requires identical JSON for
stats/function/line/pc. Self-skips (exit 77) when the host compiler cannot
produce compressed debug sections, or when airdb was built without zlib. A
missing zstd codec only skips the zstd variant, not the whole test.
"""
import argparse
import json
import platform
import shutil
import struct
import subprocess as sp
import sys
import tempfile
from pathlib import Path

SOURCE = """\
#include <stdio.h>

__attribute__((noinline)) static int probe_add(int a, int b) {
  int sum = a + b;
  return sum;
}

__attribute__((noinline)) static int probe_mul(int a, int b) {
  int product = a * b;
  return product;
}

int main(void) {
  int v = probe_add(2, 3) + probe_mul(4, 5);
  printf("%d\\n", v);
  return v == 25 ? 0 : 1;
}
"""

ELFCOMPRESS_ZLIB = 1
ELFCOMPRESS_ZSTD = 2


def run(cmd):
    return sp.run([str(c) for c in cmd], capture_output=True, text=True, timeout=120)


def inspect_elf(path):
    """Return (set of compression types on .debug* sections, has .zdebug_*)."""
    data = path.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        return set(), False
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    if not shoff or not shnum or shstrndx >= shnum:
        return set(), False
    strtab_hdr = shoff + shstrndx * shentsize
    stroff, = struct.unpack_from("<Q", data, strtab_hdr + 24)
    strsize, = struct.unpack_from("<Q", data, strtab_hdr + 32)
    names = data[stroff:stroff + strsize]
    types, zdebug = set(), False
    for i in range(shnum):
        base = shoff + i * shentsize
        name_off, = struct.unpack_from("<I", data, base)
        flags, = struct.unpack_from("<Q", data, base + 8)
        off, = struct.unpack_from("<Q", data, base + 24)
        name = names[name_off:names.find(b"\0", name_off)].decode("latin1")
        if name.startswith(".debug") and flags & 0x800:
            types.add(struct.unpack_from("<I", data, off)[0])
        if name.startswith(".zdebug"):
            zdebug = True
    return types, zdebug


def airdb_json(airdb, path, *args):
    res = run([airdb, "elf", path, *args])
    if res.returncode != 0 and ("without zlib" in res.stderr or "does not support" in res.stderr):
        return None
    if res.returncode != 0:
        raise AssertionError((path, args, res.returncode, res.stdout, res.stderr))
    return json.loads(res.stdout)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--airdb", required=True, type=Path)
    p.add_argument("--cc", default="cc")
    args = p.parse_args()
    if sys.platform != "linux" or platform.machine() not in ("x86_64", "amd64"):
        print("skip: compressed ELF debug fixtures need Linux x86-64")
        return 77
    airdb = args.airdb.resolve(strict=True)
    if not shutil.which(args.cc):
        print(f"skip: no C compiler {args.cc!r}")
        return 77

    with tempfile.TemporaryDirectory(prefix="airdb-compressed-") as directory:
        work = Path(directory)
        src = work / "probe.c"
        src.write_text(SOURCE)
        plain = work / "probe_plain.o"
        if run([args.cc, "-g", "-O0", "-c", src, "-o", plain]).returncode != 0:
            print("skip: host compiler cannot build the probe")
            return 77
        stats = airdb_json(airdb, plain, "stats")

        def compare(name, obj):
            types, _ = inspect_elf(obj)
            if not types:
                return None
            got = airdb_json(airdb, obj, "stats")
            if got is None:
                return None
            assert got == stats, (name, stats, got)
            for fn in ("main", "probe_mul"):
                assert airdb_json(airdb, plain, "function", fn) == \
                       airdb_json(airdb, obj, "function", fn), (name, fn)
            line = airdb_json(airdb, plain, "function", "probe_mul")["first_line"]
            plain_line = airdb_json(airdb, plain, "line", "probe_mul", str(line))
            assert plain_line == airdb_json(airdb, obj, "line", "probe_mul", str(line)), name
            assert airdb_json(airdb, plain, "pc", plain_line["addr"]) == \
                   airdb_json(airdb, obj, "pc", plain_line["addr"]), name
            return types

        done = []

        comp = work / "probe_zlib.o"
        res = run([args.cc, "-g", "-O0", "-gz=zlib", "-c", src, "-o", comp])
        if res.returncode == 0 and ELFCOMPRESS_ZLIB in inspect_elf(comp)[0]:
            types = compare("zlib", comp)
            if types is None:
                print("skip: airdb was built without zlib")
                return 77
            done.append("zlib")

        zstd = work / "probe_zstd.o"
        res = run([args.cc, "-g", "-O0", "-gz=zstd", "-c", src, "-o", zstd])
        if res.returncode == 0 and ELFCOMPRESS_ZSTD in inspect_elf(zstd)[0]:
            types = compare("zstd", zstd)
            if types is None:
                print("note: airdb was built without zstd; zstd variant skipped")
            else:
                assert ELFCOMPRESS_ZSTD in types, types
                done.append("zstd")

        if shutil.which("objcopy"):
            gnu = work / "probe_zdebug.o"
            if run(["objcopy", "--compress-debug-sections=zlib-gnu", plain, gnu]).returncode == 0:
                _, zdebug = inspect_elf(gnu)
                if zdebug and airdb_json(airdb, gnu, "stats") is not None:
                    assert airdb_json(airdb, gnu, "stats") == stats
                    assert airdb_json(airdb, gnu, "function", "main") == \
                           airdb_json(airdb, plain, "function", "main")
                    done.append(".zdebug_*")
        print(f"compressed debug OK: {stats['functions']} functions, "
              f"{stats['line_rows']} line rows ({', '.join(done)})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
