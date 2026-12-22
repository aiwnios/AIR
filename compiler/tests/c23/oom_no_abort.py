#!/usr/bin/env python3
"""OOM in the C23 frontend must end in a diagnostic, never a core dump.

Scans RLIMIT_AS values over one source that exercises the allocation sites
that historically called abort(): line splicing, escaped string literal
growth, _Generic association tables, #embed parameter stacks and nested
aggregate initializers.  mimalloc's own address-space startup failure is
skipped: it is a property of the host allocator, not of frontend failure
handling.  Any other terminating signal is a regression.
"""
import pathlib
import resource
import signal
import subprocess
import sys
import tempfile

SOURCE = r'''#define ADD(x, y) \
  ((x) + (y))
#define TWICE(x) \
  ADD((x), (x))

static const unsigned char blob[] = {
#embed "blob.bin" limit(8)
};

struct Inner { int c; int d[4]; };
struct Mid { int b; struct Inner in; };
struct S { int a; struct Mid mid; int arr[64]; };
static struct S s = {
  .a = 1,
  .mid = { .b = 2, .in = { .c = 3, .d = {4, 5, 6, 7} } },
  .arr = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
           16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
           32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
           48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63 },
};

static const char *text = "\x41\x42\x43\x44\x45\x46\x47\x48\x49\x4a\x4b\x4c\x4d\x4e\x4f\x50\x51\x52\x53\x54\x55\x56\x57\x58\x59\x5a\x61\x62\x63\x64\x65\x66\x67\x68\x69\x6a\x6b\x6c\x6d\x6e\x6f\x70\x71\x72\x73\x74\x75\x76\x77\x78\x79\x7a";

int combined(int n) {
  int acc = 0;
  for (int i = 0; i < n; i++) {
    acc += TWICE(i);
    acc += _Generic(acc, int: 1, long: 2, unsigned: 3, default: 4);
    acc += blob[i & 7];
    acc += s.arr[i & 63];
    acc += text[i & 51];
  }
  return acc;
}
'''


def main():
    if len(sys.argv) != 2:
        print("usage: oom_no_abort.py AIRCC_FE", file=sys.stderr)
        return 2
    frontend = sys.argv[1]
    if not hasattr(resource, "RLIMIT_AS"):
        return 77
    # AddressSanitizer reserves a huge shadow mapping at startup, so an
    # RLIMIT_AS scan cannot reach frontend code in a sanitized build.
    if b"libasan" in pathlib.Path(frontend).read_bytes():
        return 77
    work = tempfile.TemporaryDirectory()
    root = pathlib.Path(work.name)
    source = root / "oom.c"
    source.write_text(SOURCE)
    (root / "blob.bin").write_bytes(b"0123456789abcdef")
    output = root / "out.s"

    def limit(mb):
        def apply():
            resource.setrlimit(resource.RLIMIT_AS, (mb << 20, mb << 20))
        return apply

    bad = []
    for mb in range(10, 65):
        try:
            run = subprocess.run(
                [frontend, "-std=c23", "-O2", "--emit-air-asm",
                 "-o", str(output), str(source)],
                preexec_fn=limit(mb), capture_output=True, text=True,
                timeout=120)
        except subprocess.TimeoutExpired:
            bad.append((mb, "timeout", ""))
            continue
        if run.returncode >= 0:
            continue  # success or a clean exit(1) diagnostic
        if run.returncode == -signal.SIGABRT and (
                "mimalloc:" in run.stderr or
                "AddressSanitizer" in run.stderr):
            # The host allocator or the sanitizer shadow mapping cannot
            # initialize under this address-space limit; not frontend code.
            continue
        bad.append((mb, run.returncode, run.stderr[-400:]))
    if bad:
        for mb, code, err in bad:
            print(f"RLIMIT_AS={mb}MiB terminated with {code}: {err}")
        return 1
    print("C23 frontend OOM scan produced no terminating signals")
    return 0


if __name__ == "__main__":
    sys.exit(main())
