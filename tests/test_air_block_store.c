/* Unit and scaling tests for AirBlockStore and all migrated mid-end mutators:
 *   - AirBlockStore primitives (from_fn, commit_to_fn, append, insert_before,
 *     erase, replace_val, splice_block, split_block, split_edge, remove_block)
 *   - call_args[] / vargc_val / switches[] / LADDR / 2-target AIR_JNZ
 *   - AIR_LITERAL in-place commit & OOM / early-error rollback
 *   - Multi-hoist single-scan air_licm() & air_licm_wide()
 *   - Lifted cliffs: >128-block air_compact_blocks(), >256-val ret-diamonds,
 *     explicit-false AIR_JNZ cfg_edge_split
 *   - Multi-thousand-value O(N) scaling across AirBlockStore, diamond folding,
 *     single-pred block merging, and batch air_inline_splice_bs(). */
#undef NDEBUG
#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_store.h"
#include "air/block_licm.h"
#include "air/block_inline.h"
#include "air/cfg_edge_split.h"
#include "air/interpret.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
  struct timespec ts;
#if defined(CLOCK_THREAD_CPUTIME_ID)
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
#else
  clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

/* 1. Roundtrip identity + append + insert_before + erase + replace_val. */
static void test_basic_edits_and_interp(void) {
  AirValue init_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
  };
  AirBlock init_b[] = {
    {.start = 0, .end = 3, .exit = AIR_RET, .result = 2},
  };
  uint8_t pf64[] = {0};
  AirFunction f = {
    .v = (AirValue *)malloc(sizeof init_v), .nv = 3, .vcap = 3,
    .block = (AirBlock *)malloc(sizeof init_b), .nb = 1, .bcap = 1,
    .argc = 1, .param_cap = 1, .param_f64 = pf64,
  };
  assert(f.v && f.block);
  memcpy(f.v, init_v, sizeof init_v);
  memcpy(f.block, init_b, sizeof init_b);
  assert(air_valid(&f));

  AirBlockStore bs;
  assert(air_bstore_from_fn(&bs, &f));
  uint32_t c7 = air_bstore_insert_before(&bs, 0, 2, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7});
  assert(c7 == 3 && bs.owner[c7] == 0);
  uint32_t mul = air_bstore_append(&bs, 0, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = 2, .b = c7});
  assert(mul == 4 && bs.owner[mul] == 0);
  uint32_t dead = air_bstore_insert_before(&bs, 0, 1, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 999});
  assert(dead == 5);
  assert(air_bstore_erase(&bs, 0, 1));
  assert(bs.owner[dead] == AIR_BSTORE_NONE);
  assert(air_bstore_replace_val(&bs, 1, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 12}));
  bs.blocks[0].result = mul;

  assert(air_bstore_commit_to_fn(&bs, &f));
  air_bstore_free(&bs);
  assert(air_valid(&f) && f.nv == 5 && f.nb == 1);

  for (uint64_t x = 0; x < 16; x++) {
    uint64_t res = 0;
    assert(air_interpret_scalar(&f, &x, 1, 1000, &res) == AIR_INTERPRET_OK);
    assert(res == (x + 12u) * 7u);
  }
  free(f.v);
  free(f.block);
}

/* 2. Calls, call_args[], vargc_val, switches, LADDR, explicit 2-target AIR_JNZ. */
static void test_calls_switches_jnz_and_split(void) {
  AirValue init_v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_EQ},
    {.op = AIR_LADDR, .type = AIR_U64, .aux = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 999},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 42},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 7},
    {.op = AIR_CALL, .type = AIR_U64, .a = 5, .aux = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 100},
  };
  AirCall calls[] = {
    {.arg_start = 0, .nargs = 2, .is_short = 0, .has_vargc_val = 1, .vargc_val = 6},
  };
  AirCallArg cargs[] = {{.val = 5}, {.val = 6}};
  AirSwitch sw[] = {{.start = 0, .count = 1, .default_block = 3}};
  AirSwitchCase sc[] = {{.key = 7, .block = 0, .span = 0}};
  AirBlock init_b[4];
  memset(init_b, 0, sizeof init_b);
  init_b[0] = (AirBlock){.start = 0, .end = 4, .exit = AIR_JNZ, .result = 2,
                         .target = 2, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE};
  init_b[1] = (AirBlock){.start = 4, .end = 5, .exit = AIR_RET, .result = 4};
  init_b[2] = (AirBlock){.start = 5, .end = 8, .exit = AIR_SWITCH, .result = 7, .target = 0};
  init_b[3] = (AirBlock){.start = 8, .end = 9, .exit = AIR_RET, .result = 8};

  uint8_t pf64[] = {0};
  AirFunction f = {
    .v = (AirValue *)malloc(sizeof init_v), .nv = 9, .vcap = 9,
    .block = (AirBlock *)malloc(sizeof init_b), .nb = 4, .bcap = 4,
    .calls = calls, .ncalls = 1, .callcap = 1,
    .call_args = cargs, .ncall_args = 2, .call_argcap = 2,
    .switches = sw, .nswitches = 1, .switchcap = 1,
    .switch_cases = sc, .nswitch_cases = 1, .switch_casecap = 1,
    .argc = 1, .param_cap = 1, .param_f64 = pf64,
  };
  assert(f.v && f.block);
  memcpy(f.v, init_v, sizeof init_v);
  memcpy(f.block, init_b, sizeof init_b);
  assert(air_valid(&f));

  AirBlockStore bs;
  assert(air_bstore_from_fn(&bs, &f));
  for (uint32_t i = 0; i < 20; i++) {
    uint32_t id = air_bstore_insert_before(&bs, 0, 1, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = i});
    assert(id != AIR_BSTORE_NONE);
  }
  assert(bs.blocks[0].heap_ids != NULL && bs.blocks[0].len == 24);
  uint32_t bridge = air_bstore_split_edge(&bs, 0, 3, 1);
  assert(bridge == 4 && air_bstore_jnz_false(&bs.blocks[0], 0) == bridge);
  assert(air_bstore_remove_block(&bs, 1));
  bs.compact_blocks = 1;

  assert(air_bstore_commit_to_fn(&bs, &f));
  air_bstore_free(&bs);
  assert(air_valid(&f) && f.nb == 4);
  unsigned found_laddr = 0;
  for (unsigned i = f.block[0].start; i < f.block[0].end; i++) {
    if (f.v[i].op == AIR_LADDR) { assert(f.v[i].aux == 1); found_laddr = 1; }
  }
  assert(found_laddr);
  assert(f.block[0].exit == AIR_JNZ && f.block[0].target == 1);
  assert(air_jnz_false(&f.block[0], 0) == 3);
  assert(f.block[3].exit == AIR_JMP && f.block[3].target == 2);
  const AirBlock *cb = &f.block[1];
  unsigned call_id = cb->result;
  assert(f.v[call_id].op == AIR_CALL && f.v[call_id].a >= cb->start && f.v[call_id].a < call_id);
  assert(f.v[f.v[call_id].a].op == AIR_IMM && f.v[f.v[call_id].a].imm == 42);
  assert(f.call_args[0].val == f.v[call_id].a);
  assert(f.v[f.call_args[1].val].op == AIR_IMM && f.v[f.call_args[1].val].imm == 7);
  assert(f.calls[0].vargc_val == f.call_args[1].val);
  assert(f.switches[0].default_block == 2 && f.switch_cases[0].block == 0);
  free(f.v);
  free(f.block);
}

/* 3. Splice + split_block + AIR_LITERAL in-place commit + error rollback. */
static void test_splice_split_literal_and_errors(void) {
  AirValue lit_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},
    {.op = AIR_MUL, .type = AIR_I64, .a = 3, .b = 3},
  };
  AirBlock lit_b[] = {
    {.start = 0, .end = 3, .exit = AIR_JMP, .target = 1},
    {.start = 3, .end = 5, .exit = AIR_RET, .result = 4},
  };
  uint8_t pf64[] = {0};
  AirFunction f = {AIR_LITERAL(lit_v, lit_b), .argc = 1, .param_f64 = pf64};
  assert(air_valid(&f));

  AirBlockStore bs;
  assert(air_bstore_from_fn(&bs, &f));
  assert(air_bstore_splice_block(&bs, 0, 1));
  bs.blocks[0].exit = bs.blocks[1].exit;
  bs.blocks[0].result = bs.blocks[1].result;
  bs.blocks[0].target = 0;
  assert(air_bstore_clear_block(&bs, 1, AIR_TRAP));

  uint32_t extra = air_bstore_append(&bs, 0, (AirValue){.op = AIR_NOP, .type = AIR_U64});
  assert(extra != AIR_BSTORE_NONE);
  assert(!air_bstore_commit_to_fn(&bs, &f));
  assert(f.v == lit_v && f.block == lit_b && f.nv == 5 && f.nb == 2 && f.block[0].exit == AIR_JMP);

  assert(air_bstore_erase_id(&bs, 0, extra));
  assert(air_bstore_commit_to_fn(&bs, &f));
  assert(f.v == lit_v && f.block == lit_b && f.nv == 5 && f.nb == 2);
  assert(f.block[0].exit == AIR_RET && f.block[0].end == 5 && air_valid(&f));
  air_bstore_free(&bs);

  AirFunction hf = {
    .v = (AirValue *)malloc(sizeof lit_v), .nv = 5, .vcap = 5,
    .block = (AirBlock *)malloc(2 * sizeof(AirBlock)), .nb = 2, .bcap = 2,
    .argc = 1, .param_cap = 1, .param_f64 = pf64,
  };
  assert(hf.v && hf.block);
  memcpy(hf.v, lit_v, sizeof lit_v);
  hf.block[0] = (AirBlock){.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
  hf.block[1] = (AirBlock){.start = 5, .end = 5, .exit = AIR_TRAP};
  assert(air_valid(&hf) && air_bstore_from_fn(&bs, &hf));
  uint32_t tail = air_bstore_split_block(&bs, 0, 3);
  assert(tail == 2 && air_bstore_commit_to_fn(&bs, &hf));
  air_bstore_free(&bs);
  assert(air_valid(&hf) && hf.nb == 3 && hf.nv == 5);
  uint64_t arg = 11, res = 0;
  assert(air_interpret_scalar(&hf, &arg, 1, 1000, &res) == AIR_INTERPRET_OK && res == 25);

  assert(!air_bstore_from_fn(&bs, NULL));
  assert(air_bstore_append(&bs, 0, (AirValue){.op = AIR_NOP}) == AIR_BSTORE_NONE);
  assert(air_bstore_split_edge(&bs, 0, 1, 0) == AIR_BSTORE_NONE);
  air_bstore_free(&bs);
  free(hf.v);
  free(hf.block);
}

/* 4. Multi-hoist single-scan LICM: two independent invariant multiplies in one
 *    loop body hoist in ONE air_licm() call (creating 2 fresh slots at once). */
static void test_multi_hoist_licm_single_scan(void) {
  AirValue v[] = {
    /* block 0 (preheader): var0 = arg0, var1 = arg1, var2 = 0 (acc), var3 = 0 (i) */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 2},
    {.op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 3},
    /* block 1 (loop): acc += (var0 * 17) + (var1 * 31); i += 1; if (i < 10) loop */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 17},
    {.op = AIR_MUL, .type = AIR_U64, .a = 7, .b = 8},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 31},
    {.op = AIR_MUL, .type = AIR_U64, .a = 10, .b = 11},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_U64, .a = 13, .b = 9},
    {.op = AIR_ADD, .type = AIR_U64, .a = 14, .b = 12},
    {.op = AIR_VSET, .type = AIR_U64, .a = 15, .imm = 2},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 3},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 17, .b = 18},
    {.op = AIR_VSET, .type = AIR_U64, .a = 19, .imm = 3},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 10},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 19, .b = 21, .aux = AIR_CC_ULT},
    /* block 2 (exit): ret acc */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
  };
  AirBlock b[] = {
    {.start = 0, .end = 7, .exit = AIR_NEXT},
    {.start = 7, .end = 23, .exit = AIR_JNZ, .result = 22, .target = 1},
    {.start = 23, .end = 24, .exit = AIR_RET, .result = 23},
  };
  uint8_t pf64[] = {0, 0};
  AirFunction f = {
    .v = (AirValue *)malloc(sizeof v), .nv = 24, .vcap = 24,
    .block = (AirBlock *)malloc(sizeof b), .nb = 3, .bcap = 3,
    .vars = (AirVar *)calloc(4, sizeof(AirVar)), .nvars = 4, .varcap = 4,
    .argc = 2, .param_cap = 2, .param_f64 = pf64,
  };
  assert(f.v && f.block && f.vars);
  memcpy(f.v, v, sizeof v);
  memcpy(f.block, b, sizeof b);
  for (unsigned i = 0; i < 4; i++) f.vars[i].type = AIR_U64;

  AirAllocation a = {0};
  assert(air_valid(&f) && air_optimize(&f, &a));
  assert(air_licm(&f, &a, 1) == 1);
  assert(air_valid(&f));
  /* Both independent multiplies hoisted in ONE scan (4 -> 6 vars)! */
  assert(f.nvars == 6);
  /* Verify semantic equivalence via interpreter. */
  for (uint64_t x = 0; x < 8; x++) {
    uint64_t args[2] = {x + 3, x * 5 + 1}, got = 0;
    assert(air_interpret_scalar(&f, args, 2, 10000, &got) == AIR_INTERPRET_OK);
    assert(got == 10u * (args[0] * 17u + args[1] * 31u));
  }
  free(a.last); free(a.reg); free(a.spill);
  free(f.v); free(f.block); free(f.vars);
}

/* 5. Lifted cliffs:
 *    - air_compact_blocks() with 200 blocks (> old 128-block hard cliff)
 *    - air_cfg_prove_edge_split() / commit on explicit-false AIR_JNZ edge. */
static void test_lifted_cliffs(void) {
  /* 200-block function where blocks 1..99 are unreachable -> compact to 101. */
  const unsigned nb = 200;
  AirFunction f = {
    .v = (AirValue *)calloc(nb, sizeof(AirValue)), .nv = nb, .vcap = nb,
    .block = (AirBlock *)calloc(nb, sizeof(AirBlock)), .nb = nb, .bcap = nb,
  };
  assert(f.v && f.block);
  for (unsigned k = 0; k < nb; k++) {
    f.v[k] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = k};
    f.block[k] = (AirBlock){
      .start = k, .end = k + 1,
      .exit = k == 0 ? AIR_JMP : (k + 1 < nb ? AIR_NEXT : AIR_RET),
      .target = k == 0 ? 100u : 0u,
      .result = k + 1 == nb ? k : 0u,
    };
  }
  assert(air_valid(&f));
  AirAllocation a = {0};
  assert(air_reserve_values(&f, &a));
  unsigned dropped = air_compact_blocks(&f, &a, 512, 0);
  assert(dropped == 99u && f.nb == 101u && f.nv == 101u && air_valid(&f));
  uint64_t got = 0;
  assert(air_interpret_scalar(&f, NULL, 0, 5000, &got) == AIR_INTERPRET_OK && got == 199u);
  free(a.last); free(a.reg); free(a.spill);
  free(f.v);
  free(f.block);

  /* Explicit-false AIR_JNZ edge split into a real join. */
  AirValue sv[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
  };
  AirBlock sb[3];
  memset(sb, 0, sizeof sb);
  sb[0] = (AirBlock){.start = 0, .end = 1, .exit = AIR_JNZ, .result = 0,
                     .target = 1, .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE};
  sb[1] = (AirBlock){.start = 1, .end = 2, .exit = AIR_JMP, .target = 2};
  sb[2] = (AirBlock){.start = 2, .end = 3, .exit = AIR_RET, .result = 2};
  uint8_t pf64[] = {0};
  AirFunction ef = {
    .v = (AirValue *)malloc(sizeof sv), .nv = 3, .vcap = 3,
    .block = (AirBlock *)malloc(sizeof sb), .nb = 3, .bcap = 3,
    .argc = 1, .param_cap = 1, .param_f64 = pf64,
  };
  assert(ef.v && ef.block);
  memcpy(ef.v, sv, sizeof sv);
  memcpy(ef.block, sb, sizeof sb);
  AirCfgEdgeSplit split;
  assert(air_cfg_prove_edge_split(&ef, 0, 2, &split));
  assert(split.edge.kind == AIR_CFG_EDGE_NOT_TAKEN);
  assert(air_cfg_commit_edge_split(&ef, &split));
  assert(ef.nb == 4 && air_jnz_false(&ef.block[0], 0) == 3 && ef.block[3].target == 2);
  assert(air_valid(&ef));
  free(ef.v);
  free(ef.block);
}

/* 6. O(N) scaling check #1: AirBlockStore multi-block inserts + commit. */
static double bench_bstore_scale(uint32_t nblocks, uint32_t ops_per_block) {
  uint32_t nv = nblocks * ops_per_block;
  AirFunction f = {
    .v = (AirValue *)calloc(nv, sizeof(AirValue)),
    .nv = nv, .vcap = nv,
    .block = (AirBlock *)calloc(nblocks, sizeof(AirBlock)),
    .nb = nblocks, .bcap = nblocks,
    .argc = 1, .param_cap = 1,
    .param_f64 = (uint8_t *)calloc(1, 1),
  };
  assert(f.v && f.block && f.param_f64);
  for (uint32_t b = 0; b < nblocks; b++) {
    uint32_t start = b * ops_per_block;
    f.v[start] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = b + 1u};
    for (uint32_t j = 1; j < ops_per_block; j++) {
      f.v[start + j] = (AirValue){
        .op = AIR_ADD, .type = AIR_I64, .a = start + j - 1u, .b = start
      };
    }
    f.block[b] = (AirBlock){
      .start = start,
      .end = start + ops_per_block,
      .exit = (b + 1u < nblocks) ? AIR_NEXT : AIR_RET,
      .result = (b + 1u < nblocks) ? 0u : (start + ops_per_block - 1u),
    };
  }
  assert(air_valid(&f));

  double t0 = now_ms();
  AirBlockStore bs;
  assert(air_bstore_from_fn(&bs, &f));
  for (uint32_t b = 0; b < nblocks; b++) {
    uint32_t c1 = air_bstore_insert_before(&bs, b, 1, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3});
    uint32_t a1 = air_bstore_append(&bs, b, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = c1, .b = c1});
    assert(c1 != AIR_BSTORE_NONE && a1 != AIR_BSTORE_NONE);
  }
  assert(air_bstore_commit_to_fn(&bs, &f));
  air_bstore_free(&bs);
  double elapsed = now_ms() - t0;

  assert(air_valid(&f));
  assert(f.nv == nv + 2u * nblocks && f.nb == nblocks);
  free(f.v);
  free(f.block);
  free(f.param_f64);
  return elapsed;
}

/* 7. O(N) scaling check #2: batch multi-call air_inline_splice_bs() over
 *    nblocks blocks (1 call per block -> 512 vs 2048 splices in ONE session). */
static double bench_inline_batch_scale(uint32_t nblocks) {
  AirInlineLeaf leaf = {
    .argc = 1, .n = 3, .result = 2,
    .value = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 7},
      {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
    },
  };
  uint32_t nv = nblocks * 4u;
  AirFunction f = {
    .v = (AirValue *)calloc(nv, sizeof(AirValue)), .nv = nv, .vcap = nv,
    .block = (AirBlock *)calloc(nblocks, sizeof(AirBlock)), .nb = nblocks, .bcap = nblocks,
    .calls = (AirCall *)calloc(nblocks, sizeof(AirCall)), .ncalls = nblocks, .callcap = nblocks,
    .call_args = (AirCallArg *)calloc(nblocks, sizeof(AirCallArg)), .ncall_args = nblocks, .call_argcap = nblocks,
    .argc = 1, .param_cap = 1, .param_f64 = (uint8_t *)calloc(1, 1),
  };
  assert(f.v && f.block && f.calls && f.call_args && f.param_f64);
  for (uint32_t b = 0; b < nblocks; b++) {
    uint32_t s = b * 4u;
    f.v[s + 0] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = b};
    f.v[s + 1] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .aux = (int)b};
    f.v[s + 2] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
    f.v[s + 3] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = s + 1, .b = s + 2};
    f.calls[b] = (AirCall){.arg_start = b, .nargs = 1, .is_short = 1, .short_data_idx = 0};
    f.call_args[b] = (AirCallArg){.val = s};
    f.block[b] = (AirBlock){
      .start = s, .end = s + 4u,
      .exit = (b + 1u < nblocks) ? AIR_NEXT : AIR_RET,
      .result = (b + 1u < nblocks) ? 0u : (s + 3u),
    };
  }
  assert(air_valid(&f));

  double t0 = now_ms();
  AirBlockStore bs;
  assert(air_bstore_from_fn(&bs, &f));
  for (uint32_t b = 0; b < nblocks; b++) {
    assert(air_inline_splice_bs(&bs, &f, b, 1, &leaf, 16384u));
  }
  assert(air_bstore_commit_to_fn(&bs, &f));
  air_bstore_free(&bs);
  double elapsed = now_ms() - t0;

  assert(air_valid(&f) && f.nv == nv + 2u * nblocks);
  free(f.v); free(f.block); free(f.calls); free(f.call_args); free(f.param_f64);
  return elapsed;
}

/* 8. O(N) scaling check #3: air_merge_single_pred_blocks_policy over long chain
 *    of 512 vs 2048 single-pred blocks. */
static double bench_merge_scale(uint32_t nblocks) {
  uint32_t nv = nblocks * 2u;
  AirFunction f = {
    .v = (AirValue *)calloc(nv, sizeof(AirValue)), .nv = nv, .vcap = nv,
    .block = (AirBlock *)calloc(nblocks, sizeof(AirBlock)), .nb = nblocks, .bcap = nblocks,
  };
  assert(f.v && f.block);
  for (uint32_t b = 0; b < nblocks; b++) {
    uint32_t s = b * 2u;
    f.v[s + 0] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = b};
    f.v[s + 1] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = s, .b = s};
    f.block[b] = (AirBlock){
      .start = s, .end = s + 2u,
      .exit = (b + 1u < nblocks) ? AIR_JMP : AIR_RET,
      .target = (b + 1u < nblocks) ? (b + 1u) : 0u,
      .result = (b + 1u < nblocks) ? 0u : (s + 1u),
    };
  }
  AirAllocation a = {0};
  assert(air_valid(&f) && air_reserve_values(&f, &a));
  for (uint32_t b = 0; b < nblocks; b++) air_liveness_block(&f, &a, &f.block[b]);
  unsigned *pred = (unsigned *)calloc(nblocks, sizeof *pred);
  assert(pred);

  double t0 = now_ms();
  air_merge_single_pred_blocks_policy(&f, &a, pred, 1);
  double elapsed = now_ms() - t0;

  assert(air_valid(&f));
  free(pred);
  free(a.last); free(a.reg); free(a.spill);
  free(f.v);
  free(f.block);
  return elapsed;
}

int main(void) {
  test_basic_edits_and_interp();
  test_calls_switches_jnz_and_split();
  test_splice_split_literal_and_errors();
  test_multi_hoist_licm_single_scan();
  test_lifted_cliffs();

  double t_bs4 = bench_bstore_scale(512, 8);
  double t_bs16 = bench_bstore_scale(2048, 8);
  double r_bs = t_bs16 / (t_bs4 > 0.25 ? t_bs4 : 0.25);

  double t_in4 = bench_inline_batch_scale(512);
  double t_in16 = bench_inline_batch_scale(2048);
  double r_in = t_in16 / (t_in4 > 0.25 ? t_in4 : 0.25);

  double t_mg4 = bench_merge_scale(512);
  double t_mg16 = bench_merge_scale(2048);
  double r_mg = t_mg16 / (t_mg4 > 0.25 ? t_mg4 : 0.25);

  printf("AirBlockStore O(N) scaling:\n"
         "  bstore inserts: 4k=%.3fms 16k=%.3fms ratio=%.2fx\n"
         "  inline batch:   512=%.3fms 2048=%.3fms ratio=%.2fx\n"
         "  block merge:    512=%.3fms 2048=%.3fms ratio=%.2fx\n",
         t_bs4, t_bs16, r_bs, t_in4, t_in16, r_in, t_mg4, t_mg16, r_mg);
  assert(r_bs < 10.0 && r_in < 10.0 && r_mg < 10.0);
  return 0;
}
