#!/usr/bin/env python3
"""Verify guard branch fusion, cold deopt sinking, memory-operand CMP/TEST,
and giant-evaluator scaling (>4,500 blocks) against GCC oracle parity."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

AIRCC = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else ""
GCC = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else "gcc"

HOT_GUARDS_C = r'''
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint64_t tp_flags;
    uint32_t tp_version_tag;
    uint16_t tp_dictoffset;
    uint16_t tp_kind;
    int8_t   tp_s8;
    uint8_t  tp_u8;
    int16_t  tp_s16;
} PyTypeObject;

typedef struct {
    int64_t ob_refcnt;
    PyTypeObject *ob_type;
    uint64_t ob_value;
    uint64_t *ob_values;
} PyObject;

typedef struct {
    uint8_t op;
    uint8_t arg;
    uint16_t cache_ver;
    uint16_t index;
    uint16_t flags;
} Instr;

extern PyObject *deopt_attr(PyObject *owner, uint32_t arg);
extern PyObject *deopt_binop(PyObject *l, PyObject *r, uint32_t op);

#define DEOPT_IF(cond, label) do { if (__builtin_expect((cond), 0)) goto label; } while (0)

/* Hot LOAD_ATTR_INSTANCE_VALUE-style guard chain. */
PyObject *hot_load_attr(const Instr *ip, PyObject **sp, PyTypeObject *t0, uint32_t expected_ver) {
    uint8_t op = ip->op;
    uint8_t arg = ip->arg;
    uint16_t cver = ip->cache_ver;
    uint16_t idx = ip->index;
    if (op == 1) {
        PyObject *owner = sp[-1];
        PyTypeObject *tp = owner->ob_type;
        DEOPT_IF(tp->tp_version_tag != expected_ver + 3u, deopt_1);
        DEOPT_IF(tp->tp_kind != cver, deopt_1);
        DEOPT_IF((tp->tp_flags & 0x400u) == 0, deopt_1);
        DEOPT_IF(owner->ob_refcnt == 0, deopt_1);
        DEOPT_IF(tp->tp_u8 == 255u, deopt_1);
        DEOPT_IF(tp->tp_s8 < -10, deopt_1);
        DEOPT_IF(tp->tp_s16 > 500, deopt_1);
        uint64_t *vals = owner->ob_values;
        DEOPT_IF(vals == NULL, deopt_1);
        sp[-1] = (PyObject *)vals[idx];
        return sp[-1];
    deopt_1:
        return deopt_attr(owner, arg);
    } else {
        PyObject *right = *--sp;
        PyObject *left = sp[-1];
        DEOPT_IF(left->ob_type != t0, deopt_2);
        DEOPT_IF(right->ob_type != t0, deopt_2);
        left->ob_value += right->ob_value;
        return left;
    deopt_2:
        return deopt_binop(left, right, op);
    }
}

/* Memory-ordering / aliasing soundness checks: intervening store or volatile
 * must NOT allow a load to sink past a write or lose volatile semantics. */
int alias_store_guard(uint32_t *p, uint32_t *q, uint32_t expect) {
    uint32_t before = *p;
    *q = 0xdeadbeefu;
    if (before != expect) return -1;
    return (int)(*p & 0xffffu);
}

int volatile_guard(volatile uint32_t *p, uint32_t expect) {
    uint32_t v = *p;
    if (v != expect) return 0;
    return 1;
}

int narrow_cmp_matrix(const PyTypeObject *tp, uint8_t u8, int8_t s8,
                      uint16_t u16, int16_t s16, uint32_t u32) {
    int acc = 0;
    if (tp->tp_u8 == u8) acc |= 1;
    if (tp->tp_u8 < u8) acc |= 2;
    if (tp->tp_u8 > 200u) acc |= 4;
    if (tp->tp_s8 == s8) acc |= 8;
    if (tp->tp_s8 < s8) acc |= 16;
    if (tp->tp_s8 < -5) acc |= 32;
    if (tp->tp_kind == u16) acc |= 64;
    if (tp->tp_kind >= 0x8000u) acc |= 128;
    if (tp->tp_s16 == s16) acc |= 256;
    if (tp->tp_s16 < -100) acc |= 512;
    if (tp->tp_version_tag == u32) acc |= 1024;
    if (tp->tp_version_tag > 0x80000000u) acc |= 2048;
    if ((tp->tp_flags & 0x00040000ULL) != 0) acc |= 4096;
    if ((tp->tp_flags & 0x100000000ULL) != 0) acc |= 8192;
    /* Native i32 comparisons must interpret the bits according to the
       comparison, not the signedness of the folded load. */
    if ((int32_t)tp->tp_version_tag < 0) acc |= 16384;
    if ((int32_t)tp->tp_version_tag < (int32_t)u32) acc |= 32768;
    if ((int32_t)u32 < (int32_t)tp->tp_version_tag) acc |= 65536;
    if ((int32_t)tp->tp_version_tag >= -1) acc |= 131072;
    return acc;
}
'''


def make_switch_dispatcher(ncases: int, fn_name: str) -> str:
    lines = [
        '#include <stdint.h>',
        '#include <stddef.h>',
        'typedef struct { uint64_t flags; uint32_t ver; uint16_t off; uint16_t kind; } Ty;',
        'typedef struct { int64_t rc; Ty *tp; uint64_t val; uint64_t *vals; } Obj;',
        'typedef struct { uint8_t op, arg; uint16_t cver, idx, flg; } Insn;',
        'extern Obj *deopt_sw(Obj *, uint32_t);',
        'extern Obj *err_sw(int, Obj *);',
        '#define DEOPT_IF(c, l) do { if (__builtin_expect((c), 0)) goto l; } while (0)',
        f'Obj *{fn_name}(const Insn *ip, Obj **sp, Obj **loc, Ty *t0, uint32_t ev) {{',
        '  int err = 0;',
        '  for (;;) {',
        '    uint32_t op = ip->op | ((uint32_t)ip->flg << 8);',
        '    uint8_t arg = ip->arg; uint16_t cv = ip->cver, idx = ip->idx; ip++;',
        '    switch (op) {',
    ]
    for i in range(ncases):
        if i == 0:
            lines.append('    case 0: return *--sp;')
        elif i % 3 == 0:
            lines.append(f'''    case {i}: {{
      Obj *o = sp[-1]; Ty *tp = o->tp;
      DEOPT_IF(tp->ver != ev + {i}u, d_{i});
      DEOPT_IF(tp->kind != cv, d_{i});
      DEOPT_IF((tp->flags & {1 << (i % 12)}u) == 0, d_{i});
      uint64_t *vs = o->vals;
      DEOPT_IF(vs == 0, d_{i});
      sp[-1] = (Obj *)vs[idx];
      break;
    d_{i}:
      sp[-1] = deopt_sw(o, {i}u);
      if (!sp[-1]) {{ err = {i}; goto err_out; }}
      break;
    }}''')
        elif i % 3 == 1:
            lines.append(f'''    case {i}: {{
      Obj *r = *--sp; Obj *l = sp[-1];
      DEOPT_IF(l->tp != t0, d_{i});
      DEOPT_IF(r->tp != t0, d_{i});
      l->val += r->val + {i}u;
      break;
    d_{i}:
      sp[-1] = deopt_sw(l, {i}u);
      if (!sp[-1]) {{ err = {i}; goto err_out; }}
      break;
    }}''')
        else:
            lines.append(f'    case {i}: *sp++ = loc[(arg + {i}) & 15]; break;')
    lines.append('    default: err = 999; goto err_out;\n    }\n  }\nerr_out: return err_sw(err, sp[-1]);\n}')
    return '\n'.join(lines)


def make_cgoto_120() -> str:
    lines = [
        '#include <stdint.h>',
        '#include <stddef.h>',
        'typedef struct { uint64_t flags; uint32_t ver; uint16_t off; uint16_t kind; } Ty;',
        'typedef struct { int64_t rc; Ty *tp; uint64_t val; uint64_t *vals; } Obj;',
        'typedef struct { uint8_t op, arg; uint16_t cver, idx, flg; } Insn;',
        'extern Obj *deopt_sw(Obj *, uint32_t);',
        'extern Obj *err_sw(int, Obj *);',
        '#define DEOPT_IF(c, l) do { if (__builtin_expect((c), 0)) goto l; } while (0)',
        '#define DISPATCH() do { op = ip->op; arg = ip->arg; cv = ip->cver; idx = ip->idx; ip++; goto *jt[op]; } while (0)',
        'Obj *eval_cgoto_120(const Insn *ip, Obj **sp, Obj **loc, Ty *t0, uint32_t ev) {',
        '  static void *const jt[120] = {' + ','.join(f'&&L_{i}' for i in range(120)) + '};',
        '  int err = 0; uint8_t op, arg; uint16_t cv, idx;',
        '  DISPATCH();',
    ]
    for i in range(120):
        if i == 0:
            lines.append('  L_0: return *--sp;')
        elif i % 3 == 0:
            lines.append(f'''  L_{i}: {{
    Obj *o = sp[-1]; Ty *tp = o->tp;
    DEOPT_IF(tp->ver != ev + {i}u, d_{i});
    DEOPT_IF(tp->kind != cv, d_{i});
    DEOPT_IF((tp->flags & {1 << (i % 12)}u) == 0, d_{i});
    uint64_t *vs = o->vals;
    DEOPT_IF(vs == 0, d_{i});
    sp[-1] = (Obj *)vs[idx];
    DISPATCH();
  d_{i}:
    sp[-1] = deopt_sw(o, {i}u);
    if (!sp[-1]) {{ err = {i}; goto err_out; }}
    DISPATCH();
  }}''')
        elif i % 3 == 1:
            lines.append(f'''  L_{i}: {{
    Obj *r = *--sp; Obj *l = sp[-1];
    DEOPT_IF(l->tp != t0, d_{i});
    DEOPT_IF(r->tp != t0, d_{i});
    l->val += r->val + {i}u;
    DISPATCH();
  d_{i}:
    sp[-1] = deopt_sw(l, {i}u);
    if (!sp[-1]) {{ err = {i}; goto err_out; }}
    DISPATCH();
  }}''')
        else:
            lines.append(f'  L_{i}: *sp++ = loc[(arg + {i}) & 15]; DISPATCH();')
    lines.append('err_out: return err_sw(err, sp[-1]);\n}')
    return '\n'.join(lines)


HARNESS_C = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t tp_flags;
    uint32_t tp_version_tag;
    uint16_t tp_dictoffset;
    uint16_t tp_kind;
    int8_t   tp_s8;
    uint8_t  tp_u8;
    int16_t  tp_s16;
} PyTypeObject;

typedef struct {
    int64_t ob_refcnt;
    PyTypeObject *ob_type;
    uint64_t ob_value;
    uint64_t *ob_values;
} PyObject;

typedef struct {
    uint8_t op;
    uint8_t arg;
    uint16_t cache_ver;
    uint16_t index;
    uint16_t flags;
} Instr;

typedef struct { uint64_t flags; uint32_t ver; uint16_t off; uint16_t kind; } Ty;
typedef struct { int64_t rc; Ty *tp; uint64_t val; uint64_t *vals; } Obj;
typedef struct { uint8_t op, arg; uint16_t cver, idx, flg; } Insn;

static uint64_t g_deopt_log = 0;
static PyObject g_fallback = { .ob_refcnt = 99, .ob_value = 0x12345678ULL };
static Obj g_sw_fallback = { .rc = 77, .val = 0xabcdef01ULL };
static Obj g_sw_err = { .rc = 1, .val = 0xeee00000ULL };

PyObject *deopt_attr(PyObject *owner, uint32_t arg) {
    g_deopt_log = (g_deopt_log * 131u) ^ (owner->ob_value + arg + 1u);
    return &g_fallback;
}
PyObject *deopt_binop(PyObject *l, PyObject *r, uint32_t op) {
    g_deopt_log = (g_deopt_log * 131u) ^ (l->ob_value + r->ob_value + op + 7u);
    return &g_fallback;
}
Obj *deopt_sw(Obj *o, uint32_t op) {
    g_deopt_log = (g_deopt_log * 131u) ^ (o->val + op * 17u + 3u);
    if (op == 99u) return NULL;
    return &g_sw_fallback;
}
Obj *err_sw(int err, Obj *cur) {
    g_deopt_log = (g_deopt_log * 131u) ^ ((uint64_t)(unsigned)err * 257u + (cur ? cur->val : 0u));
    g_sw_err.val = (uint64_t)(unsigned)err;
    return &g_sw_err;
}

extern PyObject *hot_load_attr(const Instr *, PyObject **, PyTypeObject *, uint32_t);
extern int alias_store_guard(uint32_t *, uint32_t *, uint32_t);
extern int volatile_guard(volatile uint32_t *, uint32_t);
extern int narrow_cmp_matrix(const PyTypeObject *, uint8_t, int8_t, uint16_t, int16_t, uint32_t);
extern Obj *eval_switch_120(const Insn *, Obj **, Obj **, Ty *, uint32_t);
extern Obj *eval_cgoto_120(const Insn *, Obj **, Obj **, Ty *, uint32_t);

int main(void) {
    uint64_t acc = 0;

    /* 1. hot_load_attr fast path + every guard deopt path */
    PyTypeObject tp = {
        .tp_flags = 0x400u | 0x00040000ULL,
        .tp_version_tag = 103u,
        .tp_kind = 0x1234u,
        .tp_s8 = 0,
        .tp_u8 = 42u,
        .tp_s16 = 250,
    };
    PyObject attr_val = { .ob_refcnt = 5, .ob_type = &tp, .ob_value = 9001u };
    uint64_t slots[4] = { 0, (uint64_t)(uintptr_t)&attr_val, 0, 0 };
    PyObject owner = { .ob_refcnt = 3, .ob_type = &tp, .ob_value = 77u, .ob_values = slots };
    PyObject right = { .ob_refcnt = 3, .ob_type = &tp, .ob_value = 23u, .ob_values = slots };
    PyObject *stk[8];
    Instr ins = { .op = 1, .arg = 5, .cache_ver = 0x1234u, .index = 1 };

    /* Fast path */
    stk[0] = &owner;
    PyObject *r = hot_load_attr(&ins, stk + 1, &tp, 100u);
    acc = (acc * 31u) ^ r->ob_value;

    /* Trigger each guard individually */
    tp.tp_version_tag = 104u;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    tp.tp_version_tag = 103u;

    tp.tp_kind = 0x9999u;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    tp.tp_kind = 0x1234u;

    tp.tp_flags = 0;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    tp.tp_flags = 0x400u;

    owner.ob_refcnt = 0;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    owner.ob_refcnt = 3;

    tp.tp_u8 = 255u;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    tp.tp_u8 = 42u;

    tp.tp_s8 = -11;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    tp.tp_s8 = -10;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;

    tp.tp_s16 = 501;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;
    tp.tp_s16 = 500;
    stk[0] = &owner; acc = (acc * 31u) ^ hot_load_attr(&ins, stk + 1, &tp, 100u)->ob_value;

    /* Binop fast path + deopt path */
    ins.op = 2;
    stk[0] = &owner; stk[1] = &right;
    r = hot_load_attr(&ins, stk + 2, &tp, 100u);
    acc = (acc * 31u) ^ r->ob_value;
    PyTypeObject other_tp = tp;
    right.ob_type = &other_tp;
    stk[0] = &owner; stk[1] = &right;
    r = hot_load_attr(&ins, stk + 2, &tp, 100u);
    acc = (acc * 31u) ^ r->ob_value;

    /* 2. Aliasing & volatile soundness */
    uint32_t cell = 0x55551234u;
    int a1 = alias_store_guard(&cell, &cell, 0x55551234u); /* aliased! must see 0x55551234 BEFORE write, then 0xbeef AFTER */
    uint32_t cell2 = 0x11112222u, cell3 = 0;
    int a2 = alias_store_guard(&cell2, &cell3, 0x11112222u);
    int a3 = alias_store_guard(&cell2, &cell3, 0x99999999u);
    volatile uint32_t vcell = 77u;
    int v1 = volatile_guard(&vcell, 77u);
    int v2 = volatile_guard(&vcell, 78u);
    acc ^= ((uint64_t)(unsigned)a1 << 32) ^ (uint64_t)(unsigned)a2 ^ (uint64_t)(unsigned)a3 ^ (uint64_t)(v1 * 3 + v2);

    /* 3. Narrow signed/unsigned boundary matrix */
    static const uint8_t u8s[] = {0, 1, 127, 128, 200, 201, 255};
    static const int8_t s8s[] = {-128, -10, -6, -5, 0, 1, 127};
    static const uint16_t u16s[] = {0, 1, 0x7fffu, 0x8000u, 0xffffu};
    static const int16_t s16s[] = {-32768, -101, -100, 0, 500, 32767};
    static const uint32_t u32s[] = {0u, 1u, 0x7fffffffu, 0x80000000u, 0xffffffffu};
    for (unsigned i = 0; i < 7; i++) {
        for (unsigned j = 0; j < 5; j++) {
            PyTypeObject t = {
                .tp_flags = ((i & 1) ? 0x00040000ULL : 0ULL) | ((j & 1) ? 0x100000000ULL : 0ULL),
                .tp_version_tag = u32s[j],
                .tp_kind = u16s[j],
                .tp_s8 = s8s[i],
                .tp_u8 = u8s[i],
                .tp_s16 = s16s[j % 6],
            };
            int m = narrow_cmp_matrix(&t, u8s[(i + 1) % 7], s8s[(i + 2) % 7],
                                      u16s[(j + 1) % 5], s16s[(j + 1) % 6], u32s[(j + 2) % 5]);
            acc = (acc * 131u) ^ (uint64_t)(unsigned)m;
        }
    }

    /* 4. 120-case switch & computed-goto dispatchers (fast + deopt + error) */
    Ty sw_t0 = { .flags = 0xfffu, .ver = 1003u, .kind = 0x42u };
    Ty sw_t1 = { .flags = 0xfffu, .ver = 1006u, .kind = 0x42u };
    Obj objs[16];
    uint64_t sw_vals[4];
    for (unsigned i = 0; i < 16; i++) {
        objs[i] = (Obj){ .rc = 10, .tp = &sw_t0, .val = 100u + i * 7u, .vals = sw_vals };
    }
    sw_vals[0] = (uint64_t)(uintptr_t)&objs[3];
    sw_vals[1] = (uint64_t)(uintptr_t)&objs[5];
    Obj *locs[16];
    for (unsigned i = 0; i < 16; i++) locs[i] = &objs[i];
    Obj *sw_stk[32];

    Insn prog1[] = {
        { .op = 2, .arg = 1 },                     /* push loc[3] */
        { .op = 3, .arg = 0, .cver = 0x42u, .idx = 1 }, /* LOAD_ATTR fast path -> objs[5] */
        { .op = 5, .arg = 2 },                     /* push loc[7] */
        { .op = 1, .arg = 0 },                     /* BINOP fast path */
        { .op = 6, .arg = 0, .cver = 0x42u, .idx = 0 }, /* deopt (ver mismatch) */
        { .op = 0 },                               /* return */
    };
    Obj *res_sw = eval_switch_120(prog1, sw_stk, locs, &sw_t0, 1000u);
    acc = (acc * 131u) ^ res_sw->val ^ objs[5].val;
    Obj *res_cg = eval_cgoto_120(prog1, sw_stk, locs, &sw_t0, 1000u);
    acc = (acc * 131u) ^ res_cg->val ^ objs[5].val;

    /* Error path via op=99 deopt returning NULL */
    Insn prog2[] = {
        { .op = 2, .arg = 0 },
        { .op = 99, .arg = 0, .cver = 0x99u, .idx = 0 },
        { .op = 0 },
    };
    Obj *e1 = eval_switch_120(prog2, sw_stk, locs, &sw_t1, 1000u);
    Obj *e2 = eval_cgoto_120(prog2, sw_stk, locs, &sw_t1, 1000u);
    acc = (acc * 131u) ^ e1->val ^ e2->val ^ g_deopt_log;

    printf("%016llx\n", (unsigned long long)acc);
    return 0;
}
'''


def disasm_stats(obj: Path, fn_name: str):
    out = sp.check_output(
        ["objdump", "-d", "-M", "intel", f"--disassemble={fn_name}", str(obj)],
        text=True,
    )
    jmps = jccs = jcc_jmp = mem_cmp = mem_test = 0
    prev_mn = ""
    ret_addrs = []
    call_addrs = []
    for line in out.splitlines():
        m = re.match(r"\s+([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s*(\S+)(.*)", line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        mn = m.group(3)
        ops = m.group(4).strip()
        raw_bytes = m.group(2).strip()
        if mn == "jmp" and not raw_bytes.startswith("ff "):
            jmps += 1
            if prev_mn.startswith("j") and prev_mn != "jmp":
                jcc_jmp += 1
        elif mn.startswith("j") and mn != "jmp":
            jccs += 1
        if mn == "cmp" and "PTR [" in ops:
            mem_cmp += 1
        if mn == "test" and "PTR [" in ops:
            mem_test += 1
        if mn == "ret":
            ret_addrs.append(addr)
        if mn == "call" and raw_bytes == "e8 00 00 00 00":
            call_addrs.append(addr)
        prev_mn = mn
    sz = int(sp.check_output(["size", str(obj)], text=True).splitlines()[1].split()[0])
    return {
        "text": sz,
        "jmps": jmps,
        "jccs": jccs,
        "jcc_jmp": jcc_jmp,
        "mem_cmp": mem_cmp,
        "mem_test": mem_test,
        "ret_addrs": ret_addrs,
        "call_addrs": call_addrs,
        "disasm": out,
    }


def main():
    with tempfile.TemporaryDirectory(prefix="air-guard-fusion-") as tmp:
        d = Path(tmp)
        hot_c = d / "hot.c"
        sw_c = d / "switch120.c"
        cg_c = d / "cgoto120.c"
        giant_c = d / "switch420.c"
        harness_c = d / "harness.c"

        hot_c.write_text(HOT_GUARDS_C)
        sw_c.write_text(make_switch_dispatcher(120, "eval_switch_120"))
        cg_c.write_text(make_cgoto_120())
        giant_c.write_text(make_switch_dispatcher(420, "eval_switch_420"))
        harness_c.write_text(HARNESS_C)

        # GCC reference oracle + baseline stats
        gcc_hot = d / "gcc_hot.o"
        gcc_sw = d / "gcc_sw.o"
        gcc_cg = d / "gcc_cg.o"
        sp.run([GCC, "-O2", "-c", hot_c, "-o", gcc_hot], check=True)
        sp.run([GCC, "-O2", "-c", sw_c, "-o", gcc_sw], check=True)
        sp.run([GCC, "-O2", "-c", cg_c, "-o", gcc_cg], check=True)
        sp.run([GCC, "-O2", "-no-pie", harness_c, gcc_hot, gcc_sw, gcc_cg, "-o", d / "ref"], check=True)
        expected = sp.check_output([d / "ref"], text=True).strip()

        gcc_sw_st = disasm_stats(gcc_sw, "eval_switch_120")
        gcc_cg_st = disasm_stats(gcc_cg, "eval_cgoto_120")

        for opt in ("-O2", "-O3"):
            air_hot = d / f"air_hot_{opt[1:]}.o"
            air_sw = d / f"air_sw_{opt[1:]}.o"
            air_cg = d / f"air_cg_{opt[1:]}.o"
            sp.run([AIRCC, opt, "-c", hot_c, "-o", air_hot], check=True)
            sp.run([AIRCC, opt, "-c", sw_c, "-o", air_sw], check=True)
            sp.run([AIRCC, opt, "-c", cg_c, "-o", air_cg], check=True)

            # 1. Exact GCC oracle parity
            exe = d / f"air_run_{opt[1:]}"
            sp.run([GCC, "-O2", "-no-pie", harness_c, air_hot, air_sw, air_cg, "-o", exe], check=True)
            got = sp.check_output([exe], text=True).strip()
            assert got == expected, f"{opt} oracle mismatch: got={got} expected={expected}"

            # 2. Hot LOAD_ATTR_INSTANCE_VALUE guard chain checks
            hot_st = disasm_stats(air_hot, "hot_load_attr")
            assert hot_st["jcc_jmp"] == 0, f"{opt} hot_load_attr had jcc+jmp:\n{hot_st['disasm']}"
            assert hot_st["mem_cmp"] >= 6, f"{opt} hot_load_attr expected >=6 folded mem_cmp, got {hot_st['mem_cmp']}:\n{hot_st['disasm']}"
            assert hot_st["mem_test"] >= 1, f"{opt} hot_load_attr expected folded mem_test, got {hot_st['mem_test']}:\n{hot_st['disasm']}"
            # Cold deopt tail calls must sit after the hot fast-path returns.
            assert hot_st["ret_addrs"], "expected fast-path ret in hot_load_attr"
            last_hot_ret = max(hot_st["ret_addrs"])
            assert "jmp" in hot_st["disasm"].split(f"{last_hot_ret:x}:")[1], (
                f"{opt} hot_load_attr cold deopt tail not sunk after hot returns:\n{hot_st['disasm']}"
            )

            # 3. 120-case switch dispatcher checks
            sw_st = disasm_stats(air_sw, "eval_switch_120")
            assert sw_st["jcc_jmp"] == 0, f"{opt} eval_switch_120 had {sw_st['jcc_jmp']} jcc+jmp double-branches"
            assert sw_st["mem_cmp"] >= 120, f"{opt} eval_switch_120 expected >=120 folded mem_cmp, got {sw_st['mem_cmp']}"
            assert sw_st["mem_test"] >= 30, f"{opt} eval_switch_120 expected >=30 folded mem_test, got {sw_st['mem_test']}"
            max_sw_jmps = int(gcc_sw_st["jmps"] * 1.25) + 5
            assert sw_st["jmps"] <= max_sw_jmps, (
                f"{opt} eval_switch_120 too many jmps: {sw_st['jmps']} vs gcc {gcc_sw_st['jmps']}"
            )
            # Cold deopt calls must sink past the fast-path return (case 0) or sit in the cold tail.
            if sw_st["call_addrs"]:
                first_call = min(sw_st["call_addrs"])
                assert first_call > sw_st["text"] * 0.45, (
                    f"{opt} eval_switch_120 cold deopt calls not sunk (first call at {first_call:#x} of {sw_st['text']:#x})"
                )

            # 4. 120-case computed-goto dispatcher checks
            cg_st = disasm_stats(air_cg, "eval_cgoto_120")
            assert cg_st["jcc_jmp"] == 0, f"{opt} eval_cgoto_120 had {cg_st['jcc_jmp']} jcc+jmp double-branches"
            assert cg_st["mem_cmp"] >= 120, f"{opt} eval_cgoto_120 expected >=120 folded mem_cmp, got {cg_st['mem_cmp']}"
            max_cg_jmps = int(gcc_cg_st["jmps"] * 1.15) + 5
            assert cg_st["jmps"] <= max_cg_jmps, (
                f"{opt} eval_cgoto_120 too many jmps: {cg_st['jmps']} vs gcc {gcc_cg_st['jmps']}"
            )

        # 5. Giant-evaluator scaling check (>4,500 AIR blocks, >4,453 CPython threshold)
        air_giant = d / "air_giant_O3.o"
        sp.run([AIRCC, "-O3", "-c", giant_c, "-o", air_giant], check=True)
        giant_st = disasm_stats(air_giant, "eval_switch_420")
        assert giant_st["jcc_jmp"] == 0, f"giant eval_switch_420 had {giant_st['jcc_jmp']} jcc+jmp"
        assert giant_st["mem_cmp"] >= 400, f"giant eval_switch_420 expected >=400 mem_cmp, got {giant_st['mem_cmp']}"
        assert giant_st["mem_test"] >= 100, f"giant eval_switch_420 expected >=100 mem_test, got {giant_st['mem_test']}"

        print(
            f"air_c23_guard_branch_fusion: PASS "
            f"(oracle={expected}, sw120_O3={sw_st['text']}B/{sw_st['jmps']}jmp/{sw_st['jcc_jmp']}jcc+jmp/"
            f"{sw_st['mem_cmp']}mem_cmp+{sw_st['mem_test']}mem_test vs gcc={gcc_sw_st['text']}B/{gcc_sw_st['jmps']}jmp, "
            f"cg120_O3={cg_st['text']}B/{cg_st['jmps']}jmp/{cg_st['jcc_jmp']}jcc+jmp, "
            f"giant420={giant_st['text']}B/{giant_st['jmps']}jmp/{giant_st['jcc_jmp']}jcc+jmp)"
        )


if __name__ == "__main__":
    main()
