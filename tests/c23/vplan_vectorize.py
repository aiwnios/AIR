#!/usr/bin/env python3
"""End-to-end C23 differential tests for the VPlan-lite counted-loop vectorizer.

Compiles mixed-width widening/narrowing maps, multi-statement/multi-store
bodies, 1- and 2-sided conditional stores via if-conversion (including the
LZ4_renormDictT unsigned pattern), multi-loop code-size budgets, and
constant-trip-count cost-model decisions with GCC, AIRcc --no-air-loop-vectorize,
and AIRcc -O2 (default). Every arm must produce GCC's exact output, and the
vectorized arm must emit vectorized code for the expected loops.
"""
import os
import pathlib
import shutil
import subprocess as sp
import sys
import tempfile

SRC = r"""
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint32_t hashTable[256]; uint32_t extra; } Dict;

__attribute__((noinline))
static void renorm_u32(Dict *d, uint32_t delta) {
  for (int i = 0; i < (1 << (10 - 2)); i++) {
    if (d->hashTable[i] < delta) d->hashTable[i] = 0;
    else d->hashTable[i] -= delta;
  }
}

__attribute__((noinline))
static void cond_store_1side_u16(uint16_t *a, const uint16_t *b, uint16_t k, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (b[i] > k) a[i] = b[i];
  }
}

__attribute__((noinline))
static void widen_u8_u32(uint32_t *dst, const uint8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (uint32_t)src[i] + 7u;
}

__attribute__((noinline))
static void widen_s8_s32(int32_t *dst, const int8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (int32_t)src[i] - 3;
}

__attribute__((noinline))
static void narrow_u32_u8(uint8_t *dst, const uint32_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (uint8_t)((src[i] >> 4) + 1u);
}

__attribute__((noinline))
static void cond_rmw_u8(uint8_t *a, const uint8_t *c, size_t n) {
  /* Truthiness condition plus an in-place update: the arm load from a[i] is
   * only safe because the blend materializes and NULL-checks the same base. */
  for (size_t i = 0; i < n; i++) if (c[i]) a[i] += 7;
}

__attribute__((noinline))
static void cond_fill_u8(uint8_t *a, const uint8_t *c, size_t n) {
  for (size_t i = 0; i < n; i++) if (c[i] > 3) a[i] = 7;
}

__attribute__((noinline))
static void byte_mul_u8(uint8_t *dst, const uint8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (uint8_t)(src[i] * 5u + 1u);
}

__attribute__((noinline))
static void byte_shr_u8(uint8_t *dst, const uint8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (uint8_t)(src[i] >> 3);
}

__attribute__((noinline))
static void byte_sar_i8(int8_t *dst, const int8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = (int8_t)(src[i] >> 2);
}

__attribute__((noinline))
static void multi_stmt(uint32_t *a, uint32_t *b, const uint32_t *x, const uint32_t *y, size_t n) {
  for (size_t i = 0; i < n; i++) {
    uint32_t t = x[i] + y[i];
    a[i] = t ^ 0x55aa55aau;
    b[i] = x[i] - y[i];
  }
}

__attribute__((noinline))
static void chacha_add16(uint32_t *out, const uint32_t *x, const uint32_t *in) {
  for (int i = 0; i < 16; i++) out[i] = x[i] + in[i];
}

__attribute__((noinline))
static void two_fills_inclusive(uint16_t *a, uint16_t *b) {
  for (int i = 0; i <= 15; i++) a[i] = 0;
  for (int i = 0; i <= 31; i++) b[i] = 0x1234;
}

__attribute__((noinline))
static float fp32_synth4(const float *vz, const float *vy, float w0, float w1) {
  float a[4], b[4];
  for (int j = 0; j < 4; j++) {
    b[j] = vz[j] * w1 + vy[j] * w0;
    a[j] = vz[j] * w0 - vy[j] * w1;
  }
  for (int j = 0; j < 4; j++) {
    b[j] += vz[j] * w0 + vy[j] * w1;
    a[j] += vy[j] * w1 - vz[j] * w0;
  }
  return a[0] + a[1] + a[2] + a[3] + b[0] + b[1] + b[2] + b[3];
}

__attribute__((noinline))
static void fp64_map(double *dst, const double *a, const double *b, double k, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = a[i] * k - b[i];
}

__attribute__((noinline))
static void fp32_rgba_vert(float *dst, const float *src, float coeff, int w) {
  for (int x = 0; x < w; x++) {
    int idx = x * 4;
    dst[idx + 0] += src[idx + 0] * coeff;
    dst[idx + 1] += src[idx + 1] * coeff;
    dst[idx + 2] += src[idx + 2] * coeff;
    dst[idx + 3] += src[idx + 3] * coeff;
  }
}

__attribute__((noinline))
static void fp32_rgba_horiz(float *out, const float *dec, const float *coeffs,
                            int in_idx, int cg, int n0, int max_n) {
  for (int k = n0; k <= max_n; k++) {
    int out_idx = k * 4;
    float c = coeffs[cg + k - n0];
    out[out_idx + 0] += dec[in_idx + 0] * c;
    out[out_idx + 1] += dec[in_idx + 1] * c;
    out[out_idx + 2] += dec[in_idx + 2] * c;
    out[out_idx + 3] += dec[in_idx + 3] * c;
  }
}

__attribute__((noinline))
static void slide_hash_u16(uint16_t *arr, unsigned n, unsigned wsize) {
  uint16_t *p = &arr[n];
  unsigned m;
  do {
    m = *--p;
    *p = (uint16_t)(m >= wsize ? m - wsize : 0);
  } while (--n);
}

__attribute__((noinline))
static void nonconst_inclusive_f32(float *a, float scale, int lo, int hi) {
  for (int i = 0; i <= hi - lo; i++) a[i] *= scale;
}

__attribute__((noinline))
static int large_cfg_fn(uint32_t *dst, const uint32_t *src, size_t n, int sel) {
  int acc = 0;
  /* > 64 basic blocks to exercise the arbitrary-nb CFG path. */
  if (sel & 1) acc += 1; else acc += 2;
  if (sel & 2) acc += 3; else acc += 4;
  if (sel & 4) acc += 5; else acc += 6;
  if (sel & 8) acc += 7; else acc += 8;
  if (sel & 16) acc += 9; else acc += 10;
  if (sel & 32) acc += 11; else acc += 12;
  if (sel & 64) acc += 13; else acc += 14;
  if (sel & 128) acc += 15; else acc += 16;
  if (sel & 256) acc += 17; else acc += 18;
  if (sel & 512) acc += 19; else acc += 20;
  if (sel & 1024) acc += 21; else acc += 22;
  if (sel & 2048) acc += 23; else acc += 24;
  if (sel & 4096) acc += 25; else acc += 26;
  if (sel & 8192) acc += 27; else acc += 28;
  if (sel & 16384) acc += 29; else acc += 30;
  if (sel & 32768) acc += 31; else acc += 32;
  if (sel & 65536) acc += 33; else acc += 34;
  if (sel & 131072) acc += 35; else acc += 36;
  if (sel & 262144) acc += 37; else acc += 38;
  if (sel & 524288) acc += 39; else acc += 40;
  if (sel & 1048576) acc += 41; else acc += 42;
  if (sel & 2097152) acc += 43; else acc += 44;
  for (size_t i = 0; i < n; i++) dst[i] = src[i] + 13u;
  return acc;
}

static uint64_t hash_bytes(const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ULL;
  return h;
}

int main(void) {
  uint64_t out = 0;
  Dict d;
  for (int i = 0; i < 256; i++) d.hashTable[i] = (uint32_t)(i * 17u + (i & 1 ? 0x80000000u : 0u));
  renorm_u32(&d, 2000u);
  out ^= hash_bytes(d.hashTable, sizeof d.hashTable);

  uint16_t a16[73], b16[73];
  for (size_t i = 0; i < 73; i++) { a16[i] = (uint16_t)(i * 3u); b16[i] = (uint16_t)(i * 1111u); }
  cond_store_1side_u16(a16, b16, 20000u, 73);
  out ^= hash_bytes(a16, sizeof a16);
  /* Overlap fallback check */
  cond_store_1side_u16(b16 + 1, b16, 15000u, 70);
  out ^= hash_bytes(b16, sizeof b16);

  uint8_t s8[73], d8[73];
  int8_t ss8[73];
  uint32_t d32[73], x32[73], y32[73], a32[73], b32[73];
  int32_t sd32[73];
  for (size_t i = 0; i < 73; i++) {
    s8[i] = (uint8_t)(i * 7u + 13u);
    ss8[i] = (int8_t)((int)i * 5 - 120);
    x32[i] = (uint32_t)(i * 2654435761u);
    y32[i] = (uint32_t)(i * 1013904223u + 17u);
  }
  widen_u8_u32(d32, s8, 73);
  widen_s8_s32(sd32, ss8, 73);
  narrow_u32_u8(d8, x32, 73);
  {
    uint8_t bsrc[73], bdst[73];
    int8_t ssrc[73], sdst[73];
    for (size_t i = 0; i < 73; i++) { bsrc[i] = (uint8_t)(i * 29u + 7u); ssrc[i] = (int8_t)((int)i * 5 - 120); }
    byte_mul_u8(bdst, bsrc, 73);
    out ^= hash_bytes(bdst, sizeof bdst);
    byte_shr_u8(bdst, bsrc, 73);
    out ^= hash_bytes(bdst, sizeof bdst);
    byte_sar_i8(sdst, ssrc, 73);
    out ^= hash_bytes(sdst, sizeof sdst);
  }
  multi_stmt(a32, b32, x32, y32, 73);
  out ^= hash_bytes(d32, sizeof d32);
  out ^= hash_bytes(sd32, sizeof sd32);
  out ^= hash_bytes(d8, sizeof d8);
  out ^= hash_bytes(a32, sizeof a32);
  out ^= hash_bytes(b32, sizeof b32);
  /* Multi-store write-write overlap fallback check */
  multi_stmt(a32, a32 + 1, x32, y32, 70);
  out ^= hash_bytes(a32, sizeof a32);

  uint32_t c16[16];
  chacha_add16(c16, x32, y32);
  out ^= hash_bytes(c16, sizeof c16);

  {
    uint8_t c8a[73], c8b[73];
    for (size_t i = 0; i < 73; i++) { c8a[i] = (uint8_t)(i * 37u); c8b[i] = (uint8_t)(i * 11u + 5u); }
    cond_rmw_u8(c8a, c8b, 73);
    out ^= hash_bytes(c8a, sizeof c8a);
    cond_fill_u8(c8a, c8b, 73);
    out ^= hash_bytes(c8a, sizeof c8a);
  }

  uint16_t f1[16], f2[32];
  memset(f1, 0xff, sizeof f1);
  memset(f2, 0xff, sizeof f2);
  two_fills_inclusive(f1, f2);
  out ^= hash_bytes(f1, sizeof f1);
  out ^= hash_bytes(f2, sizeof f2);

  /* FP32 4-lane synth, FP64 map, RGBA vertical & horizontal, inclusive bound */
  float vz[4] = {1.25f, -2.5f, 3.75f, -0.5f};
  float vy[4] = {0.5f, 4.0f, -1.25f, 2.25f};
  float sr = fp32_synth4(vz, vy, 1.5f, -0.75f);
  out ^= hash_bytes(&sr, sizeof sr);

  double da[37], db[37], dd[37];
  for (size_t i = 0; i < 37; i++) { da[i] = (double)(int)i * 0.25 - 3.0; db[i] = (double)(int)i * 0.5; }
  fp64_map(dd, da, db, 1.5, 37);
  out ^= hash_bytes(dd, sizeof dd);

  float rv_dst[4 * 25], rv_src[4 * 25];
  for (int i = 0; i < 4 * 25; i++) { rv_dst[i] = (float)(i % 7) * 0.25f; rv_src[i] = (float)(i % 11) * 0.5f; }
  fp32_rgba_vert(rv_dst, rv_src, 0.75f, 25);
  out ^= hash_bytes(rv_dst, sizeof rv_dst);
  /* Overlap fallback check for strided-4 */
  fp32_rgba_vert(rv_src + 4, rv_src, 0.5f, 20);
  out ^= hash_bytes(rv_src, sizeof rv_src);

  float rh_out[4 * 20], rh_dec[4 * 8], rh_coeff[16];
  for (int i = 0; i < 4 * 20; i++) rh_out[i] = (float)(i % 5) * 0.25f;
  for (int i = 0; i < 4 * 8; i++) rh_dec[i] = (float)(i % 9) * 0.5f;
  for (int i = 0; i < 16; i++) rh_coeff[i] = (float)(i + 1) * 0.125f;
  fp32_rgba_horiz(rh_out, rh_dec, rh_coeff, 8, 2, 3, 14);
  fp32_rgba_horiz(rh_out, rh_dec, rh_coeff, 4, 0, 5, 5);   /* 1-iter */
  fp32_rgba_horiz(rh_out, rh_dec, rh_coeff, 4, 0, 8, 4);   /* empty */
  out ^= hash_bytes(rh_out, sizeof rh_out);

  /* Countdown backward pointer saturating sub: sizes + >65535 wsize clamp */
  const unsigned ns[] = {1, 7, 8, 9, 15, 16, 17, 33, 64, 65};
  const unsigned ws[] = {0, 1000, 32768, 65535, 70000};
  for (size_t ni = 0; ni < sizeof(ns)/sizeof(ns[0]); ni++) {
    for (size_t wi = 0; wi < sizeof(ws)/sizeof(ws[0]); wi++) {
      uint16_t hbuf[80];
      for (unsigned k = 0; k < ns[ni]; k++) hbuf[k] = (uint16_t)(k * 1021u + 7u);
      slide_hash_u16(hbuf, ns[ni], ws[wi]);
      out ^= hash_bytes(hbuf, ns[ni] * sizeof(uint16_t));
    }
  }

  float inc_a[33];
  for (int i = 0; i < 33; i++) inc_a[i] = (float)(i + 1) * 0.5f;
  nonconst_inclusive_f32(inc_a, 2.0f, 5, 37);
  out ^= hash_bytes(inc_a, sizeof inc_a);

  uint32_t lg_dst[41];
  int lg_r = large_cfg_fn(lg_dst, x32, 41, 0x55555);
  out ^= (uint64_t)(unsigned)lg_r ^ hash_bytes(lg_dst, sizeof lg_dst);

  printf("%016llx\n", (unsigned long long)out);
  return 0;
}
"""


def run(cmd, cwd, env=None):
    return sp.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)


def main():
    if len(sys.argv) < 2:
        print("usage: vplan_vectorize.py <aircc> [gcc]", file=sys.stderr)
        return 2
    aircc = str(pathlib.Path(sys.argv[1]).resolve())
    gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"
    with tempfile.TemporaryDirectory(prefix="vplan-vec-") as td:
        d = pathlib.Path(td)
        src = d / "vplan.c"
        src.write_text(SRC)
        outs = {}
        trace_lines = []
        for tag, cc, extra_env in (
            ("gcc", [gcc, "-O2"], None),
            ("novec", [aircc, "-O2", "--no-air-loop-vectorize"], None),
            ("vplan", [aircc, "-O2"], None),
            ("vplan-structural", [aircc, "-O2", "-fno-unroll-loops"], dict(os.environ, AIR_CV_TRACE="1")),
            ("vplan-native", [aircc, "-O2", "-march=native"], None),
        ):
            exe = d / f"vplan-{tag}"
            r = run([*cc, str(src), "-o", str(exe)], d, env=extra_env)
            if r.returncode != 0:
                print(f"vplan_vectorize: compile failed ({tag}): {r.stderr}", file=sys.stderr)
                return 1
            if tag == "vplan-structural":
                trace_lines = [ln for ln in r.stderr.splitlines() if ln.startswith("AIR_CV_VEC ")]
            r = run([str(exe)], d)
            if r.returncode != 0:
                print(f"vplan_vectorize: run failed ({tag}): rc={r.returncode}", file=sys.stderr)
                return 1
            outs[tag] = r.stdout.strip()
        for tag in ("novec", "vplan", "vplan-native", "vplan-structural"):
            if outs[tag] != outs["gcc"]:
                print(f"vplan_vectorize: mismatch gcc={outs['gcc']} {tag}={outs[tag]}",
                      file=sys.stderr)
                return 1
        # Disable independent scalar unrolling only in the structural witness:
        # the default arm can fully unroll a four-trip fp32 loop before VPlan.
        # All 22 original loop plans remain required here.
        if len(trace_lines) < 22 or sum("shape=countdown " in ln for ln in trace_lines) != 1:
            print(f"vplan_vectorize: expected >=22 vectorized loops, got {len(trace_lines)}:\n" +
                  "\n".join(trace_lines), file=sys.stderr)
            return 1

        # A byte cast of a size_t array subscript is not a unit-stride
        # address after iteration 255. Compile the independent scalar oracle
        # with GCC so AIR cannot transform both the subject and the expected
        # sequence into the same incorrect result.
        idx_src=d / "narrow_index.c"
        idx_src.write_text(r"""#include <stdint.h>
#include <stddef.h>
void put32(uint32_t *dst,const uint32_t *src,size_t n){
  for(size_t i=0;i<n;++i) dst[(uint8_t)i]=src[i]+1;
}
void get32(uint32_t *dst,const uint32_t *src,size_t n){
  for(size_t i=0;i<n;++i) dst[i]=src[(uint8_t)i]+1;
}
void put8(uint8_t *dst,const uint8_t *src,size_t n){
  for(size_t i=0;i<n;++i) dst[(uint8_t)i]=src[i]+1;
}
void get8(uint8_t *dst,const uint8_t *src,size_t n){
  for(size_t i=0;i<n;++i) dst[i]=src[(uint8_t)i]+1;
}
""")
        idx_oracle=d / "narrow_index_oracle.c"
        idx_oracle.write_text(r"""#include <stdint.h>
#include <stddef.h>
#include <string.h>
void put32(uint32_t *,const uint32_t *,size_t),get32(uint32_t *,const uint32_t *,size_t);
void put8(uint8_t *,const uint8_t *,size_t),get8(uint8_t *,const uint8_t *,size_t);
int main(void){
  uint32_t src[512],dst[512],want[512];
  uint8_t ss[512],dd[512],ww[512];
  for(unsigned i=0;i<512;++i){src[i]=i*7+11;ss[i]=(i*13+i/256*7)&255;}
  for(unsigned n=250;n<304;++n){
    memset(dst,0,sizeof dst);memset(want,0,sizeof want);
    for(unsigned i=0;i<n;i++)want[(uint8_t)i]=src[i]+1;
    put32(dst,src,n);if(memcmp(dst,want,sizeof dst))return 1;
    memset(dst,0,sizeof dst);memset(want,0,sizeof want);
    for(unsigned i=0;i<n;i++)want[i]=src[(uint8_t)i]+1;
    get32(dst,src,n);if(memcmp(dst,want,sizeof dst))return 2;
    memset(dd,0,sizeof dd);memset(ww,0,sizeof ww);
    for(unsigned i=0;i<n;i++)ww[(uint8_t)i]=ss[i]+1;
    put8(dd,ss,n);if(memcmp(dd,ww,sizeof dd))return 3;
    memset(dd,0,sizeof dd);memset(ww,0,sizeof ww);
    for(unsigned i=0;i<n;i++)ww[i]=ss[(uint8_t)i]+1;
    get8(dd,ss,n);if(memcmp(dd,ww,sizeof dd))return 4;
  }
  return 0;
}
""")
        idx_host=d / "narrow_index_oracle.o"
        r=run([gcc,"-O0","-c",str(idx_oracle),"-o",str(idx_host)],d)
        if r.returncode:
            print(r.stderr,file=sys.stderr);return 1
        for i,flags in enumerate((("-O2",),("-O3","-march=native"),
                                  ("-O3","-march=native","--no-air-loop-vectorize"))):
            obj=d / f"narrow_index_{i}.o";exe=d / f"narrow_index_{i}"
            r=run([aircc,*flags,"-c",str(idx_src),"-o",str(obj)],d)
            if r.returncode:
                print(r.stderr,file=sys.stderr);return 1
            r=run([gcc,str(idx_host),str(obj),"-o",str(exe)],d)
            if r.returncode or run([str(exe)],d).returncode:
                print(f"narrow index differential failed: {flags}",file=sys.stderr)
                return 1

        # Logical shift after a narrowing uint32_t conversion must not
        # observe the discarded high half of the source uint64_t load.
        shift_src=d / "narrow_shift.c"
        shift_src.write_text(r"""#include <stdint.h>
#include <stddef.h>
void put16(uint16_t *d,const uint64_t *a,size_t n){
  for(size_t i=0;i<n;++i)d[i]=(uint16_t)((uint32_t)a[i]>>17);
}
void put32(uint32_t *d,const uint64_t *a,size_t n){
  for(size_t i=0;i<n;++i)d[i]=(uint32_t)a[i]>>17;
}
void put64(uint64_t *d,const uint64_t *a,size_t n){
  for(size_t i=0;i<n;++i)d[i]=(uint32_t)a[i]>>17;
}
void mix32(uint32_t *d,const uint64_t *a,size_t n){
  for(size_t i=0;i<n;++i)d[i]=((uint32_t)a[i]&255u)+((uint32_t)a[i]>>8);
}
""")
        shift_oracle=d / "narrow_shift_oracle.c"
        shift_oracle.write_text(r"""#include <stdint.h>
#include <stddef.h>
void put16(uint16_t *,const uint64_t *,size_t);
void put32(uint32_t *,const uint64_t *,size_t);
void put64(uint64_t *,const uint64_t *,size_t);
void mix32(uint32_t *,const uint64_t *,size_t);
int main(void){
  uint64_t a[128], d64[128];uint32_t d32[128], mix[128];uint16_t d16[128];
  for(unsigned i=0;i<128;++i)
    a[i]=UINT64_C(0x0000ffff00000000)|(uint32_t)(i*UINT32_C(0x129fe632)+7u);
  for(unsigned n=0;n<128;++n){
    put16(d16,a,n);put32(d32,a,n);put64(d64,a,n);mix32(mix,a,n);
    for(unsigned i=0;i<n;++i){
      uint32_t v=(uint32_t)a[i],want=v>>17;
      if(d16[i]!=want || d32[i]!=want || d64[i]!=want ||
         mix[i]!=(v&255u)+(v>>8))return 1;
    }
  }
  return 0;
}
""")
        shift_host=d / "narrow_shift_oracle.o"
        r=run([gcc,"-O0","-c",str(shift_oracle),"-o",str(shift_host)],d)
        if r.returncode:
            print(r.stderr,file=sys.stderr);return 1
        for i,flags in enumerate((("-O2",),("-O3","-march=native"),
                                  ("-O3","-march=native","--no-air-loop-vectorize"))):
            obj=d / f"narrow_shift_{i}.o";exe=d / f"narrow_shift_{i}"
            r=run([aircc,*flags,"-c",str(shift_src),"-o",str(obj)],d)
            if r.returncode:
                print(r.stderr,file=sys.stderr);return 1
            r=run([gcc,str(shift_host),str(obj),"-o",str(exe)],d)
            if r.returncode or run([str(exe)],d).returncode:
                print(f"narrow shift differential failed: {flags}",file=sys.stderr)
                return 1

        # Do not let the restored virtual-temporary recipe admit a volatile
        # access, a live-out merge slot, or a narrowing cast below lane width.
        # These are independently executed on native x86-64; Wasm does not
        # implement volatile scalar memory mode, so keep its original oracle.
        neg = d / "countdown_negative.c"
        neg.write_text(r"""#include <stdint.h>
#include <stdio.h>
/* Keep volatile memory, an externally live merge result and a narrower
 * lane computation out of the unsigned saturation countdown recipe. */
__attribute__((noinline))
static void volatile_countdown(volatile uint16_t *arr, unsigned n, unsigned k) {
  volatile uint16_t *p = &arr[n];
  unsigned m;
  if (!n) return;
  do { m = *--p; *p = (uint16_t)(m >= k ? m-k : 0); } while (--n);
}
__attribute__((noinline))
static unsigned live_countdown(uint16_t *arr, unsigned n, unsigned k) {
  uint16_t *p = &arr[n];
  unsigned m, tmp=0;
  if (!n) return 0;
  do { m = *--p; tmp = m >= k ? m-k : 0; *p = (uint16_t)tmp; } while (--n);
  return tmp;
}
__attribute__((noinline))
static void narrow_countdown(uint16_t *arr, unsigned n, unsigned k) {
  uint16_t *p = &arr[n];
  unsigned m;
  do { m = *--p; *p = (uint8_t)(m >= k ? m-k : 0); } while (--n);
}

int main(void) {
  unsigned h=0;
  for(unsigned n=1;n<80;++n) for(unsigned j=0;j<5;++j){
    const unsigned k[]={0,1000,32768,65535,70000};
    uint16_t a[80];
    for(unsigned i=0;i<n;++i)a[i]=(uint16_t)(i*1021u+7u);
    volatile_countdown(a,n,k[j]);
    for(unsigned i=0;i<n;++i)h=h*31u+a[i];
    for(unsigned i=0;i<n;++i)a[i]=(uint16_t)(i*1021u+7u);
    h=h*31u+live_countdown(a,n,k[j]);
    h=h*31u+live_countdown(a,0,0xffffffffu); /* guard before unsigned wrap */
    for(unsigned i=0;i<n;++i)h=h*31u+a[i];
    narrow_countdown(a,n,k[j]);
    for(unsigned i=0;i<n;++i)h=h*31u+a[i];
  }
  printf("%u\n",h);
  return 0;
}
""")
        neg_out = {}
        for name, tool in (("gcc",gcc),("aircc",aircc)):
            exe=d / ("countdown-neg-"+name)
            extra=["-fno-unroll-loops"] if name=="aircc" else []
            r=run([tool,"-O2",*extra,str(neg),"-o",str(exe)],d,
                  env=dict(os.environ,AIR_CV_TRACE="1"))
            if r.returncode or "AIR_CV_VEC shape=countdown " in r.stderr:
                print(f"countdown negative unexpectedly admitted ({name}): {r.stderr}",file=sys.stderr)
                return 1
            r=run([str(exe)],d)
            if r.returncode:
                return 1
            neg_out[name]=r.stdout.strip()
        if neg_out["aircc"]!=neg_out["gcc"]:
            print(f"countdown negatives disagree: {neg_out}",file=sys.stderr)
            return 1

        # Cross-ISA: AArch64 NEON compile + trace check (+ QEMU execution when installed).
        a64_obj = d / "vplan-a64.o"
        # No aarch64 sysroot is assumed on the build host: declare the two libc
        # entry points the probe calls instead of including hosted headers.
        asrc = SRC.replace("#include <stdio.h>\n", "int printf(const char *, ...);\n")
        asrc = asrc.replace("#include <string.h>\n", "void *memset(void *, int, unsigned long);\n")
        a64_c = d / "vplan_a64.c"
        a64_c.write_text(asrc)
        r = run([aircc, "--target=aarch64", "-ffreestanding", "-O2", "-fno-unroll-loops", "-c", str(a64_c), "-o", str(a64_obj)],
                d, env=dict(os.environ, AIR_CV_TRACE="1"))
        if r.returncode != 0:
            print(f"vplan_vectorize: aarch64 compile failed: {r.stderr}", file=sys.stderr)
            return 1
        a64_traces = [ln for ln in r.stderr.splitlines() if ln.startswith("AIR_CV_VEC ")]
        if len(a64_traces) < 22 or sum("shape=countdown " in ln for ln in a64_traces) != 1:
            print(f"vplan_vectorize: aarch64 expected >=22 loops, got {len(a64_traces)}",
                  file=sys.stderr)
            return 1
        a64_info = f"aarch64={len(a64_traces)}"
        a64_cc = shutil.which("aarch64-linux-gnu-gcc")
        qemu_a64 = shutil.which("qemu-aarch64")
        if a64_cc and qemu_a64:
            a64_bin = d / "vplan-a64"
            r = run([a64_cc, "-static", str(a64_obj), "-o", str(a64_bin)], d)
            if r.returncode != 0:
                print(f"vplan_vectorize: aarch64 link failed: {r.stderr}", file=sys.stderr)
                return 1
            r = run([qemu_a64, str(a64_bin)], d)
            if r.returncode != 0 or r.stdout.strip() != outs["gcc"]:
                print(f"vplan_vectorize: aarch64 qemu mismatch rc={r.returncode} "
                      f"gcc={outs['gcc']} a64={r.stdout.strip()}", file=sys.stderr)
                return 1
            a64_info += "+qemu"

        # Cross-ISA: Wasm64 SIMD128 compile + trace check (+ Node execution when installed).
        wsrc = SRC.replace("#include <stdio.h>\n", "").replace("#include <string.h>\n", "")
        wsrc = wsrc.replace("memset(f1, 0xff, sizeof f1);", "for (int i = 0; i < 16; i++) f1[i] = 0xffffu;")
        wsrc = wsrc.replace("memset(f2, 0xff, sizeof f2);", "for (int i = 0; i < 32; i++) f2[i] = 0xffffu;")
        wsrc = wsrc.replace("static float fp32_synth4(const float *vz, const float *vy, float w0, float w1) {",
                            "static void fp32_synth4(float *res, const float *vz, const float *vy, const float *pw0, const float *pw1) { float w0 = *pw0, w1 = *pw1;")
        wsrc = wsrc.replace("return a[0] + a[1] + a[2] + a[3] + b[0] + b[1] + b[2] + b[3];",
                            "*res = a[0] + a[1] + a[2] + a[3] + b[0] + b[1] + b[2] + b[3];")
        wsrc = wsrc.replace("float sr = fp32_synth4(vz, vy, 1.5f, -0.75f);",
                            "float w0 = 1.5f, w1 = -0.75f, sr = 0.0f; fp32_synth4(&sr, vz, vy, &w0, &w1);")
        wsrc = wsrc.replace("static void fp32_rgba_vert(float *dst, const float *src, float coeff, int w) {",
                            "static void fp32_rgba_vert(float *dst, const float *src, const float *pcoeff, int w) { float coeff = *pcoeff;")
        wsrc = wsrc.replace("fp32_rgba_vert(rv_dst, rv_src, 0.75f, 25);",
                            "float c1 = 0.75f; fp32_rgba_vert(rv_dst, rv_src, &c1, 25);")
        wsrc = wsrc.replace("fp32_rgba_vert(rv_src + 4, rv_src, 0.5f, 20);",
                            "float c2 = 0.5f; fp32_rgba_vert(rv_src + 4, rv_src, &c2, 20);")
        wsrc = wsrc.replace("static void nonconst_inclusive_f32(float *a, float scale, int lo, int hi) {",
                            "static void nonconst_inclusive_f32(float *a, const float *pscale, int lo, int hi) { float scale = *pscale;")
        wsrc = wsrc.replace("nonconst_inclusive_f32(inc_a, 2.0f, 5, 37);",
                            "float sc = 2.0f; nonconst_inclusive_f32(inc_a, &sc, 5, 37);")
        wsrc = wsrc.replace("static void fp64_map(double *dst, const double *a, const double *b, double k, size_t n) {",
                            "static void fp64_map(double *dst, const double *a, const double *b, const double *pk, size_t n) { double k = *pk;")
        wsrc = wsrc.replace("fp64_map(dd, da, db, 1.5, 37);",
                            "double dk = 1.5; fp64_map(dd, da, db, &dk, 37);")
        for decl in (
            "Dict d;", "uint16_t a16[73], b16[73];", "uint8_t s8[73], d8[73];",
            "int8_t ss8[73];", "uint32_t d32[73], x32[73], y32[73], a32[73], b32[73];",
            "int32_t sd32[73];", "double da[37], db[37], dd[37];",
            "float rv_dst[4 * 25], rv_src[4 * 25];",
            "float rh_out[4 * 20], rh_dec[4 * 8], rh_coeff[16];",
            "uint16_t hbuf[80];", "float inc_a[33];", "uint32_t lg_dst[41];",
        ):
            wsrc = wsrc.replace("  " + decl, "  static " + decl)
        wsrc = wsrc.replace("int main(void) {", "uint64_t run_all(void) {")
        wsrc = wsrc.replace('  printf("%016llx\\n", (unsigned long long)out);\n  return 0;', '  return out;')
        wasm_c = d / "vplan_wasm.c"
        wasm_c.write_text(wsrc)
        wasm_mod = d / "vplan-w64.wasm"
        r = run([aircc, "--target=wasm64-wasi", "-ffreestanding", "-O2", "-fno-unroll-loops", "-S",
                 str(wasm_c), "-o", str(wasm_mod)],
                d, env=dict(os.environ, AIR_CV_TRACE="1"))
        if r.returncode != 0:
            print(f"vplan_vectorize: wasm64 compile failed: {r.stderr}", file=sys.stderr)
            return 1
        w64_traces = [ln for ln in r.stderr.splitlines() if ln.startswith("AIR_CV_VEC ")]
        if len(w64_traces) < 22:
            print(f"vplan_vectorize: wasm64 expected >=22 loops, got {len(w64_traces)}",
                  file=sys.stderr)
            return 1
        w64_info = f"wasm64={len(w64_traces)}"
        node = shutil.which("node")
        if node:
            js = (
                "const fs = require('fs');"
                "const bareM64 = Uint8Array.of(0,0x61,0x73,0x6d,1,0,0,0,5,3,1,4,1);"
                "if (!WebAssembly.validate(bareM64)) process.exit(77);"
                f"const bytes = fs.readFileSync({str(wasm_mod)!r});"
                "const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), {"
                "  wasi_snapshot_preview1: { proc_exit: () => {} }"
                "});"
                "console.log(BigInt.asUintN(64, inst.exports.run_all()).toString(16).padStart(16, '0'));"
            )
            r = run([node, "-e", js], d)
            if r.returncode != 77:
                if r.returncode != 0 or r.stdout.strip() != outs["gcc"]:
                    print(f"vplan_vectorize: wasm64 node mismatch rc={r.returncode} "
                          f"gcc={outs['gcc']} w64={r.stdout.strip()} err={r.stderr}", file=sys.stderr)
                    return 1
                w64_info += "+node"
    print(f"vplan_vectorize: ok (x64={len(trace_lines)} {a64_info} {w64_info}, output={outs['vplan']})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
