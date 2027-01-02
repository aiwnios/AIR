#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/pgo.h"

#if defined(__linux__)
#  include <unistd.h>
#endif
#if defined(__linux__) && defined(__x86_64__)
#  include <sys/mman.h>
#endif

static void free_fn(AirFunction *f) {
  free(f->v);
  free(f->block);
  free(f->vars);
  free(f->calls);
  free(f->call_args);
  free((void *)f->param_f64);

  memset(f, 0, sizeof *f);
}

/* Build a 4-block branching function:
 *   f(x) = (x > 0) ? (x * 3 + 1) : (x - 7)
 */
static void build_branch_fn(AirFunction *f) {
  AirValue vals[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},                            /* 0: x */
    {.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0},                   /* 1: v0 = x */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},                            /* 2: 0 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 2, .aux = AIR_CC_SGT}, /* 3: x > 0 */

    /* b1: res = x - 7 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                           /* 4 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 7},                            /* 5 */
    {.op = AIR_SUB, .type = AIR_I64, .a = 4, .b = 5},                      /* 6 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 6, .imm = 1},                   /* 7 */

    /* b2: res = x * 3 + 1 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                           /* 8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},                            /* 9 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 8, .b = 9},                      /* 10 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},                            /* 11 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 10, .b = 11},                    /* 12 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 12, .imm = 1},                  /* 13 */

    /* b3: return res */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 1},                           /* 14 */
  };
  AirBlock blks[] = {
    {.start = 0, .end = 4, .exit = AIR_JNZ, .result = 3, .target = 2},
    {.start = 4, .end = 8, .exit = AIR_JMP, .target = 3},
    {.start = 8, .end = 14, .exit = AIR_NEXT},
    {.start = 14, .end = 15, .exit = AIR_RET, .result = 14},
  };
  int blines[] = {10, 20, 30, 40};
  AirVar vars[] = {
    {.type = AIR_I64},
    {.type = AIR_I64},
  };

  memset(f, 0, sizeof *f);
  f->nv = (unsigned)(sizeof vals / sizeof vals[0]);
  f->vcap = f->nv;
  f->v = (AirValue *)malloc(sizeof vals);
  memcpy(f->v, vals, sizeof vals);

  f->nb = (unsigned)(sizeof blks / sizeof blks[0]);
  f->bcap = f->nb;
  f->block = (AirBlock *)malloc(sizeof blks);
  memcpy(f->block, blks, sizeof blks);
  for (unsigned bi = 0; bi < f->nb; bi++) air_block_set_line(f, bi, blines[bi]);

  f->nvars = (unsigned)(sizeof vars / sizeof vars[0]);
  f->vars = (AirVar *)malloc(sizeof vars);
  memcpy(f->vars, vars, sizeof vars);
  f->argc = 1;
  f->param_f64 = (uint8_t *)calloc(1u, sizeof(uint8_t));
  assert(f->param_f64 != NULL);
  assert(air_valid(f));
}

static void test_pgo_map_serialize_roundtrip(void) {
  AirPgoMap map;
  air_pgo_map_init(&map, 16u);

  uint32_t idx = 999u;
  assert(!air_pgo_map_alloc(NULL, "fn", 1, 1, &idx));
  assert(!air_pgo_map_alloc(&map, NULL, 1, 1, &idx));
  assert(!air_pgo_map_alloc(&map, "", 1, 1, &idx));
  assert(!air_pgo_map_alloc(&map, "fn", 0, 1, &idx));
  assert(!air_pgo_map_alloc(&map, "fn", AIR_MAX_BLOCKS + 1u, 1, &idx));
  assert(!air_pgo_map_alloc(&map, "fn", 1, 1, NULL));

  assert(air_pgo_map_alloc(&map, "alpha", 3u, 0x1111ULL, &idx) && idx == 0u);
  assert(air_pgo_map_alloc(&map, "beta", 5u, 0x2222ULL, &idx) && idx == 3u);
  assert(air_pgo_map_alloc(&map, "gamma", 8u, 0x3333ULL, &idx) && idx == 8u);
  assert(map.count == 3u && map.total_counters == 16u);
  assert(!air_pgo_map_alloc(&map, "overflow", 1u, 0x4444ULL, &idx));

  uint8_t *buf = NULL;
  size_t sz = 0;
  assert(air_pgo_map_serialize(&map, &buf, &sz));
  assert(buf != NULL && sz > AIR_PGO_MAP_FOOTER_SIZE);
  /* The trailer on the wire must use the published format magic. */
  assert(memcmp(buf + sz - AIR_PGO_MAP_FOOTER_SIZE, AIR_PGO_MAP_MAGIC,
                AIR_PGO_MAP_MAGIC_LEN) == 0);

  /* Legacy "AIRPGO01" trailers from early writers still decode. */
  {
    uint8_t *legacy = (uint8_t *)malloc(sz);
    assert(legacy != NULL);
    memcpy(legacy, buf, sz);
    memcpy(legacy + sz - AIR_PGO_MAP_FOOTER_SIZE, "AIRPGO01", 8);
    AirPgoMap legacy_map;
    air_pgo_map_init(&legacy_map, 16u);
    assert(air_pgo_map_deserialize(&legacy_map, legacy, sz));
    assert(legacy_map.count == 3u);
    air_pgo_map_free(&legacy_map);
    free(legacy);
  }

  AirPgoMap decoded;
  air_pgo_map_init(&decoded, 16u);
  assert(air_pgo_map_deserialize(&decoded, buf, sz));
  assert(decoded.count == 3u && decoded.total_counters == 16u);
  assert(strcmp(decoded.fns[0].name, "alpha") == 0 && decoded.fns[0].base_idx == 0u &&
         decoded.fns[0].nb == 3u && decoded.fns[0].cfg_hash == 0x1111ULL);
  assert(strcmp(decoded.fns[1].name, "beta") == 0 && decoded.fns[1].base_idx == 3u &&
         decoded.fns[1].nb == 5u && decoded.fns[1].cfg_hash == 0x2222ULL);
  assert(strcmp(decoded.fns[2].name, "gamma") == 0 && decoded.fns[2].base_idx == 8u &&
         decoded.fns[2].nb == 8u && decoded.fns[2].cfg_hash == 0x3333ULL);

  /* Corrupt magic / truncated / oversized / embedded NUL leave decoded intact. */
  uint8_t *bad = (uint8_t *)malloc(sz);
  assert(bad != NULL);
  memcpy(bad, buf, sz);
  bad[sz - AIR_PGO_MAP_FOOTER_SIZE] = 'X';
  assert(!air_pgo_map_deserialize(&decoded, bad, sz));
  assert(decoded.count == 3u);

  assert(!air_pgo_map_deserialize(&decoded, buf, sz - 1u));
  assert(!air_pgo_map_deserialize(&decoded, buf, 8u));

  AirPgoMap small_limit;
  air_pgo_map_init(&small_limit, 15u);
  assert(!air_pgo_map_deserialize(&small_limit, buf, sz));
  assert(small_limit.count == 0u);
  air_pgo_map_free(&small_limit);

  /* Embedded NUL inside first entry name must be rejected. */
  memcpy(bad, buf, sz);
  bad[AIR_PGO_MAP_ENTRY_HDR_SIZE + 1u] = '\0';
  assert(!air_pgo_map_deserialize(&decoded, bad, sz));
  assert(decoded.count == 3u);
  free(bad);

  /* Append trailer onto a synthetic binary file and decode from full image. */
  char path[256];
#if defined(__linux__)
  snprintf(path, sizeof path, "/tmp/test_air_pgo_map_%lu.bin", (unsigned long)getpid());
#else
  snprintf(path, sizeof path, "test_air_pgo_map.bin");
#endif
  remove(path);
  FILE *fp = fopen(path, "wb");
  assert(fp != NULL);
  const uint8_t prefix[37] = {0x7f, 'E', 'L', 'F'};
  assert(fwrite(prefix, 1, sizeof prefix, fp) == sizeof prefix);
  fclose(fp);

  size_t appended = 0;
  assert(air_pgo_map_append_file(&map, path, &appended));
  assert(appended == sz);

  fp = fopen(path, "rb");
  assert(fp != NULL);
  assert(fseek(fp, 0, SEEK_END) == 0);
  long flen = ftell(fp);
  assert(flen == (long)(sizeof prefix + sz));
  rewind(fp);
  uint8_t *img = (uint8_t *)malloc((size_t)flen);
  assert(img != NULL && fread(img, 1, (size_t)flen, fp) == (size_t)flen);
  fclose(fp);

  AirPgoMap from_file;
  air_pgo_map_init(&from_file, 64u);
  assert(air_pgo_map_deserialize(&from_file, img, (size_t)flen));
  assert(from_file.count == 3u && from_file.total_counters == 16u);
  assert(strcmp(from_file.fns[2].name, "gamma") == 0);

  free(img);
  remove(path);
  free(buf);
  air_pgo_map_free(&from_file);
  air_pgo_map_free(&decoded);
  air_pgo_map_free(&map);
}

typedef struct {
  uint32_t base_idx;
  uint32_t nblocks;
  int data_idx;
  int fail_reserve;
} TestSlotCtx;

static int test_reserve_slot(void *ctx, uint32_t base_idx, uint32_t nblocks,
                             int *data_idx_out) {
  TestSlotCtx *sc = (TestSlotCtx *)ctx;
  if (sc->fail_reserve) return 0;
  sc->base_idx = base_idx;
  sc->nblocks = nblocks;
  *data_idx_out = sc->data_idx;
  return 1;
}

static unsigned test_failing_emit_ptr(void *ctx, AirFunction *f,
                                      unsigned block_idx) {
  (void)ctx;
  (void)f;
  (void)block_idx;
  return UINT32_MAX;
}

typedef struct {
  AirPgoSession *sess;
  const char *path;
  const uint8_t *old_map;
  size_t old_map_size;
  uint32_t displaced_base;
  int nested_fail;
} TestOverlap;

static int test_overlap_reserve(void *ctx, uint32_t base_idx, uint32_t nb,
                                int *data_idx_out) {
  TestOverlap *overlap = (TestOverlap *)ctx;
  (void)data_idx_out;
  assert(base_idx == 1u && nb == 4u);
  /* Force the order reserve A, publish or roll back B, then roll back A.
     No timing or platform threading tricks are needed to exercise the
     same map interleave seen with independent compilation workers. */
  if (overlap->nested_fail) {
    AirFunction nested;
    build_branch_fn(&nested);
    TestSlotCtx bad = {.fail_reserve = 1};
    assert(!air_pgo_instrument_fn(&nested, &overlap->sess->map, "nested", 0, 0,
                                  NULL, NULL, test_reserve_slot, NULL, &bad));
    assert(overlap->sess->map.total_counters == 5u);
    free_fn(&nested);
  } else {
    assert(air_pgo_map_alloc(&overlap->sess->map, "kept", 1u, 3u,
                             &overlap->displaced_base));
    assert(overlap->displaced_base == 5u);
    uint8_t *buf = NULL;
    size_t size = 0;
    assert(!air_pgo_map_serialize(&overlap->sess->map, &buf, &size));
    assert(!buf && !size);
    assert(!air_pgo_map_deserialize(&overlap->sess->map, overlap->old_map,
                                    overlap->old_map_size));
    /* Publication cannot see the uncommitted entry. An early flush must
       not consume the session's once-only final flush. */
    assert(!air_pgo_session_flush(overlap->sess, overlap->path, NULL));
  }
  return 0;
}

static void test_pgo_map_interleaved_rollback(void) {
  char path[256];
#if defined(__linux__)
  snprintf(path, sizeof path, "/tmp/test_air_pgo_rollback_%lu.aipgo",
           (unsigned long)getpid());
#else
  snprintf(path, sizeof path, "test_air_pgo_rollback.aipgo");
#endif
  remove(path);
  uint64_t counters[8] = {7, 37, 37, 37, 37, 11, 13, 17};
  AirPgoSession sess;
  air_pgo_session_init(&sess, counters, 8);
  uint32_t base = UINT32_MAX;
  /* Distinguish reservations by slot, not by name: both the original and
     failed reservations deliberately share the same name and hash. */
  assert(air_pgo_map_alloc(&sess.map, "original", 1u, 2u, &base));
  assert(base == 0u);
  AirFunction f;
  build_branch_fn(&f);
  AirValue *original = f.v;
  unsigned old_nv = f.nv;
  uint8_t *old_map = NULL;
  size_t old_map_size = 0;
  assert(air_pgo_map_serialize(&sess.map, &old_map, &old_map_size));
  TestOverlap overlap = {.sess = &sess, .path = path, .old_map = old_map,
                         .old_map_size = old_map_size, .nested_fail = 1};
  assert(!air_pgo_instrument_fn(&f, &sess.map, "original", 2, 1,
                                NULL, NULL, test_overlap_reserve, NULL, &overlap));
  assert(sess.map.count == 1u && sess.map.total_counters == 1u);
  overlap.nested_fail = 0;
  assert(!air_pgo_instrument_fn(&f, &sess.map, "original", 2, 1,
                                NULL, NULL, test_overlap_reserve, NULL, &overlap));
  free(old_map);
  assert(f.v == original && f.nv == old_nv && air_valid(&f));
  assert(sess.map.count == 2u && sess.map.total_counters == 6u);
  assert(air_pgo_map_alloc(&sess.map, "next", 2u, 5u, &base) && base == 6u);
  assert(!air_pgo_map_alloc(&sess.map, "overflow", 1u, 6u, &base));

  uint8_t *buf = NULL;
  size_t size = 0;
  assert(air_pgo_map_serialize(&sess.map, &buf, &size));
  AirPgoMap loaded;
  air_pgo_map_init(&loaded, 8);
  assert(air_pgo_map_deserialize(&loaded, buf, size));
  assert(loaded.count == 3u && loaded.total_counters == 8u);
  assert(!strcmp(loaded.fns[0].name, "original") && loaded.fns[0].base_idx == 0u);
  assert(!strcmp(loaded.fns[1].name, "kept") && loaded.fns[1].base_idx == 5u);
  assert(!strcmp(loaded.fns[2].name, "next") && loaded.fns[2].base_idx == 6u);
  free(buf);
  air_pgo_map_free(&loaded);

  AirPgoFlushStats stats = {0};
  assert(air_pgo_session_flush(&sess, path, &stats));
  assert(stats.total_fns == 3u && stats.executed_fns == 3u);
  /* 7 + 11 + 13 + 17; the nonzero sentinel values in the hole must not
     be read or attributed to a function. */
  assert(stats.run_execs == 48u);
  remove(path);
  free_fn(&f);
  air_pgo_session_free(&sess);
}

static void test_instrument_fn_guards_and_roundtrip(void) {
  char prof_path[256];
#if defined(__linux__)
  snprintf(prof_path, sizeof prof_path, "/tmp/test_air_pgo_sess_%lu.aipgo",
           (unsigned long)getpid());
#else
  snprintf(prof_path, sizeof prof_path, "test_air_pgo_sess.aipgo");
#endif
  remove(prof_path);

  /* 1. Guard checks & rollback on reserve/emit failure. */
  AirPgoSession sess;
  air_pgo_session_init(&sess, NULL, 1024u);

  AirFunction f_guard;
  build_branch_fn(&f_guard);

  TestSlotCtx bad_res = {.data_idx = 0, .fail_reserve = 1};
  assert(!air_pgo_instrument_fn(&f_guard, &sess.map, "guarded", 0, 0,
                                NULL, NULL, test_reserve_slot, NULL, &bad_res));
  assert(sess.map.count == 0u && sess.map.total_counters == 0u);

  TestSlotCtx bad_emit = {.data_idx = 0};
  assert(!air_pgo_instrument_fn(&f_guard, &sess.map, "guarded", 0, 0,
                                NULL, NULL, NULL, test_failing_emit_ptr, &bad_emit));
  assert(sess.map.count == 0u && sess.map.total_counters == 0u);

  f_guard.nasms = 1;
  TestSlotCtx good_ctx = {.data_idx = 0};
  assert(!air_pgo_instrument_fn(&f_guard, &sess.map, "asm_fn", 0, 0,
                                NULL, NULL, test_reserve_slot, NULL, &good_ctx));
  f_guard.nasms = 0;

  f_guard.npins = 1;
  assert(!air_pgo_instrument_fn(&f_guard, &sess.map, "pin_fn", 0, 0,
                                NULL, NULL, test_reserve_slot, NULL, &good_ctx));
  f_guard.npins = 0;
  free_fn(&f_guard);

  /* 2. Empty map flush does not lock out subsequent flush. */
  AirPgoFlushStats fstats = {0};
  assert(!air_pgo_session_flush(&sess, prof_path, &fstats));

  /* 3. Instrument branch_fn + an unexecuted cold_fn using default
   *    air_pgo_emit_counter_ptr() + AirAllocation liveness recompute. */
  AirFunction f_hot;
  build_branch_fn(&f_hot);
  uint64_t hot_hash = air_pgo_fn_fingerprint(&f_hot, "hot_branch", 0);
  AirAllocation alloc = {0};
  AirOptimizerScratch scratch = {0};
  assert(air_optimize_target_scratch(&f_hot, &alloc, 0, &scratch));

  TestSlotCtx hot_slot = {.data_idx = 3};
  assert(air_pgo_instrument_fn(&f_hot, &sess.map, "hot_branch", hot_hash, 1,
                               &alloc, &scratch, test_reserve_slot, NULL,
                               &hot_slot));
  assert(hot_slot.base_idx == 0u && hot_slot.nblocks == 4u);
  assert(sess.map.count == 1u && sess.map.total_counters == 4u);
  assert(air_valid(&f_hot));
  assert(alloc.cap >= f_hot.nv);

  /* Confirm AIR_DATA_ADDR(aux=3) was spliced into the instrumented IR. */
  int saw_data_addr = 0;
  for (unsigned i = 0; i < f_hot.nv; i++) {
    if (f_hot.v[i].op == AIR_DATA_ADDR && f_hot.v[i].aux == 3)
      saw_data_addr++;
  }
  assert(saw_data_addr == 4);

  /* Also reserve a second cold function in the map. */
  uint32_t cold_base = 0;
  assert(air_pgo_map_alloc(&sess.map, "cold_fn", 2u, 0xCAFEULL, &cold_base));
  assert(cold_base == 4u && sess.map.total_counters == 6u);

  assert(air_pgo_session_alloc_counters(&sess));
  assert(sess.counters != NULL && sess.counter_cap == 6u);

  /* The counter buffer is final: a later reservation must not hand out slots
   * beyond it (the map used to keep growing up to max_counters). */
  uint32_t late_base = 0;
  assert(!air_pgo_map_alloc(&sess.map, "late_fn", 1u, 0x1234ULL, &late_base));
  assert(sess.map.total_counters == 6u);

#if defined(__linux__) && defined(__x86_64__)
  /* Compile instrumented IR with AIR_DATA_ADDR relocs and execute in mmap! */
  AirMachineCode mc = {0};
  AirRelocs relocs = {0};
  AirCompileError cerr = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &f_hot, &mc, &relocs, &cerr));
  assert(mc.bytes && mc.size && relocs.count == 4);

  size_t code_sz = (mc.size + 7u) & ~(size_t)7u;
  size_t map_sz = code_sz + sizeof(uint64_t);
  uint8_t *mem = (uint8_t *)mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, mc.bytes, mc.size);

  uint64_t *slot_ptr = (uint64_t *)(mem + code_sz);
  *slot_ptr = (uint64_t)(uintptr_t)&sess.counters[hot_slot.base_idx];

  for (size_t i = 0; i < relocs.count; i++) {
    assert(relocs.items[i].kind == AIR_RELOC_X64_DATA);
    assert(relocs.items[i].id == 3u);
    int64_t disp = (int64_t)(code_sz - (size_t)relocs.items[i].site - 4u);
    int32_t d32 = (int32_t)disp;
    memcpy(mem + relocs.items[i].site, &d32, sizeof d32);
  }
  assert(!mprotect(mem, map_sz, PROT_READ | PROT_EXEC));

  typedef int64_t (*BranchFn)(int64_t);
  BranchFn fn = NULL;
  memcpy(&fn, &mem, sizeof fn);
  for (int i = 0; i < 19; i++) assert(fn(5) == 16);
  assert(fn(-2) == -9);

  assert(sess.counters[0] == 20u); /* b0: 20 calls */
  assert(sess.counters[1] == 1u);  /* b1: 1 negative */
  assert(sess.counters[2] == 19u); /* b2: 19 positive */
  assert(sess.counters[3] == 20u); /* b3: 20 exits */

  assert(!munmap(mem, map_sz));
  air_relocs_dispose(&relocs);
  air_machine_code_dispose(&mc);
#else
  sess.counters[0] = 20u;
  sess.counters[1] = 1u;
  sess.counters[2] = 19u;
  sess.counters[3] = 20u;
#endif

  /* 4. Flush session to AIPGO001 profile file and verify idempotency. */
  assert(air_pgo_session_flush(&sess, prof_path, &fstats));
  assert(fstats.executed_fns == 1u && fstats.total_fns == 2u &&
         fstats.run_execs == 60u);
  assert(!air_pgo_session_flush(&sess, prof_path, &fstats));

  /* 5. Load into a fresh Phase-3 AirPgoSession, attach hints, verify stats. */
  AirPgoSession use_sess;
  air_pgo_session_init(&use_sess, NULL, 1024u);
  assert(air_pgo_session_set_use_path(&use_sess, prof_path));
  assert(air_pgo_session_use_profile(&use_sess) != NULL);

  AirFunction f_use;
  build_branch_fn(&f_use);
  AirPgoHints hints = {0};
  assert(air_pgo_session_attach(&use_sess, &f_use, "hot_branch", &hints));
  assert(hints.nb == 4u && hints.block_counts[0] == 20u);
  assert(hints.branch_prob[0] > 62000u); /* 19/20 = 95% */
  assert(f_use.block_counts == hints.block_counts);
  assert(f_use.branch_prob == hints.branch_prob);
  f_use.block_counts = NULL;
  f_use.branch_prob = NULL;
  air_pgo_hints_free(&hints);

  AirFunction f_cold;
  build_branch_fn(&f_cold);
  f_cold.nb = 2; /* match cold_fn's 2 blocks */
  AirPgoHints cold_hints = {0};
  assert(!air_pgo_session_attach(&use_sess, &f_cold, "cold_fn", &cold_hints));
  assert(!air_pgo_session_attach(&use_sess, &f_use, "missing_fn", &cold_hints));

  AirPgoUseStats ustats = {0};
  air_pgo_session_use_stats(&use_sess, &ustats);
  assert(ustats.matched == 1u && ustats.hot == 1u && ustats.cold == 0u &&
         ustats.missed == 2u && ustats.total_execs == 60u);

  /* Verify cold counter increment path via a 0-count profile entry. */
  AirPgoProfile *uprof = air_pgo_session_use_profile(&use_sess);
  assert(uprof != NULL);
  const uint64_t zero_cnt[4] = {0, 0, 0, 0};
  assert(air_pgo_profile_add_ex(
      uprof, "cold_branch", air_pgo_fn_fingerprint(&f_use, "cold_branch", 0),
      zero_cnt, 4u, NULL));
  assert(air_pgo_session_attach(&use_sess, &f_use, "cold_branch", &hints));
  assert(hints.block_counts[0] == 0u);
  f_use.block_counts = NULL;
  f_use.branch_prob = NULL;
  air_pgo_hints_free(&hints);
  air_pgo_session_use_stats(&use_sess, &ustats);
  assert(ustats.matched == 2u && ustats.hot == 1u && ustats.cold == 1u &&
         ustats.missed == 2u);

  f_cold.nb = 4;
  free_fn(&f_cold);
  free_fn(&f_use);
  air_pgo_session_free(&use_sess);
  free(alloc.last);
  free(alloc.reg);
  free(alloc.spill);
  free(alloc.var_reg);
  free(alloc.var_slot);
  air_optimizer_scratch_dispose(&scratch);
  free_fn(&f_hot);
  air_pgo_session_free(&sess);
  remove(prof_path);
}

/* Quiescent plain-owner counters and atomic-owner counters exercise the
 * small and grown snapshot buffers, without relying on concurrent timing. */
static void test_pgo_session_snapshot_counts(void) {
  enum { SMALL = 2, LARGE = 65, TOTAL = SMALL + LARGE + 1 };
  char path[256], lock_path[288];
#if defined(__linux__)
  snprintf(path, sizeof path, "/tmp/test_air_pgo_snapshot_%lu.aipgo",
           (unsigned long)getpid());
#else
  snprintf(path, sizeof path, "test_air_pgo_snapshot.aipgo");
#endif
  snprintf(lock_path, sizeof lock_path, "%s.lock", path);
  remove(path);
  remove(lock_path);

  _Alignas(8) uint64_t counters[TOTAL] = {3, 5};
  AirPgoSession sess;
  air_pgo_session_init(&sess, counters, TOTAL);
  const uint64_t build_id = air_pgo_build_id(0x3003u);
  air_pgo_session_set_build_id(&sess, build_id);
  uint32_t base;
  assert(air_pgo_map_alloc(&sess.map, "solo", SMALL, 11u, &base) && !base);
  assert(air_pgo_map_alloc(&sess.map, "shared", LARGE, 12u, &base) && base == SMALL);
  assert(air_pgo_map_alloc(&sess.map, "cold_tail", 1u, 13u, &base) && base == TOTAL - 1);
  for (unsigned k = 0; k < LARGE; k++) {
    __atomic_fetch_add(&counters[SMALL + k], k + 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&counters[SMALL + k], k + 1u, __ATOMIC_RELAXED);
  }

  AirPgoFlushStats stats = {0};
  assert(air_pgo_session_flush(&sess, path, &stats));
  assert(stats.total_fns == 3 && stats.executed_fns == 2);
  assert(stats.run_execs == UINT64_C(8) + LARGE * (LARGE + 1u));
  assert(!air_pgo_session_flush(&sess, path, NULL));

  AirPgoProfile loaded;
  air_pgo_profile_init(&loaded);
  assert(air_pgo_profile_load(&loaded, path));
  assert(air_pgo_profile_get_build_id(&loaded) == build_id);
  assert(loaded.total_execs == stats.run_execs);
  uint64_t observed[LARGE];
  assert(air_pgo_profile_find_ex(&loaded, "solo", 11u, SMALL, observed, NULL, NULL));
  assert(observed[0] == 3 && observed[1] == 5);
  assert(air_pgo_profile_find_ex(&loaded, "shared", 12u, LARGE, observed, NULL, NULL));
  for (unsigned k = 0; k < LARGE; k++) assert(observed[k] == 2u * (k + 1u));
  assert(air_pgo_profile_find_ex(&loaded, "cold_tail", 13u, 1u, observed, NULL, NULL));
  assert(observed[0] == 0);
  air_pgo_profile_free(&loaded);
  air_pgo_session_free(&sess);
  remove(path);
  remove(lock_path);
}

int main(void) {
  test_pgo_map_serialize_roundtrip();
  test_pgo_map_interleaved_rollback();
  test_instrument_fn_guards_and_roundtrip();
  test_pgo_session_snapshot_counts();
  return 0;
}
