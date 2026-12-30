#!/usr/bin/env python3
"""Regression test for computed-goto interpreter frame layout, branch layout,
non-escaping __builtin_frame_address(0), 1-word struct scalarization, and
boolean-extension branch fusion (mirrors CPython _PyEval_EvalFrameDefault)."""

import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


def generate_interpreter_c(n_ops: int = 64) -> str:
    cases = []
    labels = [f"&&L_OP_{i}" for i in range(n_ops)]
    for i in range(n_ops):
        if i == 0:
            body = """
        {
            _StackRef res = *--sp;
            return (int64_t)res.bits;
        }"""
        elif i % 4 == 1:
            # Conditional join on a 1-word _StackRef + by-value helper call + boolean tag check.
            body = f"""
        {{
            _StackRef a = sp[-1];
            _StackRef b = sp[-2];
            int flag = is_tagged(a);
            if (!flag) {{
                a = slow_fix(tstate, a, b, {i});
                if (is_null(a)) goto L_error;
            }}
            _StackRef out = combine_pair(a, b, {i});
            if (is_null(out)) goto L_error;
            sp[-2] = out;
            sp -= 1;
            DISPATCH();
        }}"""
        elif i % 4 == 2:
            # Single-block non-escaping array/struct locals that must overlay across
            # distinct blocks but NEVER collide within the same block.
            body = f"""
        {{
            uint64_t tmp_a = sp[-1].bits ^ {(i * 17) | 1}ULL;
            uint64_t tmp_b = sp[-2].bits + {(i * 31) + 3}ULL;
            _Bool ok = (tmp_a & 3ULL) != 0;
            uint64_t pair_buf[2];
            uint64_t pair_chk[2];
            pair_buf[0] = tmp_a;
            pair_buf[1] = tmp_b;
            pair_chk[0] = tmp_b ^ 0x55ULL;
            pair_chk[1] = tmp_a + 7ULL;
            uint64_t v = (pair_buf[0] + pair_buf[1]) ^ (pair_chk[0] + pair_chk[1]);
            if (ok) v ^= (uint64_t)oparg;
            if ((v & 0xffULL) == 0xffULL) goto L_deopt;
            sp[-2].bits = v | 1ULL;
            sp -= 1;
            DISPATCH();
        }}"""
        elif i % 4 == 3:
            # Signed 32-bit compare returning int -> must fuse cmp + jcc without setcc+movzbl+test.
            body = f"""
        {{
            _StackRef x = sp[-1];
            if (!is_positive_tag(x)) goto L_deopt;
            x.bits = ((x.bits >> 1) + {(i * 7) + 1}ULL) * 2ULL + 1ULL;
            sp[-1] = x;
            DISPATCH();
        }}"""
        else:
            body = f"""
        {{
            _StackRef top = sp[-1];
            if (!is_tagged(top)) goto L_deopt;
            top.bits ^= ({i}ULL << 2);
            sp[-1] = top;
            DISPATCH();
        }}"""
        cases.append(f"L_OP_{i}:{body}")

    return f"""
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef union {{ uintptr_t bits; }} _StackRef;
typedef struct {{ uintptr_t stack_limit; int64_t error_count; }} TState;

extern _StackRef slow_fix(TState *ts, _StackRef a, _StackRef b, int k);
extern _StackRef combine_pair(_StackRef a, _StackRef b, int k);
extern int64_t handle_deopt(TState *ts, int64_t acc, int oparg);

static inline int is_tagged(_StackRef r) {{ return (r.bits & 1u) != 0; }}
static inline int is_null(_StackRef r) {{ return r.bits == 0; }}
static inline int is_positive_tag(_StackRef r) {{ return (int32_t)(r.bits & 0xffffffffu) > 0; }}

#define DISPATCH() do {{ \\
    uint16_t instr = *next_instr++; \\
    oparg = instr >> 8; \\
    goto *dispatch_table[instr & 0xffu]; \\
}} while (0)

__attribute__((noinline))
int64_t eval_ceval_like(TState *tstate, const uint16_t *code, _StackRef *stack_base) {{
    static void *dispatch_table[{n_ops}] = {{ {", ".join(labels)} }};
    if ((uintptr_t)__builtin_frame_address(0) < tstate->stack_limit) {{
        return -999;
    }}
    const uint16_t *next_instr = code;
    _StackRef *sp = stack_base;
    int oparg = 0;
    DISPATCH();

{chr(10).join(cases)}

L_deopt:
    return handle_deopt(tstate, (int64_t)sp[-1].bits, oparg);

L_error:
    tstate->error_count++;
    return -1;
}}
"""


DRIVER_C = r"""
#include <stdint.h>
#include <stdio.h>

typedef union { uintptr_t bits; } _StackRef;
typedef struct { uintptr_t stack_limit; int64_t error_count; } TState;

extern int64_t eval_ceval_like(TState *tstate, const uint16_t *code, _StackRef *stack_base);

_StackRef slow_fix(TState *ts, _StackRef a, _StackRef b, int k) {
    ts->error_count += (k & 1);
    _StackRef r;
    r.bits = ((a.bits ^ b.bits) + (uintptr_t)k) | 1u;
    return r;
}

_StackRef combine_pair(_StackRef a, _StackRef b, int k) {
    _StackRef r;
    r.bits = ((a.bits * 3u) ^ (b.bits + (uintptr_t)k)) | 1u;
    return r;
}

int64_t handle_deopt(TState *ts, int64_t acc, int oparg) {
    return acc ^ ((int64_t)oparg << 16) ^ ts->error_count;
}

int main(void) {
    TState ts = { 0, 0 };
    uint64_t hash = 0x123456789abcdef0ULL;
    for (unsigned round = 0; round < 64; round++) {
        _StackRef stack[64];
        for (unsigned j = 0; j < 32; j++) {
            stack[j].bits = ((uint64_t)(round * 37 + j * 13 + 5) << 1) | ((j + round) & 1u);
        }
        uint16_t prog[16];
        for (unsigned k = 0; k < 12; k++) {
            unsigned op = 1u + ((round * 7 + k * 11) % 63u);
            unsigned arg = (round + k * 3) & 0xffu;
            prog[k] = (uint16_t)(op | (arg << 8));
        }
        prog[12] = 0; /* return */
        int64_t r = eval_ceval_like(&ts, prog, stack + 28);
        hash ^= (uint64_t)r + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    }
    printf("%016llx %lld\n", (unsigned long long)hash, (long long)ts.error_count);
    return 0;
}
"""


def inspect_obj(obj_path: Path):
    dis = sp.check_output(
        ["objdump", "-d", "--disassemble=eval_ceval_like", str(obj_path)], text=True
    )
    insns = []
    for ln in dis.splitlines():
        m = re.match(r"^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s)+)\s*(.*)$", ln)
        if m and m.group(3).strip():
            txt = m.group(3).strip()
            insns.append((txt.split()[0], txt))
    frame_b = 0
    for mn, txt in insns[:20]:
        m = re.search(r"sub\s+\$(0x[0-9a-f]+),%rsp", txt)
        if m:
            frame_b = int(m.group(1), 16)
            break
    jcc_jmp = 0
    for i in range(len(insns) - 1):
        mn0 = insns[i][0]
        mn1, t1 = insns[i + 1]
        if (
            mn0.startswith("j")
            and mn0 not in ("jmp", "jmpq")
            and mn1 in ("jmp", "jmpq")
            and not t1.split()[1].startswith("*")
        ):
            jcc_jmp += 1
    unfused_setcc = 0
    for i in range(len(insns) - 3):
        if (
            insns[i][0].startswith("set")
            and insns[i + 1][0] == "movzbl"
            and insns[i + 2][0] == "test"
            and insns[i + 3][0] in ("je", "jne")
        ):
            unfused_setcc += 1
    return frame_b, jcc_jmp, unfused_setcc, len(insns)


def main() -> int:
    cc = str(Path(sys.argv[1]).resolve())
    host = str(Path(sys.argv[2]).resolve())
    env = dict(os.environ, AIR_ALLOC_VERIFY="1")

    with tempfile.TemporaryDirectory(prefix="air-ceval-layout-") as td:
        d = Path(td)
        src = d / "interp.c"
        drv = d / "driver.c"
        src.write_text(generate_interpreter_c(64))
        drv.write_text(DRIVER_C)

        ref_exe = d / "ref"
        sp.check_call([host, "-O2", str(src), str(drv), "-o", str(ref_exe)])
        expected = sp.check_output([str(ref_exe)], text=True).strip()

        for tag, flags in [
            ("O3", ["-O3", "-fno-omit-frame-pointer"]),
            ("O3_g", ["-O3", "-g", "-fno-omit-frame-pointer"]),
        ]:
            obj = d / f"interp_{tag}.o"
            exe = d / f"run_{tag}"
            sp.check_call([cc, *flags, "-c", str(src), "-o", str(obj)], env=env)
            sp.check_call([host, "-O2", str(drv), str(obj), "-o", str(exe)])
            got = sp.check_output([str(exe)], text=True).strip()
            assert got == expected, f"{tag}: runtime mismatch got={got!r} expected={expected!r}"

            frame_b, jcc_jmp, unfused_setcc, ninsns = inspect_obj(obj)
            print(f"{tag}: frame={frame_b}B jcc+jmp={jcc_jmp} unfused_setcc={unfused_setcc} insns={ninsns}")
            assert frame_b <= 256, f"{tag}: frame bloated to {frame_b}B (expected <= 256B)"
            assert jcc_jmp <= 4, f"{tag}: too many jcc+jmp pairs ({jcc_jmp}, expected <= 4)"
            assert unfused_setcc <= 2, f"{tag}: too many unfused setcc+movzbl+test+jcc ({unfused_setcc})"

    return 0


if __name__ == "__main__":
    sys.exit(main())
