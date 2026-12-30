"""CPython _PyEval_EvalFrameDefault-shaped giant frame coloring & guard regression test.

Verifies at -O2 and -O3 (with zero extra flags):
1. Disjoint lexical-scope locals (including address-taken structs/arrays) share
   stack frame storage rather than growing linearly with opcode count, in both
   150-opcode switch, 150-opcode computed-goto, and 260-opcode computed-goto.
2. Giant-function & computed-goto cliffs stay lifted (x64ra + scoped_mem2reg +
   same-block RLE run cleanly at -O2 and -O3).
3. Hot LOAD_ATTR_INSTANCE_VALUE guard keeps owner/tp/index in registers without
   stack store-then-immediate-reload.
4. Outer-scope address-taken storage never aliases inner-scope locals, and live
   execution matches the GCC oracle bit-for-bit.
"""
from pathlib import Path
import os
import re
import subprocess as sp
import sys
import tempfile

cc = Path(sys.argv[1]).resolve()
gcc = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else "gcc"


def gen_eval_source(use_cgoto: bool, nops: int, fn_name: str = "eval_frame") -> str:
    lines = [
        "#include <stdint.h>",
        "#include <stddef.h>",
        "typedef struct TypeObj { uint32_t tp_version; uint32_t tp_flags; int64_t tp_extra; } TypeObj;",
        "typedef struct Obj { int64_t ob_refcnt; TypeObj *ob_type; int64_t ob_val; int64_t *ob_dict_values; } Obj;",
        "typedef struct Frame { uint8_t *code; Obj **stack_base; int64_t *locals; int64_t aux; } Frame;",
        "typedef struct Scratch { int64_t a, b, c, d; } Scratch;",
        "__attribute__((noinline)) int64_t ext_helper(Scratch *s, Obj *o, int64_t k) {",
        "    return s->a + s->b * 3 + s->c * 5 + s->d * 7 + (o ? o->ob_val : 0) + k;",
        "}",
        "__attribute__((noinline)) Obj *deopt_load_attr(Obj *owner, uint32_t idx) {",
        "    owner->ob_val += (int64_t)idx + 11;",
        "    return owner;",
        "}",
        f"int64_t {fn_name}(Frame *frame, Obj **sp, uint8_t *ip, Obj *pool, TypeObj *types) {{",
        "    (void)types;",
        "    int64_t acc = 0;",
        "    Scratch outer_box = { 101, 202, 303, 404 };",
        "    Scratch *outer_ptr = &outer_box;",
    ]
    if use_cgoto:
        tbl_sz = 512 if nops > 256 else 256
        lines.append(f"    static const void *const dispatch_table[{tbl_sz}] = {{")
        for i in range(tbl_sz):
            op = i if i < nops else 0
            lines.append(f"        &&OP_{op},")
        lines.append("    };")
        lines.append("    goto *dispatch_table[*ip++];")
        disp = "goto *dispatch_table[*ip++];"
    else:
        lines.append("    for (;;) {")
        lines.append("        uint8_t op = *ip++;")
        lines.append("        switch (op) {")
        disp = "break;"

    # Opcode 0: RETURN (also folds outer_ptr to prove outer_box was never clobbered)
    if use_cgoto:
        lines.append("    OP_0: return acc + (*--sp)->ob_val + outer_ptr->a + outer_ptr->b + outer_ptr->c + outer_ptr->d;")
    else:
        lines.append("        case 0: return acc + (*--sp)->ob_val + outer_ptr->a + outer_ptr->b + outer_ptr->c + outer_ptr->d;")

    # Opcode 1: LOAD_ATTR_INSTANCE_VALUE (hot guard: owner -> type -> version == cached_ver + deopt)
    lbl1 = "OP_1:" if use_cgoto else "case 1:"
    lines += [
        f"    {lbl1} {{",
        "        uint32_t cached_ver = (uint32_t)ip[0] | ((uint32_t)ip[1] << 8);",
        "        uint32_t index = ip[2];",
        "        ip += 3;",
        "        Obj *owner = sp[-1];",
        "        TypeObj *tp = owner->ob_type;",
        "        if (tp->tp_version != cached_ver) {",
        "            Obj *res = deopt_load_attr(owner, index);",
        "            sp[-1] = res;",
        f"            {disp}",
        "        }",
        "        int64_t *vals = owner->ob_dict_values;",
        "        if (!vals) {",
        "            sp[-1] = deopt_load_attr(owner, index);",
        f"            {disp}",
        "        }",
        "        int64_t v = vals[index];",
        "        acc += v + tp->tp_extra;",
        "        sp[-1] = &pool[v & 7];",
        "    }",
        f"    {disp}",
    ]

    # Opcodes 2..nops-1: disjoint scoped address-taken structs, guarded binary ops, and small arrays
    for op in range(2, nops):
        lbl = f"OP_{op}:" if use_cgoto else f"case {op}:"
        if op == 2:
            # Mutate outer_box via outer_ptr before inner-scope opcodes execute
            lines += [
                f"    {lbl} {{",
                "        int64_t delta = *ip++;",
                "        outer_ptr->a += delta;",
                "        outer_ptr->d ^= delta * 13;",
                "        acc += outer_ptr->a;",
                "    }",
                f"    {disp}",
            ]
        elif op % 3 == 0:
            lines += [
                f"    {lbl} {{",
                f"        Scratch tmp_{op};",
                f"        int64_t x_{op} = ip[0];",
                f"        Obj *o_{op} = sp[-1];",
                f"        tmp_{op}.a = x_{op} + {op};",
                f"        tmp_{op}.b = o_{op}->ob_val;",
                f"        tmp_{op}.c = frame->aux;",
                f"        tmp_{op}.d = acc;",
                f"        ip++;",
                f"        if (x_{op} > 10) {{",
                f"            acc += ext_helper(&tmp_{op}, o_{op}, {op});",
                f"        }} else {{",
                f"            acc ^= tmp_{op}.a + tmp_{op}.b;",
                f"        }}",
                "    }",
                f"    {disp}",
            ]
        elif op % 3 == 1:
            lines += [
                f"    {lbl} {{",
                f"        Obj *lhs_{op} = sp[-2];",
                f"        Obj *rhs_{op} = sp[-1];",
                f"        TypeObj *lt_{op} = lhs_{op}->ob_type;",
                f"        TypeObj *rt_{op} = rhs_{op}->ob_type;",
                f"        uint32_t k_{op} = *ip++;",
                f"        if (lt_{op}->tp_version != k_{op} || rt_{op}->tp_version != k_{op}) {{",
                f"            acc += lhs_{op}->ob_val - rhs_{op}->ob_val + {op};",
                f"        }} else {{",
                f"            int64_t r_{op} = lhs_{op}->ob_val + rhs_{op}->ob_val + lt_{op}->tp_extra + {op};",
                f"            acc += r_{op};",
                f"            sp[-2] = &pool[r_{op} & 7];",
                f"        }}",
                "    }",
                f"    {disp}",
            ]
        else:
            lines += [
                f"    {lbl} {{",
                f"        int64_t buf_{op}[4];",
                f"        Obj *cur_{op} = sp[-1];",
                f"        buf_{op}[0] = cur_{op}->ob_val;",
                f"        buf_{op}[1] = cur_{op}->ob_refcnt + {op};",
                f"        buf_{op}[2] = frame->aux ^ {op};",
                f"        buf_{op}[3] = *ip++;",
                f"        if (buf_{op}[3] & 1) {{",
                f"            acc += ext_helper((Scratch *)buf_{op}, cur_{op}, {op});",
                f"        }} else {{",
                f"            acc += buf_{op}[0] + buf_{op}[1] + buf_{op}[2];",
                f"        }}",
                "    }",
                f"    {disp}",
            ]

    if not use_cgoto:
        lines.append("        default: return -1;")
        lines.append("        }")
        lines.append("    }")
    lines.append("}")
    return "\n".join(lines) + "\n"


DRIVER_C = r"""
#include <stdint.h>
#include <stdio.h>
typedef struct TypeObj { uint32_t tp_version; uint32_t tp_flags; int64_t tp_extra; } TypeObj;
typedef struct Obj { int64_t ob_refcnt; TypeObj *ob_type; int64_t ob_val; int64_t *ob_dict_values; } Obj;
typedef struct Frame { uint8_t *code; Obj **stack_base; int64_t *locals; int64_t aux; } Frame;
extern int64_t eval_frame(Frame *frame, Obj **sp, uint8_t *ip, Obj *pool, TypeObj *types);

int main(void) {
    TypeObj types[4] = {
        { 0x0123u, 1u, 17 },
        { 0x0007u, 2u, 29 },
        { 0x0456u, 3u, 41 },
        { 0x0005u, 4u, 53 },
    };
    int64_t dicts[8][4];
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 4; j++)
            dicts[i][j] = (int64_t)(i * 19 + j * 7 + 3);
    Obj pool[8];
    for (int i = 0; i < 8; i++) {
        pool[i].ob_refcnt = i + 1;
        pool[i].ob_type = &types[i & 3];
        pool[i].ob_val = (int64_t)(i * 31 + 5);
        pool[i].ob_dict_values = (i == 6) ? 0 : dicts[i];
    }
    uint8_t code[512];
    int n = 0;
    /* Touch outer_box via op 2 */
    code[n++] = 2; code[n++] = 19;
    /* Hot LOAD_ATTR_INSTANCE_VALUE hit (pool[0] has tp_version 0x0123) */
    code[n++] = 1; code[n++] = 0x23; code[n++] = 0x01; code[n++] = 2;
    /* LOAD_ATTR_INSTANCE_VALUE version-mismatch deopt */
    code[n++] = 1; code[n++] = 0x99; code[n++] = 0x00; code[n++] = 1;
    /* Exercise disjoint scoped structs (op%3==0), guards (op%3==1), arrays (op%3==2) */
    for (int op = 3; op < 150; op += 3) {
        code[n++] = (uint8_t)op; code[n++] = (uint8_t)((op & 1) ? 15 : 5);
        if (op + 1 < 150) { code[n++] = (uint8_t)(op + 1); code[n++] = 7; }
        if (op + 2 < 150) { code[n++] = (uint8_t)(op + 2); code[n++] = (uint8_t)(op & 3); }
    }
    /* One more hot LOAD_ATTR_INSTANCE_VALUE + return */
    code[n++] = 1; code[n++] = 0x23; code[n++] = 0x01; code[n++] = 0;
    code[n++] = 0;

    Obj *stack[16];
    int64_t total = 0;
    for (int trial = 0; trial < 4; trial++) {
        for (int i = 0; i < 8; i++) pool[i].ob_val = (int64_t)(i * 31 + 5 + trial);
        stack[0] = &pool[(trial + 1) & 7];
        stack[1] = &pool[trial & 7];
        Frame frame = { code, stack, 0, 77 + trial * 13 };
        total = total * 131 + eval_frame(&frame, &stack[2], code, pool, types);
    }
    printf("%lld\n", (long long)total);
    return 0;
}
"""


def analyze_obj(obj_path: Path, fn_name: str):
    dis = sp.check_output(["objdump", "-d", f"--disassemble={fn_name}", str(obj_path)], text=True)
    frame_sub = max([int(m.group(1), 16) for m in re.finditer(r"sub\s+\$0x([0-9a-f]+),%rsp", dis)] or [0])
    frame_refs = len(re.findall(r"(?:-?0x[0-9a-f]+)?\(%rbp\)|(?:0x[0-9a-f]+)?\(%rsp\)", dis))
    insns = [l for l in dis.splitlines() if re.match(r"^\s*[0-9a-f]+:", l)]
    st_rel = 0
    prev_st = None
    for l in insns:
        m_st = re.search(r"mov[a-z]*\s+%[a-z0-9]+,(-?0x[0-9a-f]+\(%r[bs]p\))", l)
        m_ld = re.search(r"mov[a-z]*\s+(-?0x[0-9a-f]+\(%r[bs]p\)),%[a-z0-9]+", l)
        if m_ld and prev_st and m_ld.group(1) == prev_st:
            st_rel += 1
        prev_st = m_st.group(1) if m_st else None
    return frame_sub, frame_refs, len(insns), st_rel, insns


def check_load_attr_guard_no_spill(insns, label: str):
    """Verify OP_1 (right after OP_0's ret) keeps owner/tp/index in regs across the version guard."""
    ret_idx = next((i for i, l in enumerate(insns) if "\tret" in l), None)
    assert ret_idx is not None, f"{label}: missing ret in eval_frame"
    # OP_1 starts immediately after OP_0's ret. Its deopt call may either sit
    # inline or be sunk out-of-line behind the version-guard conditional jump.
    window = insns[ret_idx + 1 : min(ret_idx + 40, len(insns))]
    call_rel = next((i for i, l in enumerate(window) if "\tcall" in l), None)
    if call_rel is not None:
        guard_slice = window[:call_rel]
    else:
        br_rel = next((i for i, l in enumerate(window) if re.search(r"\t(je|jne)\s+([0-9a-f]+)", l)), None)
        assert br_rel is not None, f"{label}: missing deopt_load_attr call or guard branch after OP_0 ret"
        tgt = re.search(r"\t(?:je|jne)\s+([0-9a-f]+)", window[br_rel]).group(1)
        tgt_idx = next((i for i, l in enumerate(insns) if l.lstrip().startswith(tgt + ":")), None)
        assert tgt_idx is not None and any("\tcall" in l for l in insns[tgt_idx : tgt_idx + 12]), (
            f"{label}: guard target {tgt} does not reach deopt_load_attr call"
        )
        guard_slice = window[:br_rel]
    stack_refs = [l for l in guard_slice if "(%rbp)" in l or "(%rsp)" in l]
    assert not stack_refs, f"{label}: LOAD_ATTR_INSTANCE_VALUE guard spilled to stack:\n" + "\n".join(guard_slice)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="air-giant-frame-") as td:
        d = Path(td)
        drv = d / "driver.c"
        drv.write_text(DRIVER_C)

        for mode, cgoto in [("switch150", False), ("cgoto150", True)]:
            src = d / f"{mode}.c"
            src.write_text(gen_eval_source(cgoto, 150))

            # GCC reference oracle (execution + frame comparison)
            gcc_obj = d / f"{mode}_gcc.o"
            gcc_exe = d / f"{mode}_gcc"
            sp.run([gcc, "-O2", "-c", str(src), "-o", str(gcc_obj)], check=True)
            sp.run([gcc, "-O2", str(drv), str(gcc_obj), "-o", str(gcc_exe)], check=True)
            expected = sp.check_output([str(gcc_exe)], text=True).strip()
            gcc_frame, gcc_refs, _, _, _ = analyze_obj(gcc_obj, "eval_frame")

            for opt in ("-O2", "-O3"):
                air_obj = d / f"{mode}_air_{opt[1:]}.o"
                air_exe = d / f"{mode}_air_{opt[1:]}"
                sp.run([str(cc), opt, "-c", str(src), "-o", str(air_obj)], check=True)
                sp.run([gcc, "-O2", str(drv), str(air_obj), "-o", str(air_exe)], check=True)
                got = sp.check_output([str(air_exe)], text=True).strip()
                assert got == expected, f"{mode} {opt}: oracle mismatch {got!r} != {expected!r}"

                frame_sub, frame_refs, nins, st_rel, insns = analyze_obj(air_obj, "eval_frame")
                print(
                    f"{mode:9s} {opt}: frame={frame_sub:3d}B (gcc {gcc_frame}B) "
                    f"frame_refs={frame_refs:4d} (gcc {gcc_refs}) insns={nins:4d} st+rl={st_rel}"
                )
                # Frame must stay compact (O(1) in opcode count, not linear ~3200-6800B).
                assert frame_sub <= 256, f"{mode} {opt}: frame exploded to {frame_sub}B (gcc={gcc_frame}B)"
                # Frame memory references must stay low (baseline cgoto -O2 had 2,246).
                assert frame_refs <= 1300, f"{mode} {opt}: too many frame refs ({frame_refs})"
                # No per-opcode store-then-immediate-reload regressions (baseline had 50-51).
                max_st_rel = 0 if not cgoto else 1
                assert st_rel <= max_st_rel, f"{mode} {opt}: store-then-immediate-reload regressed ({st_rel})"
                if cgoto:
                    check_load_attr_guard_no_spill(insns, f"{mode} {opt}")

        # 260-opcode computed-goto giant-cliff check (nj * nt = 67,600+ > old 65,536 cliff)
        giant_src = d / "cgoto260.c"
        giant_src.write_text(gen_eval_source(True, 260, "eval_frame_giant"))
        giant_obj = d / "cgoto260_air_O2.o"
        sp.run([str(cc), "-O2", "-c", str(giant_src), "-o", str(giant_obj)], check=True)
        g_frame, g_refs, g_insns, g_st_rel, g_lines = analyze_obj(giant_obj, "eval_frame_giant")
        print(f"cgoto260  -O2: frame={g_frame:3d}B frame_refs={g_refs:4d} insns={g_insns:4d} st+rl={g_st_rel}")
        assert g_frame <= 256, f"cgoto260 -O2: hit giant-function cliff, frame={g_frame}B"
        assert g_st_rel <= 1, f"cgoto260 -O2: store+reload regressed ({g_st_rel})"
        check_load_attr_guard_no_spill(g_lines, "cgoto260 -O2")

        # 4,500+ block / 65K+ value CPython _PyEval_EvalFrameDefault-scale check
        # (exceeds old x64ra 4,096-block / 65,536-value ceilings).
        cp_lines = [
            "#include <stdint.h>",
            "typedef struct TypeObj { uint32_t tp_version; uint32_t tp_flags; int64_t tp_extra; } TypeObj;",
            "typedef struct Obj { int64_t ob_refcnt; TypeObj *ob_type; int64_t ob_val; int64_t *ob_dict_values; } Obj;",
            "typedef struct Frame { uint8_t *code; Obj **stack_base; int64_t *locals; int64_t aux; } Frame;",
            "typedef struct Scratch { int64_t a, b, c, d; } Scratch;",
            "__attribute__((noinline)) int64_t ext_helper(Scratch *s, Obj *o, int64_t k) { return s->a+s->b+s->c+s->d+(o?o->ob_val:0)+k; }",
            "__attribute__((noinline)) Obj *deopt_load_attr(Obj *owner, uint32_t idx) { (void)idx; return owner; }",
            "int64_t eval_cpython_scale(Frame *frame, Obj **sp, uint8_t *ip, Obj *pool) {",
            "    int64_t acc = 0;",
            "    static const void *const dt[256] = {",
            *[f"        &&OP_{i if i < 250 else 0}," for i in range(256)],
            "    };",
            "    goto *dt[*ip++];",
            "OP_0: return acc + (*--sp)->ob_val;",
        ]
        for op in range(1, 250):
            cp_lines += [
                f"OP_{op}: {{",
                f"    Scratch tmp_{op};",
                f"    Obj *a_{op} = sp[-1]; Obj *b_{op} = sp[-2];",
                f"    TypeObj *ta_{op} = a_{op}->ob_type; TypeObj *tb_{op} = b_{op}->ob_type;",
                f"    uint32_t v0_{op} = ip[0]; uint32_t v1_{op} = ip[1]; uint32_t v2_{op} = ip[2]; ip += 3;",
                f"    int64_t s1_{op} = a_{op}->ob_val + {op}; int64_t s2_{op} = b_{op}->ob_val ^ {op};",
                f"    if (ta_{op}->tp_version != v0_{op}) {{ sp[-1] = deopt_load_attr(a_{op}, v1_{op}); goto *dt[*ip++]; }}",
                f"    if (tb_{op}->tp_version != v1_{op}) {{ sp[-2] = deopt_load_attr(b_{op}, v2_{op}); goto *dt[*ip++]; }}",
                f"    if (v2_{op} & 1) {{ tmp_{op}.a = s1_{op}; tmp_{op}.b = s2_{op}; tmp_{op}.c = frame->aux; tmp_{op}.d = acc; if (v2_{op} & 2) acc += ext_helper(&tmp_{op}, a_{op}, {op}); else acc -= ext_helper(&tmp_{op}, b_{op}, {op}); }}",
                f"    else if (v2_{op} & 4) {{ int64_t *d_{op} = a_{op}->ob_dict_values; if (!d_{op}) {{ sp[-1] = deopt_load_attr(a_{op}, v2_{op}); goto *dt[*ip++]; }} acc += d_{op}[v2_{op} & 3] + ta_{op}->tp_extra; }}",
                f"    else {{ int64_t r_{op} = (s1_{op} > s2_{op}) ? (s1_{op} - s2_{op}) : (s2_{op} + s1_{op}); acc += r_{op} + tb_{op}->tp_extra; sp[-1] = &pool[r_{op} & 7]; }}",
                "} goto *dt[*ip++];",
            ]
        cp_lines.append("}")
        cp_src = d / "cpython_scale.c"
        cp_obj = d / "cpython_scale.o"
        cp_src.write_text("\n".join(cp_lines) + "\n")
        env = os.environ.copy()
        env["AIR_RA_TRACE"] = "1"
        cp_run = sp.run([str(cc), "-O2", "-c", str(cp_src), "-o", str(cp_obj)], capture_output=True, text=True, check=True, env=env)
        ra_blocks = [int(x) for x in re.findall(r"ssa-residency applied blocks=(\d+)", cp_run.stderr)]
        max_ra_blocks = max(ra_blocks) if ra_blocks else 0
        assert max_ra_blocks > 4096, f"cpython_scale did not enter x64ra past 4096 blocks:\n{cp_run.stderr[-600:]}"
        cp_frame, cp_refs, cp_insns, _, _ = analyze_obj(cp_obj, "eval_cpython_scale")
        print(f"cpython4500 -O2: blocks={max_ra_blocks} frame={cp_frame:3d}B frame_refs={cp_refs:4d} insns={cp_insns:5d}")
        assert cp_frame <= 256, f"cpython4500 -O2: frame exploded to {cp_frame}B"
    return 0


if __name__ == "__main__":
    sys.exit(main())
