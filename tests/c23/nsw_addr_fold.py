"""NSW32 SEXT-pushdown and [base + idx*4 + 4] addressing-mode folding vs -fwrapv."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())

src = r"""
#include <limits.h>
#include <stdint.h>

__attribute__((noinline))
int load_next(const int *a, int i) {
    return a[i + 1];
}

__attribute__((noinline))
int load_prev(const int *a, int i) {
    return a[i - 1];
}

__attribute__((noinline))
int load_scaled(const int *a, int i) {
    return a[i * 2 + 1];
}

__attribute__((noinline))
int sum_next(const int *a, int n) {
    int s = 0;
    for (int i = 0; i < n; ++i)
        s += a[i + 1];
    return s;
}

__attribute__((noinline))
int trunc64_add(int a, int b) {
    int64_t s = (int64_t)a + (int64_t)b;
    return (int)s;
}

__attribute__((noinline))
long wrap_check(int x) {
    int y = x + 1;
    return (long)y;
}

int main(void) {
    int arr[10] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
    if (load_next(arr, 0) != 20 || load_next(arr, 4) != 60) return 1;
    if (load_prev(arr, 1) != 10 || load_prev(arr, 5) != 50) return 2;
    if (load_scaled(arr, 0) != 20 || load_scaled(arr, 3) != 80) return 3;
    if (sum_next(arr, 5) != 20 + 30 + 40 + 50 + 60) return 4;
    if (trunc64_add(2000000000, 2000000000) != (int)4000000000LL) return 5;
#ifdef EXPECT_WRAPV
    if (wrap_check(INT_MAX) != (long)INT_MIN) return 6;
#endif
    return 0;
}
"""

def disasm_fn(obj: Path, name: str) -> str:
    out = sp.check_output(["objdump", "-d", str(obj)], text=True, timeout=30)
    m = re.search(rf"^[0-9a-f]+\s+<{re.escape(name)}>:\n(.*?)(?=^[0-9a-f]+\s+<|\Z)",
                  out, re.M | re.S)
    assert m, f"missing function {name} in objdump:\n{out}"
    return m.group(1)

env = dict(os.environ, AIR_ALLOC_VERIFY="1")

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    inp = root / "nsw.c"
    inp.write_text(src)

    # 1. Default (-O2, NSW active): runtime parity + folded [base + idx*4 + 4]
    out_nsw = root / "nsw_bin"
    sp.run([aircc, "-std=c23", "-O2", inp, "-o", out_nsw], check=True, env=env, timeout=30)
    sp.run([out_nsw], check=True, timeout=30)

    obj_nsw = root / "nsw.o"
    sp.run([aircc, "-std=c23", "-O2", "-c", inp, "-o", obj_nsw], check=True, env=env, timeout=30)
    body_next = disasm_fn(obj_nsw, "load_next")
    body_prev = disasm_fn(obj_nsw, "load_prev")
    body_loop = disasm_fn(obj_nsw, "sum_next")
    assert re.search(r"0x4\(%r\w+,%r\w+,4\)", body_next), (
        f"expected 0x4(base,idx,4) in load_next:\n{body_next}"
    )
    assert re.search(r"-0x4\(%r\w+,%r\w+,4\)", body_prev), (
        f"expected -0x4(base,idx,4) in load_prev:\n{body_prev}"
    )
    assert re.search(r"0x4\(%r\w+,%r\w+,4\)", body_loop), (
        f"expected 0x4(base,idx,4) in sum_next:\n{body_loop}"
    )
    # Under native 32-bit AIR_I32, `i` is a 32-bit IV widened once for SIB
    # indexing, while `i + 1` folds directly into the `+0x4` displacement with
    # ZERO `lea 0x1(...)` and at most one reg-to-reg `movslq` inside the loop.
    # Both rotated and top-tested loops are legal. Inspect the entire
    # backward branch span, including the comparison and its target.
    offsets = {}
    loop = ""
    for line in body_loop.splitlines(keepends=True):
        addr = re.match(r"\s*([0-9a-f]+):", line)
        if not addr:
            continue
        pc = int(addr[1], 16)
        offsets[pc] = body_loop.index(line)
        jump = re.search(r"\bj\w+\s+([0-9a-f]+)\s+<sum_next", line)
        if jump and int(jump[1], 16) < pc:
            loop = body_loop[offsets[int(jump[1], 16)]:offsets[pc] + len(line)]
            break
    assert re.search(r"0x4\(%r\w+,%r\w+,4\)", loop), (
        f"could not locate loop with indexed load in sum_next:\n{body_loop}"
    )
    assert not re.search(r"\blea\s+0x1\(", loop), (
        f"unexpected unwrapped i+1 lea inside NSW sum_next loop:\n{loop}"
    )
    sext_cnt = len(re.findall(r"movslq\s+%(?:e[a-z]+|r(?:[89]|1[0-5])d),%r", loop))
    assert sext_cnt <= 1, (
        f"unexpected extra reg-to-reg movslq ({sext_cnt}) inside NSW sum_next loop:\n{loop}"
    )

    # 2. -fwrapv (-O2 -fwrapv, NSW suppressed): exact wrap semantics + no NSW fold
    out_wrap = root / "wrap_bin"
    sp.run([aircc, "-std=c23", "-O2", "-fwrapv", "-DEXPECT_WRAPV", inp, "-o", out_wrap],
           check=True, env=env, timeout=30)
    sp.run([out_wrap], check=True, timeout=30)

    obj_wrap = root / "wrap.o"
    sp.run([aircc, "-std=c23", "-O2", "-fwrapv", "-c", inp, "-o", obj_wrap],
           check=True, env=env, timeout=30)
    wrap_next = disasm_fn(obj_wrap, "load_next")
    assert not re.search(r"0x4\(%r\w+,%r\w+,4\)", wrap_next), (
        f"-fwrapv must NOT fold a[i+1] across 32-bit wrap:\n{wrap_next}"
    )
    assert re.search(r"movslq\s+%e[a-z0-9]+,%r", wrap_next), (
        f"-fwrapv load_next must retain 32->64 sign extension:\n{wrap_next}"
    )

    # 3. -fno-strict-overflow must behave identically to -fwrapv
    out_nso = root / "nso_bin"
    sp.run([aircc, "-std=c23", "-O2", "-fno-strict-overflow", "-DEXPECT_WRAPV", inp, "-o", out_nso],
           check=True, env=env, timeout=30)
    sp.run([out_nso], check=True, timeout=30)

print("AIRCC_NSW_ADDR_FOLD_PASS")
