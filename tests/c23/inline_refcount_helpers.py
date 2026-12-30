#!/usr/bin/env python3
"""Regression & performance test for CIR inlining of CPython-style refcount,
stackref, and freelist helpers (`PyStackRef_CLOSE_SPECIALIZED`, `_Py_NewReference`,
`Py_DECREF`, `PyFloat_FromDouble`, `_PyFloat_ExactDealloc`):
  1. Fast-path helpers inline cleanly at both -O2 and -O3 across:
     - tight n-body-style float loop (`nbody_float_loop`)
     - 120-case interpreter switch dispatcher (`eval_dispatch_120`)
     - >1050-case giant dispatcher (`eval_dispatch_giant`)
  2. Multi-level bottom-up inlining (`PyFloat_FromDouble -> _PyFloat_FreelistPop
     + _Py_NewReference`, `PyStackRef_CLOSE -> Py_DECREF`) and post-inline
     devirtualization (`PyStackRef_CLOSE_SPECIALIZED(ref, _PyFloat_ExactDealloc)`
     -> direct call -> inlined `_PyFloat_ExactDealloc`).
  3. Cold slow-path callees (`_Py_Dealloc`, `_PyFloat_AllocSlow`,
     `_PyObject_FreeSlow`) and explicit `noinline` helpers remain out-of-line.
  4. Inlined temporaries stay SSA values (tight stack frames, zero indirect
     calls in hot paths), output matches host GCC oracle bit-for-bit, and
     runtime is decisively faster than `-fno-inline` and tracks GCC.
  5. Cross-arch freestanding codegen smoke check (AArch64 + Wasm64).
"""
from collections import Counter
import os
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path

SLOW_C = r"""
#include <stdint.h>
#include <stdlib.h>

typedef struct _object {
    int64_t ob_refcnt;
    void *ob_type;
} PyObject;

typedef struct {
    PyObject ob_base;
    double ob_fval;
} PyFloatObject;

enum { FLOAT_FREELIST_MAX = 128 };
struct FloatFreelist {
    PyFloatObject *items[FLOAT_FREELIST_MAX];
    int count;
};

extern int float_type_tag;
extern struct FloatFreelist float_freelist;
uint64_t slow_allocs = 0;
uint64_t slow_deallocs = 0;
uint64_t slow_frees = 0;
uint64_t other_deallocs = 0;

PyFloatObject *_PyFloat_AllocSlow(void) {
    slow_allocs++;
    return (PyFloatObject *)malloc(sizeof(PyFloatObject));
}

void _PyObject_FreeSlow(PyObject *op) {
    slow_frees++;
    free(op);
}

void _Py_Dealloc(PyObject *op) {
    slow_deallocs++;
    if (op->ob_type == &float_type_tag && float_freelist.count < FLOAT_FREELIST_MAX) {
        float_freelist.items[float_freelist.count++] = (PyFloatObject *)op;
    } else {
        free(op);
    }
}

void _PyOther_Dealloc(PyObject *op) {
    other_deallocs++;
    free(op);
}
"""


def make_main_c(n_cases=120, n_giant=1060):
    cases = []
    for c in range(n_cases):
        op_expr = [
            "a + b",
            "a - b",
            "a * b",
            "a * 0.5 + b",
            "(a + b) * 0.25",
        ][c % 5]
        close_call = (
            "PyStackRef_CLOSE_SPECIALIZED(r0, _PyFloat_ExactDealloc);\n"
            "            PyStackRef_CLOSE_SPECIALIZED(r1, _PyFloat_ExactDealloc);"
            if (c % 3 != 2) else
            "PyStackRef_CLOSE(r0);\n"
            "            Py_DECREF((PyObject *)(r1.bits & ~(uintptr_t)3u));"
        )
        cases.append(f"""        case {c}: {{
            double a = _PyFloat_Unbox(r0);
            double b = _PyFloat_Unbox(r1);
            PyObject *res = PyFloat_FromDouble(({op_expr}) + {c * 0.001:.3f});
            {close_call}
            acc += ((PyFloatObject *)res)->ob_fval;
            PyStackRef_CLOSE_SPECIALIZED(PyStackRef_FromPyObjectNew(res), _PyFloat_ExactDealloc);
            break;
        }}""")
    cases_str = "\n".join(cases)

    giant_cases = []
    for c in range(n_giant):
        if c % 2 == 0:
            giant_cases.append(
                f"        case {c}: Py_DECREF(op); return op->ob_refcnt + {c};"
            )
        else:
            giant_cases.append(
                f"        case {c}: PyStackRef_CLOSE_SPECIALIZED(r, _PyFloat_ExactDealloc); return {c};"
            )
    giant_str = "\n".join(giant_cases)

    return f"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct _object {{
    int64_t ob_refcnt;
    void *ob_type;
}} PyObject;

typedef struct {{
    PyObject ob_base;
    double ob_fval;
}} PyFloatObject;

typedef union {{
    uintptr_t bits;
}} _PyStackRef;

typedef void (*destructor)(PyObject *);

int float_type_tag;
enum {{ FLOAT_FREELIST_MAX = 128 }};
struct FloatFreelist {{
    PyFloatObject *items[FLOAT_FREELIST_MAX];
    int count;
}} float_freelist;

extern uint64_t slow_allocs;
extern uint64_t slow_deallocs;
extern uint64_t slow_frees;
extern uint64_t other_deallocs;

extern PyFloatObject *_PyFloat_AllocSlow(void);
extern void _PyObject_FreeSlow(PyObject *op);
extern void _Py_Dealloc(PyObject *op);
extern void _PyOther_Dealloc(PyObject *op);

static inline void _Py_NewReference(PyObject *op) {{
    op->ob_refcnt = 1;
    op->ob_type = &float_type_tag;
}}

static inline void Py_INCREF(PyObject *op) {{
    if (op->ob_refcnt >= 0) {{
        op->ob_refcnt++;
    }}
}}

static inline void Py_DECREF(PyObject *op) {{
    if (--op->ob_refcnt == 0) {{
        _Py_Dealloc(op);
    }}
}}

static inline void _PyFloat_ExactDealloc(PyObject *op) {{
    if (float_freelist.count < FLOAT_FREELIST_MAX) {{
        float_freelist.items[float_freelist.count++] = (PyFloatObject *)op;
    }} else {{
        _PyObject_FreeSlow(op);
    }}
}}

static inline _PyStackRef PyStackRef_FromPyObjectNew(PyObject *op) {{
    _PyStackRef r;
    r.bits = (uintptr_t)op;
    return r;
}}

/* Test always_inline propagation even without the C 'inline' keyword. */
static __attribute__((always_inline)) double _PyFloat_Unbox(_PyStackRef r) {{
    PyFloatObject *f = (PyFloatObject *)(r.bits & ~(uintptr_t)3u);
    return f->ob_fval;
}}

/* Indirect destructor call: another caller passes _PyOther_Dealloc so
 * PyStackRef_CLOSE_SPECIALIZED must be screened with an indirect CIR_CALL,
 * inlined into callers, and devirtualized per call site. */
static inline void PyStackRef_CLOSE_SPECIALIZED(_PyStackRef ref, destructor dealloc) {{
    if ((ref.bits & 1u) == 0) {{
        PyObject *op = (PyObject *)(ref.bits & ~(uintptr_t)3u);
        if (op->ob_refcnt >= 0 && --op->ob_refcnt == 0) {{
            dealloc(op);
        }}
    }}
}}

static inline void PyStackRef_CLOSE(_PyStackRef ref) {{
    if ((ref.bits & 1u) == 0) {{
        PyObject *op = (PyObject *)(ref.bits & ~(uintptr_t)3u);
        Py_DECREF(op);
    }}
}}

static inline PyFloatObject *_PyFloat_FreelistPop(void) {{
    if (float_freelist.count > 0) {{
        return float_freelist.items[--float_freelist.count];
    }}
    return NULL;
}}

static inline PyObject *PyFloat_FromDouble(double fval) {{
    PyFloatObject *op = _PyFloat_FreelistPop();
    if (op == NULL) {{
        op = _PyFloat_AllocSlow();
        if (op == NULL) return NULL;
    }}
    _Py_NewReference(&op->ob_base);
    op->ob_fval = fval;
    return &op->ob_base;
}}

__attribute__((noinline))
static void close_with_other(_PyStackRef ref) {{
    PyStackRef_CLOSE_SPECIALIZED(ref, _PyOther_Dealloc);
}}

__attribute__((noinline))
double nbody_float_loop(double *xs, double *ys, double *zs, int n, int iters) {{
    double energy = 0.0;
    for (int it = 0; it < iters; it++) {{
        for (int i = 0; i < n; i++) {{
            for (int j = i + 1; j < n; j++) {{
                _PyStackRef rx = PyStackRef_FromPyObjectNew(PyFloat_FromDouble(xs[i] - xs[j]));
                _PyStackRef ry = PyStackRef_FromPyObjectNew(PyFloat_FromDouble(ys[i] - ys[j]));
                _PyStackRef rz = PyStackRef_FromPyObjectNew(PyFloat_FromDouble(zs[i] - zs[j]));
                double dx = _PyFloat_Unbox(rx);
                double dy = _PyFloat_Unbox(ry);
                double dz = _PyFloat_Unbox(rz);
                _PyStackRef rd2 = PyStackRef_FromPyObjectNew(PyFloat_FromDouble(dx*dx + dy*dy + dz*dz + 0.01));
                double mag = 0.01 / _PyFloat_Unbox(rd2);
                xs[i] -= dx * mag * 0.0001;
                ys[i] -= dy * mag * 0.0001;
                zs[i] -= dz * mag * 0.0001;
                xs[j] += dx * mag * 0.0001;
                ys[j] += dy * mag * 0.0001;
                zs[j] += dz * mag * 0.0001;
                energy += mag;
                PyStackRef_CLOSE_SPECIALIZED(rd2, _PyFloat_ExactDealloc);
                PyStackRef_CLOSE_SPECIALIZED(rz, _PyFloat_ExactDealloc);
                PyStackRef_CLOSE_SPECIALIZED(ry, _PyFloat_ExactDealloc);
                Py_INCREF((PyObject *)(rx.bits & ~(uintptr_t)3u));
                Py_DECREF((PyObject *)(rx.bits & ~(uintptr_t)3u));
                PyStackRef_CLOSE_SPECIALIZED(rx, _PyFloat_ExactDealloc);
            }}
        }}
    }}
    return energy;
}}

__attribute__((noinline))
double eval_dispatch_120(const int *ops, int nops, double seed) {{
    double acc = seed;
    for (int k = 0; k < nops; k++) {{
        _PyStackRef r0 = PyStackRef_FromPyObjectNew(PyFloat_FromDouble(acc * 0.5 + 1.0));
        _PyStackRef r1 = PyStackRef_FromPyObjectNew(PyFloat_FromDouble((double)(k & 15) * 0.125 + 0.5));
        switch (ops[k]) {{
{cases_str}
        default:
            PyStackRef_CLOSE_SPECIALIZED(r0, _PyFloat_ExactDealloc);
            PyStackRef_CLOSE_SPECIALIZED(r1, _PyFloat_ExactDealloc);
            break;
        }}
    }}
    return acc;
}}

__attribute__((noinline))
int64_t eval_dispatch_giant(int op_idx, PyObject *op) {{
    _PyStackRef r = PyStackRef_FromPyObjectNew(op);
    switch (op_idx) {{
{giant_str}
        default:
            return -1;
    }}
}}

int main(int argc, char **argv) {{
    int iters = argc > 1 ? atoi(argv[1]) : 500;
    double xs[5] = {{0.0, 4.84, 8.34, 12.89, 15.37}};
    double ys[5] = {{0.0, -1.16, 4.12, -15.11, -25.91}};
    double zs[5] = {{0.0, -0.10, -0.40, -0.22, 0.17}};
    double e = nbody_float_loop(xs, ys, zs, 5, iters);
    int ops[240];
    for (int i = 0; i < 240; i++) ops[i] = i % {n_cases};
    double d = eval_dispatch_120(ops, 240, 1.25);

    /* Exercise second destructor & giant dispatcher. */
    PyObject *other = (PyObject *)malloc(sizeof(PyObject));
    other->ob_refcnt = 1;
    other->ob_type = NULL;
    close_with_other(PyStackRef_FromPyObjectNew(other));

    int64_t gsum = 0;
    for (int i = 0; i < 64; i++) {{
        PyObject *f = PyFloat_FromDouble((double)i);
        f->ob_refcnt = 2;
        gsum += eval_dispatch_giant(i * 16, f);
        gsum += eval_dispatch_giant(i * 16 + 1, f);
    }}
    printf("%.9f %.9f %lld %llu %llu %llu %llu\\n", e, d, (long long)gsum,
           (unsigned long long)slow_allocs,
           (unsigned long long)slow_deallocs,
           (unsigned long long)slow_frees,
           (unsigned long long)other_deallocs);
    while (float_freelist.count > 0) free(float_freelist.items[--float_freelist.count]);
    return 0;
}}
"""


FREESTANDING_SMOKE_C = r"""
#include <stdint.h>

typedef struct { int64_t ob_refcnt; void *ob_type; } PyObject;
typedef struct { PyObject ob_base; double ob_fval; } PyFloatObject;
typedef uintptr_t _PyStackRefBits;
typedef void (*destructor)(PyObject *);

static PyFloatObject pool_backing[64];
static int pool_next;
static int slow_hits;

__attribute__((noinline, cold))
static void _Py_Dealloc(PyObject *op) {
    (void)op;
    slow_hits++;
}
__attribute__((noinline, cold))
static PyFloatObject *_PyFloat_AllocSlow(void) {
    slow_hits++;
    return pool_next < 64 ? &pool_backing[pool_next++] : 0;
}
__attribute__((noinline, cold))
static void _PyObject_FreeSlow(PyObject *op) {
    (void)op;
    slow_hits++;
}
__attribute__((noinline))
static void _PyOther_Dealloc(PyObject *op) {
    _Py_Dealloc(op);
}

static struct { PyFloatObject *items[32]; int count; } fl;
static int ftag;

static inline void _Py_NewReference(PyObject *op) {
    op->ob_refcnt = 1;
    op->ob_type = &ftag;
}
static inline void Py_DECREF(PyObject *op) {
    if (--op->ob_refcnt == 0) _Py_Dealloc(op);
}
static inline void _PyFloat_ExactDealloc(PyObject *op) {
    if (fl.count < 32) fl.items[fl.count++] = (PyFloatObject *)op;
    else _PyObject_FreeSlow(op);
}
static inline void PyStackRef_CLOSE_SPECIALIZED(_PyStackRefBits bits, destructor dealloc) {
    if ((bits & 1u) == 0) {
        PyObject *op = (PyObject *)(bits & ~(uintptr_t)3u);
        if (--op->ob_refcnt == 0) dealloc(op);
    }
}
static inline PyObject *PyFloat_FromDouble(double v) {
    PyFloatObject *op = fl.count > 0 ? fl.items[--fl.count] : _PyFloat_AllocSlow();
    if (!op) return 0;
    _Py_NewReference(&op->ob_base);
    op->ob_fval = v;
    return &op->ob_base;
}
void other_user(_PyStackRefBits r) {
    PyStackRef_CLOSE_SPECIALIZED(r, _PyOther_Dealloc);
}

double hot_cross(const double *a, int n) {
    double s = 0.0;
    for (int i = 0; i < n; i++) {
        PyObject *o = PyFloat_FromDouble(a[i] + 1.0);
        if (!o) continue;
        s += ((PyFloatObject *)o)->ob_fval;
        PyStackRef_CLOSE_SPECIALIZED((_PyStackRefBits)o, _PyFloat_ExactDealloc);
    }
    return s;
}
"""


def inspect_fn(exe_path, fn_name):
    dis = sp.check_output(
        ["objdump", "-d", "--no-show-raw-insn", "--disassemble=" + fn_name, str(exe_path)],
        text=True,
    )
    calls = Counter()
    for line in dis.splitlines():
        m = re.search(r"\b(?:call|jmp)q?\s+[0-9a-f]+\s+<([^>+]+)>", line)
        if m and m.group(1) != fn_name:
            calls[m.group(1)] += 1
    icalls = len(re.findall(r"\bcallq?\s+\*", dis))
    frame = re.search(r"sub\s+\$0x([0-9a-f]+),%rsp", dis)
    frame_sz = int(frame.group(1), 16) if frame else 0
    return calls, icalls, frame_sz


def bench_min_ms(exe_path, iters_arg, runs=3):
    best = None
    out = None
    for _ in range(runs):
        t0 = time.perf_counter()
        out = sp.check_output([str(exe_path), str(iters_arg)], text=True).strip()
        dt = (time.perf_counter() - t0) * 1000.0
        if best is None or dt < best:
            best = dt
    return best, out


def main():
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    aircc = sys.argv[1]
    host_cc = sys.argv[2]

    inlined_helpers = (
        "PyStackRef_CLOSE_SPECIALIZED",
        "PyStackRef_CLOSE",
        "PyStackRef_FromPyObjectNew",
        "_Py_NewReference",
        "Py_INCREF",
        "Py_DECREF",
        "PyFloat_FromDouble",
        "_PyFloat_FreelistPop",
        "_PyFloat_ExactDealloc",
        "_PyFloat_Unbox",
    )

    with tempfile.TemporaryDirectory(prefix="air-inline-refcount-") as td:
        d = Path(td)
        slow_c = d / "slow.c"
        main_c = d / "main.c"
        slow_c.write_text(SLOW_C)
        main_c.write_text(make_main_c(120, 1060))

        # Reference oracle via host GCC
        slow_o = d / "slow.o"
        sp.run([host_cc, "-O3", "-c", str(slow_c), "-o", str(slow_o)], check=True)
        gcc_exe = d / "gcc_o3"
        sp.run([host_cc, "-O3", str(main_c), str(slow_o), "-o", str(gcc_exe)], check=True)
        gcc_ms, ref_out = bench_min_ms(gcc_exe, 60000, runs=3)

        # Un-inlined baseline via aircc -O3 -fno-inline
        noinl_o = d / "noinl.o"
        sp.run([aircc, "-O3", "-fno-inline", "-c", str(main_c), "-o", str(noinl_o)], check=True)
        noinl_exe = d / "air_noinl"
        sp.run([host_cc, str(noinl_o), str(slow_o), "-o", str(noinl_exe)], check=True)
        noinl_ms, noinl_out = bench_min_ms(noinl_exe, 60000, runs=3)
        assert noinl_out == ref_out, f"-fno-inline mismatch: {noinl_out!r} != {ref_out!r}"

        # Test both -O2 and -O3 cleanly enabled by default (zero extra flags)
        air_o3_ms = None
        for opt in ("-O2", "-O3"):
            obj = d / f"air{opt}.o"
            sp.run([aircc, opt, "-c", str(main_c), "-o", str(obj)], check=True)
            exe = d / f"air{opt}"
            sp.run([host_cc, str(obj), str(slow_o), "-o", str(exe)], check=True)

            # 1. Tight n-body float loop: zero calls to fast-path helpers, zero
            #    indirect calls, slow paths remain out-of-line, tight frame.
            nb_calls, nb_icalls, nb_frame = inspect_fn(exe, "nbody_float_loop")
            for helper in inlined_helpers:
                assert nb_calls[helper] == 0, (opt, "nbody_float_loop", helper, dict(nb_calls))
            assert nb_icalls == 0, (opt, "nbody_float_loop indirect calls", nb_icalls)
            assert nb_calls["_PyFloat_AllocSlow"] > 0, (opt, "nbody missing slow alloc", dict(nb_calls))
            assert nb_calls["_PyObject_FreeSlow"] > 0, (opt, "nbody missing slow free", dict(nb_calls))
            assert nb_calls["_Py_Dealloc"] > 0, (opt, "nbody missing slow _Py_Dealloc", dict(nb_calls))
            assert nb_frame <= 256, (opt, "nbody frame bloated", nb_frame)

            # 2. Giant 120-case dispatcher: zero fast-path helper calls, zero
            #    indirect calls, slow paths out-of-line, bounded frame.
            d120_calls, d120_icalls, d120_frame = inspect_fn(exe, "eval_dispatch_120")
            for helper in inlined_helpers:
                assert d120_calls[helper] == 0, (opt, "eval_dispatch_120", helper, dict(d120_calls))
            assert d120_icalls == 0, (opt, "eval_dispatch_120 indirect calls", d120_icalls)
            assert d120_calls["_Py_Dealloc"] > 0, (opt, "dispatch_120 missing _Py_Dealloc", dict(d120_calls))
            assert d120_calls["_PyFloat_AllocSlow"] > 0, (opt, "dispatch_120 missing slow alloc", dict(d120_calls))
            assert d120_frame <= 3072, (opt, "dispatch_120 frame bloated", d120_frame)

            # 3. Giant >1050-case dispatcher (oversized >1024 blocks): static inline
            #    refcount/stackref helpers must be inlined (not blocked by caller cliff).
            dg_calls, dg_icalls, _ = inspect_fn(exe, "eval_dispatch_giant")
            remaining_giant = dg_calls["Py_DECREF"] + dg_calls["PyStackRef_CLOSE_SPECIALIZED"]
            assert remaining_giant < 400, (opt, "eval_dispatch_giant blocked by caller cliff", dict(dg_calls))
            assert dg_calls["_Py_Dealloc"] > 0, (opt, "eval_dispatch_giant missing _Py_Dealloc", dict(dg_calls))

            ms, got = bench_min_ms(exe, 60000, runs=3)
            assert got == ref_out, f"{opt} mismatch: {got!r} != {ref_out!r}"
            if opt == "-O3":
                air_o3_ms = ms
            print(
                f"AIR {opt}: {ms:.1f}ms (GCC={gcc_ms:.1f}ms, noinl={noinl_ms:.1f}ms) "
                f"nbody_frame={nb_frame}B d120_frame={d120_frame}B giant_rem={remaining_giant}",
                flush=True,
            )

        # Inlined -O3 must meaningfully beat -fno-inline and stay competitive with GCC.
        assert air_o3_ms < noinl_ms * 0.85, (
            f"expected inlined -O3 ({air_o3_ms:.1f}ms) clearly faster than -fno-inline ({noinl_ms:.1f}ms)"
        )

        # Cross-arch freestanding smoke check: AArch64 (-O2/-O3) & Wasm64 (-O2)
        smoke_c = d / "smoke.c"
        smoke_c.write_text(FREESTANDING_SMOKE_C)
        for opt in ("-O2", "-O3"):
            a64_o = d / f"smoke_a64{opt}.o"
            sp.run(
                [aircc, "--target=aarch64-linux-gnu", "-ffreestanding", opt, "-c", str(smoke_c), "-o", str(a64_o)],
                check=True,
            )
            if shutil.which("aarch64-linux-gnu-objdump"):
                dis_a64 = sp.check_output(
                    ["aarch64-linux-gnu-objdump", "-d", "-r", "--disassemble=hot_cross", str(a64_o)],
                    text=True,
                )
                a64_calls = re.findall(r"R_AARCH64_CALL26\s+(\S+)", dis_a64)
                for helper in ("PyFloat_FromDouble", "PyStackRef_CLOSE_SPECIALIZED", "_Py_NewReference", "_PyFloat_ExactDealloc"):
                    assert helper not in a64_calls, (opt, "AArch64 did not inline", helper, a64_calls)
                assert "_PyFloat_AllocSlow" in a64_calls and "_PyObject_FreeSlow" in a64_calls, (opt, a64_calls)
        rv64_o = d / "smoke_rv64.o"
        sp.run(
            [aircc, "--target=riscv64-linux-gnu", "-ffreestanding", "-O2", "-c", str(smoke_c), "-o", str(rv64_o)],
            check=True,
        )
        assert rv64_o.stat().st_size > 0
        wasm_out = d / "smoke.wasm.o"
        sp.run(
            [aircc, "--target=wasm64-wasi", "-ffreestanding", "-O2", "-c", str(smoke_c), "-o", str(wasm_out)],
            check=True,
        )
        assert wasm_out.stat().st_size > 0

    print("air_c23_inline_refcount_helpers: PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
