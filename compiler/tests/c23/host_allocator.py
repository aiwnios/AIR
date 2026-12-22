"""Prove the two host binaries use the selected allocator, never C output."""

import pathlib
import shutil
import subprocess
import sys
import tempfile


def run(*argv):
    return subprocess.run(argv, check=True, text=True, capture_output=True).stdout


def defined(readelf, path):
    symbols = set()
    for row in run(readelf, "--wide", "--syms", path).splitlines():
        fields = row.split()
        if len(fields) >= 8 and fields[0].endswith(":") and fields[0][:-1].isdigit():
            if fields[6] != "UND":
                symbols.add(fields[7].split("@", 1)[0])
    return symbols


def main():
    aircc, frontend, expected = sys.argv[1:]
    readelf = shutil.which("readelf") or shutil.which("llvm-readelf")
    if not readelf:
        print("readelf is required to verify host malloc symbol binding")
        # Bazel's native C23 toolchain tests require binutils; only CTest uses
        # SKIP_RETURN_CODE 77. A missing verifier must not be a passing test.
        return 77
    api = {"malloc", "calloc", "realloc", "free", "mi_malloc", "mi_free"}
    for binary in (aircc, frontend):
        owned = api & defined(readelf, binary)
        assert owned == (api if expected == "1" else set()), (binary, owned)
    with tempfile.TemporaryDirectory() as work:
        source = pathlib.Path(work, "alloc.c")
        output = pathlib.Path(work, "alloc")
        source.write_text("""#include <stdlib.h>
int main(void) {
  volatile unsigned char *p = malloc(16);
  if (!p) return 2;
  p[7] = 123;
  int result = p[7] != 123;
  free((void *)p);
  return result;
}
""")
        run(aircc, "-std=c23", "-O2", source, "-o", output)
        assert not api & defined(readelf, output), "host allocator leaked into C output"
        run(output)
    print("Hosted AIRcc allocator binding and ordinary system-allocator output verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
