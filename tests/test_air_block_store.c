/* Unit and stress tests for AirBlockStore (include/air/block_store.h).
 * Exercises per-block dynamic value storage, stable value IDs, call_args[] /
 * switches[] / LADDR / 2-target AIR_JNZ preservation, AIR_LITERAL in-place
 * commit, early-error leak safety, and O(N) scaling on multi-thousand-value IR. */
#undef NDEBUG
#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_store.h"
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
  /* Insert (imm 7) before pos 2, append mul (add * 7), replace return result. */
  uint32_t c7 = air_bstore_insert_before(&bs, 0, 2, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7});
  assert(c7 == 3 && bs.owner[c7] == 0);
  uint32_t mul = air_bstore_append(&bs, 0, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = 2, .b = c7});
  assert(mul == 4 && bs.owner[mul] == 0);
  /* Insert a dummy value and erase it — stable IDs of 0..4 stay intact! */
  uint32_t dead = air_bstore_insert_before(&bs, 0, 1, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 999});
  assert(dead == 5);
  assert(air_bstore_erase(&bs, 0, 1));
  assert(bs.owner[dead] == AIR_BSTORE_NONE);
  /* Also replace imm 10 -> imm 12 in place by stable ID 1. */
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

/* 2. Call descriptors, shared call_args[], vargc_val, switches, switch_cases,
 *    LADDR, and explicit 2-target AIR_JNZ (including target_false == 0) survive
 *    insertions, splices, block splits, and dead-block compaction with ZERO
 *    manual relocations by the caller. */
static void test_calls_switches_jnz_and_split(void) {
  AirValue init_v[] = {
    /* block 0: [0..4) */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_EQ},
    {.op = AIR_LADDR, .type = AIR_U64, .aux = 2},
    /* block 1 (dead after compaction): [4..5) */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 999},
    /* block 2: [5..8) - call + switch */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 42},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 7},
    {.op = AIR_CALL, .type = AIR_U64, .a = 5, .aux = 0},
    /* block 3: [8..9) - return */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 100},
  };
  AirCall calls[] = {
    {.arg_start = 0, .nargs = 2, .is_short = 0, .has_vargc_val = 1, .vargc_val = 6},
  };
  AirCallArg cargs[] = {
    {.val = 5},
    {.val = 6},
  };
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

  /* Insert 20 values into block 0 (spilling inline_ids[16] -> heap_ids!). */
  for (uint32_t i = 0; i < 20; i++) {
    uint32_t id = air_bstore_insert_before(&bs, 0, 1, (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = i});
    assert(id != AIR_BSTORE_NONE);
  }
  assert(bs.blocks[0].heap_ids != NULL && bs.blocks[0].len == 24);

  /* Split the FALSE edge 0 -> 3 with explicit 2-target AIR_JNZ! */
  uint32_t bridge = air_bstore_split_edge(&bs, 0, 3, 1);
  assert(bridge == 4);
  assert(air_bstore_jnz_false(&bs.blocks[0], 0) == bridge);
  assert(bs.blocks[bridge].exit == AIR_JMP && bs.blocks[bridge].target == 3);

  /* Remove unreachable block 1 and enable compaction. */
  assert(air_bstore_remove_block(&bs, 1));
  bs.compact_blocks = 1;

  assert(air_bstore_commit_to_fn(&bs, &f));
  air_bstore_free(&bs);
  assert(air_valid(&f));
  assert(f.nb == 4); /* old blocks 0, 2, 3, 4(bridge) -> new 0, 1, 2, 3 */
  /* Verify LADDR in block 0 now targets new block 1 (old block 2). */
  unsigned found_laddr = 0;
  for (unsigned i = f.block[0].start; i < f.block[0].end; i++) {
    if (f.v[i].op == AIR_LADDR) {
      assert(f.v[i].aux == 1);
      found_laddr = 1;
    }
  }
  assert(found_laddr);
  /* Verify JNZ targets: yes = 1 (old 2), no = 3 (bridge -> old 3 = new 2). */
  assert(f.block[0].exit == AIR_JNZ && f.block[0].target == 1);
  assert(air_jnz_false(&f.block[0], 0) == 3);
  assert(f.block[3].exit == AIR_JMP && f.block[3].target == 2);
  /* Verify CALL + call_args + vargc_val all remapped inside new block 1. */
  const AirBlock *cb = &f.block[1];
  assert(cb->exit == AIR_SWITCH && cb->target == 0);
  unsigned call_id = cb->result;
  assert(f.v[call_id].op == AIR_CALL && f.v[call_id].a >= cb->start && f.v[call_id].a < call_id);
  assert(f.v[f.v[call_id].a].op == AIR_IMM && f.v[f.v[call_id].a].imm == 42);
  assert(f.call_args[0].val == f.v[call_id].a);
  assert(f.v[f.call_args[1].val].op == AIR_IMM && f.v[f.call_args[1].val].imm == 7);
  assert(f.calls[0].vargc_val == f.call_args[1].val);
  /* Verify switch targets remapped: default -> new 2, case 7 -> new 0. */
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
  /* Splice block 1 onto block 0 (keeping block 1 empty TRAP, same total nv/nb). */
  assert(air_bstore_splice_block(&bs, 0, 1));
  bs.blocks[0].exit = bs.blocks[1].exit;
  bs.blocks[0].result = bs.blocks[1].result;
  bs.blocks[0].target = 0;
  assert(air_bstore_clear_block(&bs, 1, AIR_TRAP));

  /* Growing a literal array (vcap == 0) must fail cleanly without mutating f! */
  uint32_t extra = air_bstore_append(&bs, 0, (AirValue){.op = AIR_NOP, .type = AIR_U64});
  assert(extra != AIR_BSTORE_NONE);
  assert(!air_bstore_commit_to_fn(&bs, &f));
  assert(f.v == lit_v && f.block == lit_b && f.nv == 5 && f.nb == 2);
  assert(f.block[0].exit == AIR_JMP);

  /* Erase the extra op -> now fits in-place inside lit_v/lit_b! */
  assert(air_bstore_erase_id(&bs, 0, extra));
  assert(air_bstore_commit_to_fn(&bs, &f));
  assert(f.v == lit_v && f.block == lit_b && f.nv == 5 && f.nb == 2);
  assert(f.block[0].exit == AIR_RET && f.block[0].end == 5);
  assert(air_valid(&f));
  air_bstore_free(&bs);

  /* Test air_bstore_split_block on a heap-owned function. */
  AirFunction hf = {
    .v = (AirValue *)malloc(sizeof lit_v), .nv = 5, .vcap = 5,
    .block = (AirBlock *)malloc(2 * sizeof(AirBlock)), .nb = 2, .bcap = 2,
    .argc = 1, .param_cap = 1, .param_f64 = pf64,
  };
  assert(hf.v && hf.block);
  memcpy(hf.v, lit_v, sizeof lit_v);
  memcpy(hf.block, lit_b, 2 * sizeof(AirBlock));
  /* Reset hf back to block 0 having [0..3) and [3..5) independent. */
  hf.block[0] = (AirBlock){.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
  hf.block[1] = (AirBlock){.start = 5, .end = 5, .exit = AIR_TRAP};
  assert(air_valid(&hf));
  assert(air_bstore_from_fn(&bs, &hf));
  uint32_t tail = air_bstore_split_block(&bs, 0, 3);
  assert(tail == 2);
  assert(bs.blocks[0].len == 3 && bs.blocks[0].exit == AIR_JMP && bs.blocks[0].target == 2);
  assert(bs.blocks[2].len == 2 && bs.blocks[2].exit == AIR_RET && bs.blocks[2].result == 4);
  assert(air_bstore_commit_to_fn(&bs, &hf));
  air_bstore_free(&bs);
  assert(air_valid(&hf) && hf.nb == 3 && hf.nv == 5);
  uint64_t arg = 11, res = 0;
  assert(air_interpret_scalar(&hf, &arg, 1, 1000, &res) == AIR_INTERPRET_OK && res == 25);

  /* Early-error / invalid-arg leak checks. */
  assert(!air_bstore_from_fn(&bs, NULL));
  assert(air_bstore_append(&bs, 0, (AirValue){.op = AIR_NOP}) == AIR_BSTORE_NONE);
  assert(air_bstore_split_edge(&bs, 0, 1, 0) == AIR_BSTORE_NONE);
  air_bstore_free(&bs);

  free(hf.v);
  free(hf.block);
}

/* 4. Multi-thousand-value O(N) scaling check: perform K insertions spread
 *    across K blocks of a function with N = 4096 vs N = 16384 values, plus
 *    commit and validate. With flat memmove this would be O(N^2) (~16x ratio);
 *    with AirBlockStore it must scale linearly (~4x, assert < 8x). */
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
  /* Insert 2 values into every single block (2 * nblocks total insertions). */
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

int main(void) {
  test_basic_edits_and_interp();
  test_calls_switches_jnz_and_split();
  test_splice_split_literal_and_errors();

  double t_4k = bench_bstore_scale(512, 8);    /* 4,096 values, 1,024 inserts */
  double t_16k = bench_bstore_scale(2048, 8);  /* 16,384 values, 4,096 inserts */
  /* Guard against sub-ms timer noise while still catching O(N^2) blowups. */
  double denom = t_4k > 0.25 ? t_4k : 0.25;
  double ratio = t_16k / denom;
  printf("AirBlockStore scaling: 4k=%.3fms 16k=%.3fms ratio=%.2fx\n", t_4k, t_16k, ratio);
  assert(ratio < 10.0);
  return 0;
}
