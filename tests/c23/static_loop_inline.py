#!/usr/bin/env python3
"""Regression tests for single-caller static inlining + dead static DCE and
small loop-containing static inline / always_inline / local-global helpers:
  1. Single-caller static loop-bearing helpers with address-taken locals and
     mutual recursion (`_parse_object_unicode` / `_match_number_unicode` shapes)
     inline at their sole call site and their now-dead definitions are DCE'd.
  2. Self-recursive and address-taken static helpers remain intact (never
     falsely DCE'd or mis-inlined).
  3. Small loop-containing static inline helpers (`_PyFrame_Initialize` +
     `_PyFrame_PushUnchecked` shape) inline cleanly into normal callers and
     >1050-case giant dispatchers and are DCE'd.
  4. Non-internal same-TU loop helpers (`_PyFrame_ClearLocals` shape) inline
     into same-TU callers under default (non-PIC) builds while keeping the
     exported global symbol, and stay out-of-line under `-fPIC`.
  5. Loop-bearing `always_inline` callback helpers (`do_lookup` +
     `compare_unicode_unicode` shape) inline, devirtualize, inline the callback,
     and DCE both helpers.
  6. Composed CIR_AGG-returning helpers (`medium_from_stwodigits` shape) and
     medium 2-caller static inline allocators (`pymalloc_alloc` shape) inline
     cleanly and are DCE'd.
  7. Frame-coloring soundness with inlined loops and address-taken locals
     across sibling lexical scopes, verified bit-for-bit against host GCC.
  8. Cross-arch freestanding smoke check (AArch64 + Wasm64).
"""
import os
import platform
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path


def make_main_c(n_giant=1060):
    giant_cases = []
    for c in range(n_giant):
        if c % 256 == 0:
            giant_cases.append(
                f"        case {c}: {{ FakeFrame *nf = frame_push_unchecked(&ts, fn_ref, {c & 3}, cur); acc += nf->nlocals + (int64_t)(nf->localsplus[0].bits); break; }}"
            )
        else:
            giant_cases.append(
                f"        case {c}: acc += (int64_t)(x ^ {c}); break;"
            )
    giant_str = "\n".join(giant_cases)

    return f"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef union {{ uintptr_t bits; }} StackRef;

typedef struct {{
    int64_t ob_refcnt;
    int64_t val;
}} Obj;

typedef struct {{
    int nlocals;
    int framesize;
    const uint8_t *code;
}} FakeCode;

typedef struct {{
    Obj base;
    FakeCode *code;
    void *builtins;
    void *globals;
}} FakeFunc;

typedef struct FakeFrame {{
    struct FakeFrame *previous;
    StackRef f_funcobj;
    StackRef f_executable;
    void *f_builtins;
    void *f_globals;
    Obj *f_locals;
    StackRef *stackpointer;
    int nlocals;
    int owner;
    StackRef localsplus[16];
}} FakeFrame;

typedef struct {{
    FakeFrame *top;
    FakeFrame pool[32];
    int used;
}} ThreadState;

static uint64_t dealloc_count = 0;

__attribute__((noinline))
void slow_dealloc(Obj *o) {{
    dealloc_count += (uint64_t)(o->val & 0xff) + 1;
}}

/* ---- 1. Single-caller static with loops, &local, and mutual recursion ---- */
static int64_t scan_once(const char *s, int len, int idx, int *next_idx);

__attribute__((noinline))
static int64_t scan_ident(const char *s, int len, int idx, int *next_idx) {{
    int64_t h = 17;
    while (idx < len && s[idx] >= 'a' && s[idx] <= 'z') {{
        h = h * 31 + (int64_t)(unsigned char)s[idx];
        idx++;
    }}
    *next_idx = idx;
    return h;
}}

static int64_t parse_number_single(const char *s, int len, int idx, int *next_idx) {{
    int neg = 0;
    int64_t acc = 0;
    if (idx < len && s[idx] == '-') {{ neg = 1; idx++; }}
    while (idx < len && s[idx] >= '0' && s[idx] <= '9') {{
        acc = acc * 10 + (s[idx] - '0');
        idx++;
    }}
    if (idx < len && s[idx] == '.') {{
        idx++;
        while (idx < len && s[idx] >= '0' && s[idx] <= '9') {{
            acc = acc * 3 + (s[idx] - '0');
            idx++;
        }}
    }}
    *next_idx = idx;
    return neg ? -acc : acc;
}}

static int64_t parse_object_single(const char *s, int len, int idx, int *next_idx) {{
    int64_t total = 1;
    while (idx < len && s[idx] == ' ') idx++;
    if (idx < len && s[idx] != '}}') {{
        for (;;) {{
            int ni = idx;
            int64_t k = scan_ident(s, len, idx, &ni);
            idx = ni;
            while (idx < len && (s[idx] == ' ' || s[idx] == ':')) idx++;
            int64_t v = scan_once(s, len, idx, &ni);
            idx = ni;
            total = total * 131 + k + v;
            while (idx < len && s[idx] == ' ') idx++;
            if (idx < len && s[idx] == ',') {{ idx++; while (idx < len && s[idx] == ' ') idx++; continue; }}
            break;
        }}
    }}
    if (idx < len && s[idx] == '}}') idx++;
    *next_idx = idx;
    return total;
}}

__attribute__((noinline))
static int64_t scan_once(const char *s, int len, int idx, int *next_idx) {{
    while (idx < len && s[idx] == ' ') idx++;
    if (idx >= len) {{ *next_idx = idx; return 0; }}
    if (s[idx] == '{{') {{
        return parse_object_single(s, len, idx + 1, next_idx);
    }}
    if ((s[idx] >= '0' && s[idx] <= '9') || s[idx] == '-') {{
        return parse_number_single(s, len, idx, next_idx);
    }}
    return scan_ident(s, len, idx, next_idx);
}}

/* ---- 2. Self-recursive & address-taken static must NOT be DCE'd ---- */
static int64_t self_rec_sum(int n) {{
    if (n <= 0) return 0;
    return n + self_rec_sum(n - 1);
}}

static int64_t addr_taken_cb(int64_t x) {{
    return x * 7 + 3;
}}

typedef int64_t (*cb_fn)(int64_t);
static cb_fn cb_table[2] = {{ addr_taken_cb, addr_taken_cb }};

/* ---- 3. Small loop static inline (_PyFrame_Initialize + PushUnchecked) ---- */
static inline StackRef sref_from_ptr(void *p) {{
    StackRef r;
    r.bits = (uintptr_t)p;
    return r;
}}

static inline void *sref_borrow(StackRef r) {{
    return (void *)(r.bits & ~(uintptr_t)3u);
}}

static inline void frame_initialize(FakeFrame *frame, StackRef func, FakeCode *code,
                                    int null_from, FakeFrame *prev) {{
    frame->previous = prev;
    frame->f_funcobj = func;
    frame->f_executable = sref_from_ptr(code);
    FakeFunc *f = (FakeFunc *)sref_borrow(func);
    frame->f_builtins = f->builtins;
    frame->f_globals = f->globals;
    frame->f_locals = NULL;
    frame->nlocals = code->nlocals;
    frame->stackpointer = frame->localsplus + code->nlocals;
    frame->owner = 1;
    StackRef nil = {{ 0 }};
    for (int i = null_from; i < code->nlocals; i++) {{
        frame->localsplus[i] = nil;
    }}
}}

static inline FakeFrame *frame_push_unchecked(ThreadState *ts, StackRef func,
                                              int null_from, FakeFrame *prev) {{
    FakeFunc *f = (FakeFunc *)sref_borrow(func);
    FakeCode *code = f->code;
    FakeFrame *nf = &ts->pool[ts->used & 31];
    ts->used++;
    frame_initialize(nf, func, code, null_from, prev);
    return nf;
}}

__attribute__((noinline))
int64_t giant_dispatch(int op, int64_t x, StackRef fn_ref) {{
    ThreadState ts;
    ts.used = 0;
    FakeFrame root;
    memset(&root, 0, sizeof(root));
    FakeFrame *cur = &root;
    int64_t acc = x;
    switch (op) {{
{giant_str}
        default: acc ^= -1; break;
    }}
    return acc;
}}

/* ---- 4. Local global loop helper (_PyFrame_ClearLocals shape) ---- */
static inline void sref_xclose(StackRef r) {{
    if (r.bits && (r.bits & 1u) == 0) {{
        Obj *o = (Obj *)(r.bits & ~(uintptr_t)3u);
        if (--o->ob_refcnt == 0) slow_dealloc(o);
    }}
}}

void frame_clear_locals(FakeFrame *frame) {{
    StackRef *sp = frame->stackpointer;
    StackRef *locals = frame->localsplus;
    frame->stackpointer = locals;
    while (sp > locals) {{
        sp--;
        sref_xclose(*sp);
    }}
    if (frame->f_locals) {{
        Obj *o = frame->f_locals;
        frame->f_locals = NULL;
        if (--o->ob_refcnt == 0) slow_dealloc(o);
    }}
}}

__attribute__((noinline))
void frame_clear_except_code(FakeFrame *frame) {{
    frame_clear_locals(frame);
    sref_xclose(frame->f_funcobj);
}}

/* ---- 5. always_inline loop + indirect callback (do_lookup + compare) ---- */
typedef struct {{
    int64_t hash;
    int64_t key;
}} Entry;

typedef struct {{
    size_t mask;
    int8_t indices[64];
    Entry entries[32];
}} DictKeys;

static inline int get_dict_index(const DictKeys *dk, size_t i) {{
    return (int)dk->indices[i & dk->mask];
}}

static inline __attribute__((always_inline)) int64_t
do_lookup_shape(const DictKeys *dk, int64_t key, int64_t hash,
                int (*check_fn)(const DictKeys *, int, int64_t, int64_t)) {{
    size_t mask = dk->mask;
    size_t perturb = (size_t)hash;
    size_t i = (size_t)hash & mask;
    for (;;) {{
        int ix = get_dict_index(dk, i);
        if (ix >= 0) {{
            int cmp = check_fn(dk, ix, key, hash);
            if (cmp < 0) return cmp;
            if (cmp) return ix;
        }} else if (ix == -1) {{
            return -1;
        }}
        perturb >>= 5;
        i = mask & (i * 5 + perturb + 1);

        ix = get_dict_index(dk, i);
        if (ix >= 0) {{
            int cmp = check_fn(dk, ix, key, hash);
            if (cmp < 0) return cmp;
            if (cmp) return ix;
        }} else if (ix == -1) {{
            return -1;
        }}
        perturb >>= 5;
        i = mask & (i * 5 + perturb + 1);
    }}
}}

static inline int compare_key_exact(const DictKeys *dk, int ix, int64_t key, int64_t hash) {{
    const Entry *e = &dk->entries[ix];
    if (e->key == key) return 1;
    if (e->hash == hash && (e->key ^ key) == 0) return 1;
    return 0;
}}

__attribute__((noinline))
int64_t lookup_unicode_shape(const DictKeys *dk, int64_t key, int64_t hash) {{
    return do_lookup_shape(dk, key, hash, compare_key_exact);
}}

/* ---- 6a. Composed CIR_AGG helper (medium_from_stwodigits shape) ---- */
static Obj small_ints[16];
static Obj *int_fl[16];
static int int_fl_cnt = 0;

__attribute__((noinline))
static Obj *alloc_int_slow(void) {{
    return (Obj *)calloc(1, sizeof(Obj));
}}

static inline Obj *fl_pop_int(void) {{
    if (int_fl_cnt > 0) return int_fl[--int_fl_cnt];
    return NULL;
}}

static inline void init_int_obj(Obj *v, int64_t x) {{
    v->ob_refcnt = 1;
    v->val = x;
}}

static inline StackRef medium_from_i64(int64_t x) {{
    if (x >= -4 && x < 12) {{
        return sref_from_ptr(&small_ints[x + 4]);
    }}
    if (x < -1000000 || x > 1000000) {{
        StackRef nil = {{ 0 }};
        return nil;
    }}
    Obj *v = fl_pop_int();
    if (!v) {{
        v = alloc_int_slow();
        if (!v) {{
            StackRef nil = {{ 0 }};
            return nil;
        }}
    }}
    init_int_obj(v, x);
    return sref_from_ptr(v);
}}

__attribute__((noinline))
StackRef compact_add(int64_t a, int64_t b) {{ return medium_from_i64(a + b); }}
__attribute__((noinline))
StackRef compact_sub(int64_t a, int64_t b) {{ return medium_from_i64(a - b); }}
__attribute__((noinline))
StackRef compact_mul(int64_t a, int64_t b) {{ return medium_from_i64(a * b); }}

/* ---- 6b. Medium 2-caller static inline allocator (pymalloc_alloc shape) ---- */
typedef struct Pool {{
    struct Pool *nextpool;
    int count;
    uint8_t *freeblock;
    uint8_t buf[512];
}} Pool;

static Pool *usedpools[16];

__attribute__((noinline))
static void *alloc_new_pool_slow(size_t sz) {{
    return malloc(sz);
}}

static inline void *pymalloc_alloc_shape(size_t nbytes) {{
    if (nbytes == 0 || nbytes > 256) return NULL;
    unsigned sz = (unsigned)(nbytes - 1) >> 4;
    Pool *pool = usedpools[sz & 15];
    if (pool && pool != pool->nextpool) {{
        pool->count++;
        uint8_t *bp = pool->freeblock;
        if (bp) {{
            pool->freeblock = *(uint8_t **)bp;
            return bp;
        }}
    }}
    return alloc_new_pool_slow(nbytes);
}}

__attribute__((noinline))
void *obj_malloc_shape(size_t n) {{
    void *p = pymalloc_alloc_shape(n);
    return p ? p : malloc(n);
}}

__attribute__((noinline))
void *obj_calloc_shape(size_t n, size_t sz) {{
    size_t tot = n * sz;
    void *p = pymalloc_alloc_shape(tot);
    if (p) {{ memset(p, 0, tot); return p; }}
    return calloc(n, sz);
}}

/* ---- 7. Frame-coloring soundness with sibling scopes & inlined loops ---- */
__attribute__((noinline))
static void touch_buf(int *p, int n, int seed) {{
    for (int i = 0; i < n; i++) p[i] = seed + i * 3;
}}

static int loop_with_local_addr_a(int seed, int n) {{
    int tmp[8];
    touch_buf(tmp, 8, seed);
    int s = 0;
    for (int i = 0; i < n; i++) s += tmp[i & 7] * (i + 1);
    return s;
}}

static int loop_with_local_addr_b(int seed, int n) {{
    int tmp[8];
    touch_buf(tmp, 8, seed ^ 0x55);
    int s = 0;
    for (int i = 0; i < n; i++) s ^= tmp[i & 7] + i * 5;
    return s;
}}

__attribute__((noinline))
int sibling_scope_soundness(int x, int n) {{
    int res = 0;
    {{
        int buf_a[8];
        touch_buf(buf_a, 8, x);
        int a = loop_with_local_addr_a(x + 1, n);
        for (int i = 0; i < 8; i++) res += buf_a[i];
        res += a;
    }}
    {{
        int buf_b[8];
        touch_buf(buf_b, 8, x + 100);
        int b = loop_with_local_addr_b(x + 2, n);
        for (int i = 0; i < 8; i++) res += buf_b[i] * 2;
        res ^= b;
    }}
    return res;
}}

int main(void) {{
    for (int i = 0; i < 16; i++) {{ small_ints[i].ob_refcnt = 9999; small_ints[i].val = i - 4; }}

    const char *doc = "{{aa:123, bb:{{cc:-45.6, dd:789}}, ee:42}}";
    int next_i = 0;
    int64_t jv = scan_once(doc, (int)strlen(doc), 0, &next_i);

    int64_t rsum = self_rec_sum(12) + cb_table[1](19);

    FakeCode code = {{ .nlocals = 6, .framesize = 16, .code = NULL }};
    FakeFunc fn = {{ .base = {{ 10, 77 }}, .code = &code, .builtins = &code, .globals = &fn }};
    StackRef fn_ref = sref_from_ptr(&fn);
    int64_t g0 = giant_dispatch(0, 11, fn_ref) + giant_dispatch(256, 22, fn_ref) + giant_dispatch(513, 33, fn_ref);

    FakeFrame fr;
    memset(&fr, 0, sizeof(fr));
    Obj objs[4];
    for (int i = 0; i < 4; i++) {{ objs[i].ob_refcnt = 1; objs[i].val = 10 + i; fr.localsplus[i] = sref_from_ptr(&objs[i]); }}
    fr.stackpointer = fr.localsplus + 4;
    Obj loc_obj = {{ 1, 99 }};
    fr.f_locals = &loc_obj;
    fr.f_funcobj = fn_ref;
    frame_clear_except_code(&fr);

    DictKeys dk;
    dk.mask = 63;
    memset(dk.indices, -1, sizeof(dk.indices));
    for (int k = 0; k < 8; k++) {{
        int64_t h = (int64_t)(k * 13 + 5);
        dk.entries[k].hash = h;
        dk.entries[k].key = 1000 + k;
        dk.indices[h & 63] = (int8_t)k;
    }}
    int64_t dsum = 0;
    for (int k = 0; k < 8; k++) dsum += lookup_unicode_shape(&dk, 1000 + k, (int64_t)(k * 13 + 5)) * (k + 1);
    dsum += lookup_unicode_shape(&dk, 9999, 17);

    StackRef s1 = compact_add(100, 200);
    StackRef s2 = compact_sub(50, 48);
    StackRef s3 = compact_mul(17, 19);
    int64_t msum = ((Obj *)sref_borrow(s1))->val + ((Obj *)sref_borrow(s2))->val + ((Obj *)sref_borrow(s3))->val;
    free(sref_borrow(s1));
    free(sref_borrow(s3));

    Pool p0;
    p0.nextpool = NULL;
    p0.count = 0;
    p0.freeblock = NULL;
    usedpools[1] = &p0;
    void *m1 = obj_malloc_shape(24);
    void *m2 = obj_calloc_shape(2, 12);
    int m_ok = (m1 != NULL) + (m2 != NULL) + (((uint8_t *)m2)[0] == 0);
    free(m1);
    free(m2);

    int sc = sibling_scope_soundness(7, 12);

    printf("%lld %d %lld %lld %llu %lld %lld %d %d\\n",
           (long long)jv, next_i, (long long)rsum, (long long)g0,
           (unsigned long long)dealloc_count, (long long)dsum,
           (long long)msum, m_ok, sc);
    return 0;
}}
"""


FREESTANDING_SMOKE_C = r"""
#include <stdint.h>

static int single_loop_helper(const int *a, int n) {
    int s = 0;
    for (int i = 0; i < n; i++) s += a[i] * (i + 1);
    return s;
}

static inline int small_inline_loop(int *dst, int n, int v) {
    for (int i = 0; i < n; i++) dst[i] = v + i;
    return n;
}

int driver(int *buf, const int *src, int n) {
    int w = small_inline_loop(buf, n, 3);
    return w + single_loop_helper(src, n);
}
"""


def parse_nm_syms(obj_path):
    out = sp.check_output(["nm", str(obj_path)], text=True)
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            syms[parts[2]] = parts[1]
        elif len(parts) == 2:
            syms[parts[1]] = parts[0]
    return syms


def count_text_relocs(obj_path, sym_name):
    out = sp.check_output(["objdump", "-r", str(obj_path)], text=True)
    in_text = False
    cnt = 0
    pat = re.compile(r"\s" + re.escape(sym_name) + r"(?:[+-]|$)")
    for line in out.splitlines():
        if line.startswith("RELOCATION RECORDS FOR ["):
            in_text = ".text" in line
            continue
        if in_text and pat.search(line):
            cnt += 1
    return cnt


def fn_disasm(obj_path, fn_name):
    return sp.check_output(
        ["objdump", "-dr", "--no-show-raw-insn", f"--disassemble={fn_name}", str(obj_path)],
        text=True,
    )


def main():
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    aircc = sys.argv[1]
    host_cc = sys.argv[2]

    env = os.environ.copy()
    env["AIR_ALLOC_VERIFY"] = "1"

    with tempfile.TemporaryDirectory(prefix="air-static-loop-inline-") as td:
        d = Path(td)
        src = d / "main.c"
        src.write_text(make_main_c(1060))

        # GCC reference oracle
        gcc_exe = d / "gcc_o3"
        sp.run([host_cc, "-O3", str(src), "-o", str(gcc_exe)], check=True)
        ref_out = sp.check_output([str(gcc_exe)], text=True).strip()

        for opt in ("-O2", "-O3"):
            obj = d / f"air{opt}.o"
            sp.run([aircc, opt, "-c", str(src), "-o", str(obj)], check=True, env=env)
            exe = d / f"air{opt}"
            sp.run([host_cc, str(obj), "-o", str(exe)], check=True)
            got_out = sp.check_output([str(exe)], text=True).strip()
            assert got_out == ref_out, f"{opt} mismatch: {got_out!r} != {ref_out!r}"

            syms = parse_nm_syms(obj)

            # 1. Single-caller static loop helpers must be INLINED + DCE'd
            for h in (
                "parse_number_single",
                "parse_object_single",
                "loop_with_local_addr_a",
                "loop_with_local_addr_b",
            ):
                assert h not in syms, (opt, "not DCE'd", h, syms.get(h))
                assert count_text_relocs(obj, h) == 0, (opt, "still called", h)

            # 2. Self-recursive & address-taken static must remain present
            assert syms.get("self_rec_sum") == "t", (opt, "self_rec_sum missing", syms.get("self_rec_sum"))
            assert syms.get("addr_taken_cb") == "t", (opt, "addr_taken_cb missing", syms.get("addr_taken_cb"))

            # 3. Small loop static inline helpers in giant dispatcher -> INLINED + DCE'd
            for h in ("frame_initialize", "frame_push_unchecked"):
                assert h not in syms, (opt, "not DCE'd", h)
                assert count_text_relocs(obj, h) == 0, (opt, "still called", h)

            # 4. Non-internal global loop helper inlined into same-TU caller, symbol preserved
            assert syms.get("frame_clear_locals") == "T", (opt, "exported global dropped")
            dis_clear = fn_disasm(obj, "frame_clear_except_code")
            assert "frame_clear_locals" not in dis_clear, (opt, "frame_clear_locals not inlined")

            # 5. always_inline loop + indirect callback devirtualized & both DCE'd
            for h in ("do_lookup_shape", "compare_key_exact"):
                assert h not in syms, (opt, "not DCE'd", h)
                assert count_text_relocs(obj, h) == 0, (opt, "still called", h)
            dis_lookup = fn_disasm(obj, "lookup_unicode_shape")
            assert not re.search(r"\bcallq?\s+\*", dis_lookup), (opt, "indirect call remained in lookup")

            # 6. Composed CIR_AGG & 2-caller allocator helpers -> INLINED + DCE'd
            for h in ("medium_from_i64", "pymalloc_alloc_shape"):
                assert h not in syms, (opt, "not DCE'd", h)
                assert count_text_relocs(obj, h) == 0, (opt, "still called", h)

            print(f"AIR {opt}: PASS (oracle={got_out})", flush=True)

        # Verify -fPIC respects ELF interposition for non-internal global functions
        pic_obj = d / "air_pic.o"
        sp.run([aircc, "-O3", "-fPIC", "-c", str(src), "-o", str(pic_obj)], check=True, env=env)
        dis_pic_clear = fn_disasm(pic_obj, "frame_clear_except_code")
        assert "frame_clear_locals" in dis_pic_clear, "-fPIC must not inline interposable global"
        pic_exe = d / "air_pic"
        sp.run([host_cc, str(pic_obj), "-o", str(pic_exe)], check=True)
        assert sp.check_output([str(pic_exe)], text=True).strip() == ref_out

        # Cross-arch freestanding smoke check
        smoke = d / "smoke.c"
        smoke.write_text(FREESTANDING_SMOKE_C)
        for target, ext in (("aarch64-linux-gnu", "a64.o"), ("wasm64-wasi", "wasm.o")):
            out = d / f"smoke_{ext}"
            sp.run(
                [aircc, f"--target={target}", "-ffreestanding", "-O2", "-c", str(smoke), "-o", str(out)],
                check=True,
                env=env,
            )
            assert out.stat().st_size > 0

    print("air_c23_static_loop_inline: PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
