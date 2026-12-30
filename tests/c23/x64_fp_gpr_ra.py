"""Verify cross-call scalar FP-in-GPR preservation, callee-saved group-opening,
zero-dummy-frame under -fno-omit-frame-pointer, and indirect sibling tail calls."""
import os, pathlib, re, subprocess as sp, sys, tempfile

cc, host = map(os.path.abspath, sys.argv[1:3])

unit = r'''
#include <stddef.h>
#include <stdint.h>

typedef struct Obj { long ref; void *tp; double val; } Obj;
typedef struct Flt32 { long ref; float val; } Flt32;
typedef struct FreeList { void *head; long count; } FreeList;

extern void init_ref(Obj *p);
extern Obj *alloc_obj(size_t n);
extern Obj *oom_err(void);
extern void clobber_all_xmm(long tag);
extern void (*free_fn)(void *);

__attribute__((noinline))
Obj *from_double(FreeList *fl, double fval) {
    Obj *op = (Obj *)fl->head;
    if (op != NULL) {
        fl->head = *(void **)op;
        fl->count--;
        init_ref(op);
    } else {
        op = alloc_obj(sizeof(Obj));
        if (!op) return oom_err();
        op->tp = (void *)0x1234;
        init_ref(op);
    }
    op->val = fval;
    return op;
}

__attribute__((noinline))
double f64_alu_across(int flag, double a, double b) {
    if (flag) {
        clobber_all_xmm(1);
        return a * 2.5 + b;
    } else {
        clobber_all_xmm(2);
        return a - b * 0.5;
    }
}

__attribute__((noinline))
float f32_across(int flag, float a, float b) {
    if (flag) {
        clobber_all_xmm(3);
        return a * 3.0f - b;
    } else {
        clobber_all_xmm(4);
        return b * 2.0f + a;
    }
}

__attribute__((noinline))
void indirect_tail_free(void *p, int flag) {
    if (flag) {
        free_fn(p);
        return;
    }
    clobber_all_xmm(5);
}
'''

driver = r'''
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct Obj { long ref; void *tp; double val; } Obj;
typedef struct FreeList { void *head; long count; } FreeList;

extern Obj *from_double(FreeList *fl, double fval);
extern double f64_alu_across(int flag, double a, double b);
extern float f32_across(int flag, float a, float b);
extern void indirect_tail_free(void *p, int flag);

static Obj pool[8];
static int pool_idx = 0;
static void *freed_ptr = NULL;

void clobber_all_xmm(long tag) {
    (void)tag;
    __asm__ volatile (
        "pxor %%xmm0, %%xmm0; pxor %%xmm1, %%xmm1; pxor %%xmm2, %%xmm2; pxor %%xmm3, %%xmm3;"
        "pxor %%xmm4, %%xmm4; pxor %%xmm5, %%xmm5; pxor %%xmm6, %%xmm6; pxor %%xmm7, %%xmm7;"
        "pxor %%xmm8, %%xmm8; pxor %%xmm9, %%xmm9; pxor %%xmm10, %%xmm10; pxor %%xmm11, %%xmm11;"
        "pxor %%xmm12, %%xmm12; pxor %%xmm13, %%xmm13; pxor %%xmm14, %%xmm14; pxor %%xmm15, %%xmm15;"
        : : : "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7",
              "xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15"
    );
}
void init_ref(Obj *p) { clobber_all_xmm(0); p->ref = 1; }
Obj *alloc_obj(size_t n) { (void)n; clobber_all_xmm(9); return &pool[pool_idx++ & 7]; }
Obj *oom_err(void) { return NULL; }
static void record_free(void *p) { freed_ptr = p; }
void (*free_fn)(void *) = record_free;

static uint64_t f64_bits(double x) { uint64_t u; memcpy(&u, &x, 8); return u; }
static uint32_t f32_bits(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }

int main(void) {
    FreeList fl = { NULL, 0 };
    /* Slow path with -0.0 (must preserve sign bit!). */
    double neg0 = -0.0;
    Obj *o1 = from_double(&fl, neg0);
    if (!o1 || o1->ref != 1 || f64_bits(o1->val) != f64_bits(neg0)) return 1;
    /* Fast path (freelist hit) with NaN payload. */
    uint64_t nan_bits = 0x7ff8000012345678ULL;
    double nan_val;
    memcpy(&nan_val, &nan_bits, 8);
    *(void **)&pool[6] = NULL;
    fl.head = &pool[6];
    fl.count = 1;
    Obj *o2 = from_double(&fl, nan_val);
    if (o2 != &pool[6] || o2->ref != 1 || fl.count != 0 || f64_bits(o2->val) != nan_bits) return 2;
    /* Cross-call scalar f64/f32 arithmetic under full XMM clobber. */
    if (f64_alu_across(1, 3.0, 1.5) != 9.0) return 3;
    if (f64_alu_across(0, 3.0, 1.5) != 2.25) return 4;
    if (f32_bits(f32_across(1, 2.5f, 1.25f)) != f32_bits(6.25f)) return 5;
    if (f32_bits(f32_across(0, 2.5f, 1.25f)) != f32_bits(5.0f)) return 6;
    /* Indirect sibling tail call. */
    indirect_tail_free((void *)0xdeadbeefULL, 1);
    if (freed_ptr != (void *)0xdeadbeefULL) return 7;
    printf("ok\n");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    (d / 'unit.c').write_text(unit)
    (d / 'driver.c').write_text(driver)
    env = dict(os.environ, AIR_ALLOC_VERIFY='1')
    for extra in ((), ('-march=native',)):
        sp.run([cc, '-O3', '-fno-omit-frame-pointer', *extra, '-c', 'unit.c', '-o', 'unit.o'],
               cwd=d, env=env, check=True)
        dis = sp.check_output(['objdump', '-d', '--disassemble=from_double', 'unit.o'],
                              cwd=d, text=True)
        # Cross-call fval must live in a callee-saved GPR via movq/vmovq, with zero (%rbp) spills
        # and zero dummy sub $..., %rsp stack frame!
        assert re.search(r'v?movq\s+%xmm0,%r(?:bx|1[2-5])', dis), dis
        assert '(%rbp)' not in dis, f'unexpected spill/frame ref in from_double:\n{dis}'
        assert not re.search(r'\bsub\s+\$0x[0-9a-f]+,%rsp', dis), f'unexpected dummy stack sub:\n{dis}'
        assert re.search(r'push\s+%rbp', dis) and re.search(r'mov\s+%rsp,%rbp', dis), dis

        tdis = sp.check_output(['objdump', '-d', '--disassemble=indirect_tail_free', 'unit.o'],
                               cwd=d, text=True)
        assert re.search(r'\bjmp\s+\*%r', tdis), f'expected indirect sibling tail jump:\n{tdis}'

        sp.run([host, '-O2', 'driver.c', 'unit.o', '-o', 'app'], cwd=d, check=True)
        out = sp.check_output(['./app'], cwd=d, text=True)
        assert out.strip() == 'ok', out
print('x64_fp_gpr_ra: ok')
