/* Build the benchmark and implementation as separate units, without LTO. */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "air/posit.h"

enum { N = 2048 };
static uint32_t a32[N], b32[N], delta32[N];
static uint64_t a64[N], b64[N], delta64[N];
static double af[N], bf[N], deltaf[N];
static volatile uint32_t out32[N];
static volatile uint64_t out64[N];
static volatile double outf[N];
static volatile uint64_t checksum;
static volatile double checksum_fp;
static uint32_t seed = 0x7f218dceU;

static uint32_t next(void) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static double now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

#ifdef POSIT_MATCH_CALLS
double fp_add(double a, double b);
double fp_sub(double a, double b);
double fp_mul(double a, double b);
double fp_div(double a, double b);
#define FPADD fp_add
#define FPSUB fp_sub
#define FPMUL fp_mul
#define FPDIV fp_div
#else
#define FPADD(a,b) ((a) + (b))
#define FPSUB(a,b) ((a) - (b))
#define FPMUL(a,b) ((a) * (b))
#define FPDIV(a,b) ((a) / (b))
#endif

/* Each independent pair is read from arrays and its result is stored.
   The dependent case adds cancelling pairs to avoid a saturated chain. */
#define BENCH(ID, T, ADD, SUB, MUL, DIV, A, B, D, OUT, ONE, SINK)    \
static void bench_##ID(unsigned reps, unsigned mode, unsigned tick) { \
    T val = (ONE);                                              \
    double start = now();                                       \
    if (mode == 0) {                                            \
        for (unsigned r = 0; r < reps; ++r)                       \
            for (unsigned i = 0; i < N; ++i)                      \
                (OUT)[i] = ADD((A)[i], (B)[(i + r) & (N - 1)]);   \
    } else if (mode == 1) {                                     \
        for (unsigned r = 0; r < reps; ++r)                       \
            for (unsigned i = 0; i < N; ++i)                      \
                (OUT)[i] = MUL((A)[i], (B)[(i + r) & (N - 1)]);   \
    } else if (mode == 2) {                                     \
        for (unsigned r = 0; r < reps; ++r)                       \
            for (unsigned i = 0; i < N; ++i)                      \
                val = ADD(val, (D)[i]);                          \
    } else if (mode == 3) {                                     \
        for (unsigned r = 0; r < reps; ++r)                       \
            for (unsigned i = 0; i < N; ++i)                      \
                (OUT)[i] = SUB((A)[i], (B)[(i + r) & (N - 1)]);   \
    } else {                                                   \
        for (unsigned r = 0; r < reps; ++r)                       \
            for (unsigned i = 0; i < N; ++i)                      \
                (OUT)[i] = DIV((A)[i], (B)[(i + r) & (N - 1)]);   \
    }                                                          \
    double elapsed = now() - start;                             \
    if (mode == 2) (SINK) += val;                               \
    else for (unsigned i = 0; i < N; ++i) (SINK) += (OUT)[i];    \
    printf("%u,%s,%s,%.4f\n", tick, #ID,                         \
           mode == 0 ? "add-pairs" : mode == 1 ? "mul-pairs"      \
           : mode == 2 ? "add-chain" : mode == 3 ? "sub-pairs"    \
           : "div-pairs", elapsed / ((double)reps * N));          \
}
BENCH(p32, uint32_t, air_posit32_add, air_posit32_sub, air_posit32_mul,
      air_posit32_div, a32, b32, delta32, out32, UINT32_C(0x40000000), checksum)
BENCH(p64, uint64_t, air_posit64_add, air_posit64_sub, air_posit64_mul,
      air_posit64_div, a64, b64, delta64, out64, UINT64_C(0x4000000000000000), checksum)
BENCH(f64, double, FPADD, FPSUB, FPMUL, FPDIV, af, bf, deltaf, outf, 1.0, checksum_fp)

int main(int argc, char **argv) {
    unsigned reps = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 1024;
    if (!reps || reps > 100000) return 2;
    for (unsigned i = 0; i < N; ++i) {
        uint32_t a = next() & 0xFFFFFU, b = next() & 0xFFFFFU;
        a32[i] = UINT32_C(0x40000000) + (a << 7);
        b32[i] = UINT32_C(0x40000000) + (b << 7);
        a64[i] = (uint64_t)a32[i] << 32;
        b64[i] = (uint64_t)b32[i] << 32;
        af[i] = 1.0 + a * 0x1p-20;
        bf[i] = 1.0 + b * 0x1p-20;
        if (!(i & 1)) {
            uint32_t k = next() & 0xFFFU;
            /* 2^-8 * (1+k/2^12): k_regime=-2, e=0, 26 fraction bits. */
            delta32[i] = UINT32_C(0x10000000) + (k << 14);
            delta64[i] = (uint64_t)delta32[i] << 32;
            deltaf[i] = (1.0 + k * 0x1p-12) * 0x1p-8;
        } else {
            delta32[i] = 0U - delta32[i - 1];
            delta64[i] = UINT64_C(0) - delta64[i - 1];
            deltaf[i] = -deltaf[i - 1];
        }
    }
    puts("round,format,workload,ns_per_op");
    for (unsigned r = 0; r < 6; ++r) {
        for (unsigned mode = 0; mode < 5; ++mode) {
            for (unsigned k = 0; k < 3; ++k) {
                switch ((k + r) % 3) {
                case 0: bench_p32(reps, mode, r); break;
                case 1: bench_p64(reps, mode, r); break;
                case 2: bench_f64(reps, mode, r); break;
                }
            }
        }
    }
    fprintf(stderr, "checksum=%" PRIu64 " fp=%a\n", checksum, checksum_fp);
    return 0;
}
