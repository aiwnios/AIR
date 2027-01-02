/* Benchmark comparing Direct SSA on 32-byte AirValue32 (AirSsaArena32)
 * vs 56-byte AirValue (AirFunction): total memory traffic, cache lines
 * touched, RSS delta, and linear def-use walk throughput. */
#define _POSIX_C_SOURCE 200809L
#include "air/ssa_builder.h"
#include "air/ssa_row32.h"
#include "air/tier.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static size_t current_rss_kb(void) {
  FILE *fp = fopen("/proc/self/statm", "r");
  if (!fp) return 0;
  unsigned long sz = 0, res = 0;
  if (fscanf(fp, "%lu %lu", &sz, &res) != 2) res = 0;
  fclose(fp);
  return (size_t)res * 4u;
}

static void build_synthetic_ssa(AirFunction *f, unsigned nblocks, unsigned ops_per_blk) {
  memset(f, 0, sizeof *f);
  f->argc = 2;
  f->param_f64 = (uint8_t *)calloc(2, 1);
  f->param_cap = 2;
  f->is_aot = 1;

  AirSsaBuilder b;
  air_ssa_b_init(&b, f);

  for (unsigned k = 0; k < nblocks; k++)
    assert(air_ssa_b_reserve_block_id(&b) == k);

  assert(air_ssa_b_begin_block_id(&b, 0, NULL, NULL, 0, NULL, 1) == 0);
  uint32_t a0 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t a1 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  if (nblocks == 1) {
    assert(air_ssa_b_end_ret(&b, a0));
    assert(air_ssa_b_seal(&b));
    return;
  }
  uint32_t e0[2] = {a0, a1};
  assert(air_ssa_b_end_jmp(&b, 1, e0, 2));

  AirType pt[2] = {AIR_U64, AIR_U64};
  for (unsigned k = 1; k < nblocks; k++) {
    uint32_t params[2];
    assert(air_ssa_b_begin_block_id(&b, k, pt, NULL, 2, params, (int)(k + 1)) == k);
    uint32_t p0 = params[0], p1 = params[1];
    uint32_t cur = p0;
    for (unsigned j = 0; j < ops_per_blk; j++) {
      if ((j & 7u) == 0u) {
        uint32_t imm = air_ssa_b_emit(&b, AIR_IMM, 0, AIR_U64, AIR_FORM_IMM, 0, 0, 0, 0,
                                      (uint64_t)(k * 31u + j));
        cur = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, cur, imm, 0, 0, 0);
      } else if ((j & 3u) == 1u) {
        cur = air_ssa_b_emit(&b, AIR_XOR, 0, AIR_U64, AIR_FORM_REG, cur, p1, 0, 0, 0);
      } else {
        cur = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, cur, p0, 0, 0, 0);
      }
    }
    if (k + 1u < nblocks) {
      uint32_t ea[2] = {cur, a1};
      assert(air_ssa_b_end_jmp(&b, k + 1u, ea, 2));
    } else {
      assert(air_ssa_b_end_ret(&b, cur));
    }
  }
  assert(air_ssa_b_seal(&b));
}

static void run_case(const char *label, unsigned nblocks, unsigned ops_per_blk, unsigned iters) {
  size_t rss0 = current_rss_kb();
  AirFunction f = {0};
  build_synthetic_ssa(&f, nblocks, ops_per_blk);
  size_t rss1 = current_rss_kb();

  AirSsaArena32 a32 = {0};
  assert(air_arena32_pack(&f, &a32));
  size_t rss2 = current_rss_kb();

  assert(a32.nv == f.nv && a32.nb == f.nb);
  for (uint32_t i = 0; i < f.nv; i++) {
    assert(a32.v[i].op == (uint16_t)f.v[i].op);
    assert(a32.v[i].mode == (f.v[i].mode ? f.v[i].mode : (uint16_t)f.v[i].aux));
    assert(a32.v[i].form == f.v[i].form);
    assert(a32.v[i].a == f.v[i].a && a32.v[i].b == f.v[i].b && a32.v[i].c == f.v[i].c);
  }

  size_t bytes56 = air_fn56_total_bytes(&f);
  size_t bytes32 = air_arena32_total_bytes(&a32);

  volatile uint64_t sink = 0;
  uint64_t t0 = now_ns();
  uint64_t acc56 = 0;
  for (unsigned it = 0; it < iters; it++) {
    for (uint32_t i = 0; i < f.nv; i++) {
      const AirValue *v = &f.v[i];
      acc56 += (uint64_t)v->op + v->a + v->b + v->c + (v->op == AIR_IMM ? v->imm : 0u);
    }
  }
  uint64_t dt56 = now_ns() - t0;

  uint64_t t1 = now_ns();
  uint64_t acc32 = 0;
  for (unsigned it = 0; it < iters; it++) {
    for (uint32_t i = 0; i < a32.nv; i++) {
      const AirValue32 *v = &a32.v[i];
      acc32 += (uint64_t)v->op + v->a + v->b + v->c + (v->op == AIR_IMM ? v->imm : 0u);
    }
  }
  uint64_t dt32 = now_ns() - t1;
  assert(acc56 == acc32);
  sink = acc32;
  (void)sink;

  double save_pct = 100.0 * (1.0 - (double)bytes32 / (double)bytes56);
  double speedup = (double)dt56 / (double)(dt32 ? dt32 : 1u);
  double mb56 = (double)bytes56 / (1024.0 * 1024.0);
  double mb32 = (double)bytes32 / (1024.0 * 1024.0);
  double ns_per_val_56 = (double)dt56 / ((double)iters * (double)f.nv);
  double ns_per_val_32 = (double)dt32 / ((double)iters * (double)a32.nv);

  printf("%-10s nv=%-6u nb=%-5u | 56B=%5.2f MiB (%4.1f B/v, %.2f ns/v) | "
         "32B=%5.2f MiB (%4.1f B/v, %.2f ns/v) | mem=-%.1f%% walk=%.2fx | rss: 56B=+%zuKiB 32B=+%zuKiB\n",
         label, f.nv, f.nb,
         mb56, (double)bytes56 / (double)f.nv, ns_per_val_56,
         mb32, (double)bytes32 / (double)a32.nv, ns_per_val_32,
         save_pct, speedup,
         rss1 > rss0 ? rss1 - rss0 : 0,
         rss2 > rss1 ? rss2 - rss1 : 0);

  air_arena32_free(&a32);
  air_function_free(&f);
}

int main(void) {
  puts("bench_air_ssa_row32: Direct SSA 32B AirValue32 vs 56B AirValue");
  run_case("medium",  512,  32, 2000);
  run_case("large",   2048, 32, 500);
  run_case("huge",    4096, 64, 100);
  return 0;
}
