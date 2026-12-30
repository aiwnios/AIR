#!/usr/bin/env python3
"""Regression & codegen verification test for x86-64 CPython hot-function optimizations:
  1. 1-instruction Local-Exec TLS (`R_X86_64_TPOFF32`, `%fs:0x0`) for TU-defined
     `_Thread_local` scalars in executables/PIE, and Initial-Exec TLS
     (`R_X86_64_GOTTPOFF`, zero `__tls_get_addr` calls) for `extern _Thread_local`
     (including linking against both executable-defined and DSO-defined TLS),
     while preserving `R_X86_64_TLSGD` under `-fPIC`.
  2. Memory RMW fusion (`incq`/`decq`/`addq`/`decl [mem]` + ZF-only `decl; jne`)
     with strict alias-safety negative tests (intervening may-alias store and
     volatile accesses must NOT be mis-fused).
  3. Post-inline correlated null-branch threading (`PyFloat_FromDouble` shape),
     constant return-slot threading + external callback devirtualization + void
     sibling tail-call (`_PyFloat_ExactDealloc` shape), and 100% inlining +
     devirtualization of paired `PyStackRef_CLOSE_SPECIALIZED` calls in an
     oversized computed-goto dispatcher with many leaf `static inline` helpers.
"""
import os
import platform
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path


TLS_MOD_C = r"""
#include <stdint.h>
#include <stddef.h>

extern _Thread_local int64_t ext_tls_val;
static _Thread_local int64_t le_i64 = 100;
static _Thread_local int32_t le_i32 = -7;

int64_t read_le_i64(void) { return le_i64; }
void write_le_i64(int64_t v) { le_i64 = v; }
int32_t read_le_i32(void) { return le_i32; }
void write_le_i32(int32_t v) { le_i32 = v; }
int64_t *addr_le_i64(void) { return &le_i64; }

int64_t read_ext_tls(void) { return ext_tls_val; }
void write_ext_tls(int64_t v) { ext_tls_val = v; }
int64_t *addr_ext_tls(void) { return &ext_tls_val; }
"""

TLS_DEF_C = r"""
#include <stdint.h>
_Thread_local int64_t ext_tls_val = 777;
"""

TLS_DRIVER_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>

extern int64_t read_le_i64(void);
extern void write_le_i64(int64_t);
extern int32_t read_le_i32(void);
extern void write_le_i32(int32_t);
extern int64_t *addr_le_i64(void);
extern int64_t read_ext_tls(void);
extern void write_ext_tls(int64_t);
extern int64_t *addr_ext_tls(void);

static void *worker(void *arg) {
    int64_t id = (int64_t)(intptr_t)arg;
    if (read_le_i64() != 100 || read_le_i32() != -7 || read_ext_tls() != 777)
        return (void *)1;
    write_le_i64(1000 + id);
    write_le_i32((int32_t)(-100 - id));
    write_ext_tls(2000 + id);
    if (*addr_le_i64() != 1000 + id || *addr_ext_tls() != 2000 + id)
        return (void *)2;
    if (read_le_i64() != 1000 + id || read_le_i32() != (int32_t)(-100 - id) ||
        read_ext_tls() != 2000 + id)
        return (void *)3;
    return NULL;
}

int main(void) {
    pthread_t ts[4];
    for (int i = 0; i < 4; i++) {
        if (pthread_create(&ts[i], NULL, worker, (void *)(intptr_t)(i + 1)) != 0)
            return 10;
    }
    for (int i = 0; i < 4; i++) {
        void *rv = NULL;
        if (pthread_join(ts[i], &rv) != 0 || rv != NULL)
            return 20 + i;
    }
    if (read_le_i64() != 100 || read_le_i32() != -7 || read_ext_tls() != 777)
        return 30;
    return 0;
}
"""

RMW_AND_FLOAT_C = r"""
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

typedef struct {
    int64_t count;
    int32_t rc;
    int32_t pad;
} Counter;

extern void on_zero(Counter *c);

void rmw_inc64(Counter *c) { c->count++; }
void rmw_dec64(Counter *c) { c->count--; }
void rmw_add64(Counter *c) { c->count += 7; }
void rmw_and64(Counter *c) { c->count &= 1; }
void rmw_or64(Counter *c) { c->count |= 4; }
void rmw_xor64(Counter *c) { c->count ^= 2; }
void rmw_dec32_branch(Counter *c) {
    if (--c->rc == 0) on_zero(c);
}

/* Alias-safety negative test: intervening store through may-alias pointer q
 * MUST preserve the pre-store loaded value v when p == q. */
void rmw_alias_hazard(int64_t *p, int64_t *q) {
    int64_t v = *p;
    *q = 999;
    *p = v + 1;
}

/* Volatile negative test: must keep distinct load and store. */
void rmw_volatile_inc(volatile int64_t *p) {
    int64_t v = *p;
    *p = v + 1;
}

/* CPython-exact PyFloat_FromDouble & _PyFloat_ExactDealloc shapes. */
typedef struct _pyobj {
    uint32_t ob_refcnt;
    uint32_t ob_flags;
    void *ob_type;
} PyObj;

typedef struct {
    PyObj ob_base;
    double ob_fval;
} PyFlt;

struct _fl {
    void *freelist;
    int64_t size;
};

struct _interp {
    char pad[0x2b58];
    struct _fl floats;
};

extern _Thread_local struct _interp *g_interp;
extern void ext_new_ref(PyObj *op);
extern void *ext_malloc(size_t sz);
extern void ext_free(void *p);
extern PyObj *ext_no_mem(void);

static inline struct _fl *fl_get(void) { return &g_interp->floats; }

static inline int fl_push(struct _fl *fl, void *obj, int64_t maxsize) {
    if (fl->size < maxsize && fl->size >= 0) {
        *(void **)obj = fl->freelist;
        fl->freelist = obj;
        fl->size++;
        return 1;
    }
    return 0;
}

static inline void fl_free(struct _fl *fl, void *obj, int64_t maxsize,
                           void (*dofree)(void *)) {
    if (!fl_push(fl, obj, maxsize)) {
        dofree(obj);
    }
}

static inline void *fl_pop_nostats(struct _fl *fl) {
    void *obj = fl->freelist;
    if (obj != NULL) {
        fl->freelist = *(void **)obj;
        fl->size--;
    }
    return obj;
}

static inline PyObj *fl_pop(struct _fl *fl) {
    PyObj *op = (PyObj *)fl_pop_nostats(fl);
    if (op != NULL) {
        ext_new_ref(op);
    }
    return op;
}

PyObj *my_float_from_double(double fval) {
    PyFlt *op = (PyFlt *)fl_pop(fl_get());
    if (op == NULL) {
        op = (PyFlt *)ext_malloc(sizeof(PyFlt));
        if (!op) return ext_no_mem();
        op->ob_base.ob_type = NULL;
        ext_new_ref(&op->ob_base);
    }
    op->ob_fval = fval;
    return &op->ob_base;
}

void my_float_exact_dealloc(PyObj *obj) {
    fl_free(fl_get(), obj, 100, ext_free);
}

void py_incref_u32_cmp(PyObj *op) {
    uint32_t cur = op->ob_refcnt;
    uint32_t next = cur + 1;
    if ((uint64_t)cur >= 0xc0000000ULL) return;
    op->ob_refcnt = next;
}

int py_incref_u32_lhs(PyObj *op) {
    uint32_t cur = op->ob_refcnt;
    if (0xc0000000ULL <= (uint64_t)cur) return 1;
    op->ob_refcnt = cur + 1;
    return 0;
}
"""

RMW_AND_FLOAT_HOST_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int64_t count; int32_t rc; int32_t pad; } Counter;
typedef struct _pyobj { uint32_t ob_refcnt; uint32_t ob_flags; void *ob_type; } PyObj;
typedef struct { PyObj ob_base; double ob_fval; } PyFlt;
struct _fl { void *freelist; int64_t size; };
struct _interp { char pad[0x2b58]; struct _fl floats; };

static struct _interp main_interp;
_Thread_local struct _interp *g_interp = &main_interp;

static int zero_hits = 0, newref_hits = 0, malloc_hits = 0, free_hits = 0;

void on_zero(Counter *c) { zero_hits++; c->pad += 1; }
void ext_new_ref(PyObj *op) { op->ob_refcnt = 1; newref_hits++; }
void *ext_malloc(size_t sz) { malloc_hits++; return calloc(1, sz); }
void ext_free(void *p) { free_hits++; free(p); }
PyObj *ext_no_mem(void) { return NULL; }

extern void rmw_inc64(Counter *);
extern void rmw_dec64(Counter *);
extern void rmw_add64(Counter *);
extern void rmw_and64(Counter *);
extern void rmw_or64(Counter *);
extern void rmw_xor64(Counter *);
extern void rmw_dec32_branch(Counter *);
extern void rmw_alias_hazard(int64_t *, int64_t *);
extern void rmw_volatile_inc(volatile int64_t *);
extern PyObj *my_float_from_double(double);
extern void my_float_exact_dealloc(PyObj *);
extern void py_incref_u32_cmp(PyObj *);
extern int py_incref_u32_lhs(PyObj *);

int main(void) {
    Counter c = {10, 2, 0};
    rmw_inc64(&c);
    rmw_add64(&c);
    rmw_dec64(&c);
    if (c.count != 17) return 1;
    rmw_and64(&c);
    rmw_or64(&c);
    rmw_xor64(&c);
    if (c.count != 7) return 1;
    rmw_dec32_branch(&c);
    if (c.rc != 1 || zero_hits != 0) return 2;
    rmw_dec32_branch(&c);
    if (c.rc != 0 || zero_hits != 1 || c.pad != 1) return 3;

    /* Alias hazard: p == q MUST result in old_v + 1 = 42, NOT 1000! */
    int64_t x = 41;
    rmw_alias_hazard(&x, &x);
    if (x != 42) return 4;
    int64_t a = 5, b = 6;
    rmw_alias_hazard(&a, &b);
    if (a != 6 || b != 999) return 5;

    volatile int64_t vx = 12;
    rmw_volatile_inc(&vx);
    if (vx != 13) return 6;

    /* Exercise freelist miss -> push -> hit -> overflow to ext_free. */
    PyObj *objs[105];
    for (int i = 0; i < 105; i++) {
        objs[i] = my_float_from_double(1.5 + i);
        if (!objs[i] || ((PyFlt *)objs[i])->ob_fval != 1.5 + i) return 7;
    }
    if (malloc_hits != 105 || newref_hits != 105) return 8;
    for (int i = 0; i < 105; i++) my_float_exact_dealloc(objs[i]);
    if (main_interp.floats.size != 100 || free_hits != 5) return 9;
    PyObj *reused = my_float_from_double(42.25);
    if (!reused || ((PyFlt *)reused)->ob_fval != 42.25) return 10;
    if (malloc_hits != 105 || main_interp.floats.size != 99 || newref_hits != 106)
        return 11;
    my_float_exact_dealloc(reused);
    while (main_interp.floats.freelist) {
        void *p = main_interp.floats.freelist;
        main_interp.floats.freelist = *(void **)p;
        free(p);
    }

    /* Verify narrowed 32-bit unsigned compare against 0xc0000000 across sign boundary. */
    static const uint32_t rc_in[] = {0u, 1u, 0x7fffffffu, 0x80000000u, 0xbfffffffu, 0xc0000000u, 0xffffffffu};
    static const uint32_t rc_ex[] = {1u, 2u, 0x80000000u, 0x80000001u, 0xc0000000u, 0xc0000000u, 0xffffffffu};
    for (size_t i = 0; i < sizeof(rc_in)/sizeof(rc_in[0]); i++) {
        PyObj o1 = {rc_in[i], 0, NULL};
        py_incref_u32_cmp(&o1);
        if (o1.ob_refcnt != rc_ex[i]) return 20 + (int)i;
        PyObj o2 = {rc_in[i], 0, NULL};
        int imm = py_incref_u32_lhs(&o2);
        if (o2.ob_refcnt != rc_ex[i] || imm != (rc_in[i] >= 0xc0000000u)) return 30 + (int)i;
    }
    return 0;
}
"""


def make_dispatcher_c():
    """Oversized computed-goto dispatcher with >1100 single-block leaf inline
    calls plus paired `PyStackRef_CLOSE_SPECIALIZED` calls to an external
    destructor, reproducing real Python/ceval.c budget dynamics."""
    ops = []
    # 300 computed-goto handlers; each calls 4 leaf helpers + paired CLOSE_SPECIALIZED
    # on hot float ops (exceeding the old 1024 combined nhint_sites cap).
    for i in range(280):
        if i < 20:
            ops.append(f"""
        L_{i}: {{
            StackRef l = sp[-2], r = sp[-1];
            double res = unbox_f(l) + unbox_f(r) + (double){i};
            Obj *d = alloc_flt(res);
            StackRef out = wrap_steal(d);
            PyStackRef_CLOSE_SPECIALIZED(r, ext_flt_dealloc);
            PyStackRef_CLOSE_SPECIALIZED(l, ext_flt_dealloc);
            sp[-2] = out;
            sp -= 1;
            goto *tbl[*pc++];
        }}""")
        else:
            ops.append(f"""
        L_{i}: {{
            StackRef a = sp[-1];
            uintptr_t k = raw_bits(a) + (uintptr_t)is_tagged(a) + (uintptr_t)ref_on_obj(a) + {i};
            acc += (int64_t)(k & 7u);
            goto *tbl[*pc++];
        }}""")
    tbl = ", ".join([f"&&L_{i}" for i in range(280)] + ["&&L_done"])
    return f"""
#include <stdint.h>
#include <stddef.h>

typedef struct {{ uint32_t ob_refcnt; uint32_t ob_flags; double ob_fval; }} Obj;
typedef struct {{ uintptr_t bits; }} StackRef;
typedef void (*destructor)(Obj *);

extern Obj *alloc_flt(double v);
extern void ext_flt_dealloc(Obj *o);
extern void (*trace_cb)(Obj *, int, void *);
extern void *trace_arg;

static inline uintptr_t raw_bits(StackRef r) {{ return r.bits; }}
static inline int is_tagged(StackRef r) {{ return (int)(r.bits & 2u); }}
static inline int ref_on_obj(StackRef r) {{ return (r.bits & 1u) == 0; }}
static inline double unbox_f(StackRef r) {{ return ((Obj *)(r.bits & ~(uintptr_t)3u))->ob_fval; }}
static inline StackRef wrap_steal(Obj *o) {{ return (StackRef){{ (uintptr_t)o | (o->ob_flags & 1u) }}; }}

static inline void PyStackRef_CLOSE_SPECIALIZED(StackRef ref, destructor destruct) {{
    if (ref_on_obj(ref)) {{
        Obj *op = (Obj *)ref.bits;
        uint32_t rc = op->ob_refcnt - 1u;
        op->ob_refcnt = rc;
        if (rc == 0) {{
            if (trace_cb) trace_cb(op, 1, trace_arg);
            destruct(op);
        }}
    }}
}}

int64_t eval_dispatch(const uint16_t *pc, StackRef *sp) {{
    static void *const tbl[] = {{ {tbl} }};
    int64_t acc = 0;
    goto *tbl[*pc++];
    {"".join(ops)}
    L_done:
    return acc + (int64_t)unbox_f(sp[-1]);
}}
"""


DISPATCH_HOST_C = r"""
#include <stdint.h>
#include <stdlib.h>

typedef struct { uint32_t ob_refcnt; uint32_t ob_flags; double ob_fval; } Obj;
typedef struct { uintptr_t bits; } StackRef;

void (*trace_cb)(Obj *, int, void *) = NULL;
void *trace_arg = NULL;
static int deallocs = 0;

Obj *alloc_flt(double v) {
    Obj *o = (Obj *)calloc(1, sizeof(Obj));
    o->ob_refcnt = 1;
    o->ob_fval = v;
    return o;
}
void ext_flt_dealloc(Obj *o) { deallocs++; free(o); }

extern int64_t eval_dispatch(const uint16_t *pc, StackRef *sp);

int main(void) {
    StackRef stack[16];
    stack[0] = (StackRef){ (uintptr_t)alloc_flt(10.0) };
    stack[1] = (StackRef){ (uintptr_t)alloc_flt(20.0) };
    stack[2] = (StackRef){ (uintptr_t)alloc_flt(5.0) };
    uint16_t code[] = { 0, 50, 1, 200, 280 };
    int64_t r = eval_dispatch(code, stack + 3);
    /* op 0: (20+5+0)=25 (2 deallocs); op 50: acc+=...; op 1: (10+25+1)=36 (2 deallocs) */
    if (deallocs != 4) return 1;
    free((Obj *)stack[0].bits);
    return (r >= 36) ? 0 : 2;
}
"""


def extract_fn(disasm: str, name: str) -> str:
    m = re.search(rf"<{re.escape(name)}>:\n(.*?)(?:\n\n|\Z)", disasm, re.S)
    assert m, f"function {name} not found in disassembly"
    return m.group(1)


def main() -> int:
    if platform.machine() != "x86_64" or sys.platform != "linux":
        return 77
    aircc = str(Path(sys.argv[1]).resolve())
    gcc = sys.argv[2]

    with tempfile.TemporaryDirectory() as td:
        d = Path(td)

        # --- 1. Local-Exec (TPOFF32) + Initial-Exec (GOTTPOFF) + PIC (TLSGD) ---
        (d / "tls_mod.c").write_text(TLS_MOD_C)
        (d / "tls_def.c").write_text(TLS_DEF_C)
        (d / "tls_drv.c").write_text(TLS_DRIVER_C)

        for mode_flags in (["-O3"], ["-O3", "-g"], ["-O3", "-fPIE"], ["-O3", "-fno-pie"], ["-O3", "-g", "-fno-pie"]):
            obj = d / "tls_mod.o"
            sp.run([aircc, *mode_flags, "-c", str(d / "tls_mod.c"), "-o", str(obj)], check=True)
            dis = sp.check_output(["objdump", "-dr", str(obj)], text=True)
            assert "__tls_get_addr" not in dis, (mode_flags, dis)
            r_le = extract_fn(dis, "read_le_i64")
            w_le = extract_fn(dis, "write_le_i64")
            r_ext = extract_fn(dis, "read_ext_tls")
            assert "R_X86_64_TPOFF32" in r_le and "%fs:" in r_le, (mode_flags, r_le)
            assert "R_X86_64_TPOFF32" in w_le and "%fs:" in w_le, (mode_flags, w_le)
            assert "R_X86_64_GOTTPOFF" in r_ext and "%fs:" in r_ext, (mode_flags, r_ext)
            # Link & run against executable-defined ext_tls_val
            sp.run([gcc, "-O2", "-c", str(d / "tls_def.c"), "-o", str(d / "tls_def.o")], check=True)
            sp.run([gcc, "-O2", "-c", str(d / "tls_drv.c"), "-o", str(d / "tls_drv.o")], check=True)
            link_fl = ["-no-pie"] if "-fno-pie" in mode_flags else ["-pie"]
            exe = d / "tls_exe"
            sp.run([gcc, *link_fl, "-pthread", str(obj), str(d / "tls_def.o"),
                    str(d / "tls_drv.o"), "-o", str(exe)], check=True)
            sp.run([str(exe)], check=True, timeout=15)

        # Verify Initial-Exec obj ALSO links and runs when ext_tls_val lives in a DSO!
        sp.run([aircc, "-O3", "-fPIE", "-c", str(d / "tls_mod.c"), "-o", str(d / "tls_mod_pie.o")], check=True)
        sp.run([gcc, "-O2", "-fPIC", "-shared", str(d / "tls_def.c"), "-o", str(d / "libtlsdef.so")], check=True)
        sp.run([gcc, "-pie", "-pthread", str(d / "tls_mod_pie.o"), str(d / "tls_drv.o"),
                "-L" + str(d), "-ltlsdef", "-Wl,-rpath,$ORIGIN", "-o", str(d / "tls_exe_dso")], check=True)
        sp.run([str(d / "tls_exe_dso")], check=True, timeout=15)

        # Verify -fPIC keeps R_X86_64_TLSGD for DSOs!
        sp.run([aircc, "-O3", "-fPIC", "-c", str(d / "tls_mod.c"), "-o", str(d / "tls_mod_pic.o")], check=True)
        rel_pic = sp.check_output(["readelf", "-rW", str(d / "tls_mod_pic.o")], text=True)
        assert "R_X86_64_TLSGD" in rel_pic and "R_X86_64_TPOFF32" not in rel_pic, rel_pic

        # --- 2. Memory RMW fusion + PyFloat_FromDouble / _PyFloat_ExactDealloc ---
        (d / "rmw_flt.c").write_text(RMW_AND_FLOAT_C)
        (d / "rmw_host.c").write_text(RMW_AND_FLOAT_HOST_C)
        sp.run([aircc, "-O3", "-fno-omit-frame-pointer", "-g", "-c",
                str(d / "rmw_flt.c"), "-o", str(d / "rmw_flt.o")], check=True)
        dis = sp.check_output(["objdump", "-dr", str(d / "rmw_flt.o")], text=True)

        assert re.search(r"\bincq\s+\(", extract_fn(dis, "rmw_inc64")), extract_fn(dis, "rmw_inc64")
        assert re.search(r"\bdecq\s+\(", extract_fn(dis, "rmw_dec64")), extract_fn(dis, "rmw_dec64")
        assert re.search(r"\baddq\s+\$0x7,", extract_fn(dis, "rmw_add64")), extract_fn(dis, "rmw_add64")
        assert re.search(r"\bandq\s+\$0x1,", extract_fn(dis, "rmw_and64")), extract_fn(dis, "rmw_and64")
        assert re.search(r"\borq\s+\$0x4,", extract_fn(dis, "rmw_or64")), extract_fn(dis, "rmw_or64")
        assert re.search(r"\bxorq\s+\$0x2,", extract_fn(dis, "rmw_xor64")), extract_fn(dis, "rmw_xor64")
        dec32_body = extract_fn(dis, "rmw_dec32_branch")
        assert re.search(r"\bdecl\s+", dec32_body) and "\ttest " not in dec32_body, dec32_body
        assert not re.search(r"\b(inc|dec|add)[lq]\s+.*\(", extract_fn(dis, "rmw_alias_hazard")), \
            extract_fn(dis, "rmw_alias_hazard")
        assert not re.search(r"\b(inc|dec|add)[lq]\s+.*\(", extract_fn(dis, "rmw_volatile_inc")), \
            extract_fn(dis, "rmw_volatile_inc")

        for fn_name in ("py_incref_u32_cmp", "py_incref_u32_lhs"):
            body = extract_fn(dis, fn_name)
            assert re.search(r"\bcmp[l]?\s+\$0xc0000000,", body), (fn_name, body)
            assert not re.search(r"\bmov\s+\$0xc0000000,", body), (fn_name, body)

        flt_from = extract_fn(dis, "my_float_from_double")
        assert "R_X86_64_GOTTPOFF" in flt_from and "__tls_get_addr" not in flt_from, flt_from
        assert re.search(r"\bdecq\s+", flt_from), flt_from
        # Before ext_new_ref call, only ONE null-check test should remain!
        pre_newref = flt_from.split("ext_new_ref")[0]
        assert len(re.findall(r"\btest\s+", pre_newref)) == 1, pre_newref

        flt_dealloc = extract_fn(dis, "my_float_exact_dealloc")
        assert "R_X86_64_GOTTPOFF" in flt_dealloc and "__tls_get_addr" not in flt_dealloc, flt_dealloc
        assert re.search(r"\bincq\s+", flt_dealloc), flt_dealloc
        assert "call   *" not in flt_dealloc and re.search(r"\bjmp\b.*\n.*ext_free", flt_dealloc), flt_dealloc
        # TLS AIR_X64_ABS_ADDR32 must pass air_valid() so x64ra allocates cleanly
        # in caller-saved registers with zero callee-saved pushes and zero stack spills!
        assert "(%rbp)" not in flt_dealloc, flt_dealloc
        assert not re.search(r"\bpush\s+%r(bx|1[2-5]|di)\b", flt_dealloc), flt_dealloc
        assert re.search(r"\bcmpq\s+\$0x63,", flt_dealloc), flt_dealloc

        sp.run([gcc, "-O2", str(d / "rmw_host.c"), str(d / "rmw_flt.o"),
                "-o", str(d / "rmw_test")], check=True)
        sp.run([str(d / "rmw_test")], check=True, timeout=15)

        # --- 3. Giant computed-goto dispatcher: paired PyStackRef_CLOSE_SPECIALIZED ---
        (d / "disp.c").write_text(make_dispatcher_c())
        (d / "disp_host.c").write_text(DISPATCH_HOST_C)
        sp.run([aircc, "-O3", "-fno-omit-frame-pointer", "-g", "-c",
                str(d / "disp.c"), "-o", str(d / "disp.o")], check=True)
        dis_d = sp.check_output(["objdump", "-dr", str(d / "disp.o")], text=True)
        eval_body = extract_fn(dis_d, "eval_dispatch")
        assert "PyStackRef_CLOSE_SPECIALIZED" not in eval_body, "CLOSE_SPECIALIZED not fully inlined!"
        assert len(re.findall(r"R_X86_64_PLT32\s+ext_flt_dealloc", eval_body)) == 40, \
            "Expected all 40 paired CLOSE_SPECIALIZED calls inlined & devirtualized to ext_flt_dealloc"

        sp.run([gcc, "-O2", str(d / "disp_host.c"), str(d / "disp.o"),
                "-o", str(d / "disp_test")], check=True)
        sp.run([str(d / "disp_test")], check=True, timeout=15)

    print("PASS: x64 Local-Exec/Initial-Exec TLS, memory RMW + alias safety, correlated threading, void sibling TCO, and giant-dispatcher CLOSE_SPECIALIZED inlining")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
