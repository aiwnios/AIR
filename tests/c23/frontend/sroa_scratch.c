/* Fail each SROA allocation in turn, including block growth after a previous
 * reserve succeeded. The caller must be able to lower the original function. */
#include "cir.h"
#include "air/ir.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)
static unsigned attempts, failure, live;
static void *test_calloc(size_t count, size_t width) {
  if (++attempts == failure) return NULL;
  void *p = calloc(count, width);
  CHECK(p);
  live++;
  return p;
}
static void test_free(void *p) {
  if (p) { CHECK(live); live--; }
  free(p);
}
static void *test_grow(void *p, size_t size) {
  if (++attempts == failure) return NULL;
  return realloc(p, size);
}

/* This fixture only exercises incoming copies. No copy-out CFG query. */
static bool forwarded_type(CirType t) { (void)t; abort(); }
static unsigned cir_block_succs(const CirFn *f, unsigned b, unsigned *out, unsigned cap) {
  (void)f; (void)b; (void)out; (void)cap; abort();
}
#define malloc(n) test_calloc(1, n)
#define calloc test_calloc
#define free test_free
#define realloc test_grow
#include "cir_sroa.inc"
#undef realloc
#undef free
#undef calloc
#undef malloc

static unsigned run(unsigned fail) {
  CirType ptr = {.kind=CIR_PTR, .bits=64, .size=8, .align=8};
  CirType word = {.kind=CIR_INT, .bits=64, .size=8, .align=8, .flags=CIR_UNSIGNED};
  CirType record = {.kind=CIR_AGG, .size=16, .align=8};
  CirInst entry[] = {
    {.op=CIR_PARAM, .id=1, .type=ptr},
    {.op=CIR_LOCAL, .id=2, .type=ptr, .imm=16, .hi=8},
    {.op=CIR_JUMP, .yes=2}
  };
  CirInst body[] = {
    {.op=CIR_COPY, .type=record, .a=2, .b=1},
    {.op=CIR_LOAD, .type=word, .id=3, .a=2},
    {.op=CIR_RETURN, .a=3}
  };
  CirBlock blocks[2] = {{malloc(sizeof entry),3,3}, {malloc(sizeof body),3,3}};
  memcpy(blocks[0].inst, entry, sizeof entry);
  memcpy(blocks[1].inst, body, sizeof body);
  CirFn fn = {.blocks=blocks, .len=2, .next_id=4, .params=&ptr, .nparams=1, .result=word};
  unsigned locals=0, slices=0;
  failure=fail;
  attempts=0;
  bool changed=cir_sroa_function(&fn, false, false, &locals, &slices, NULL);
  CHECK(!live);
  if (fail) {
    CHECK(!changed && !locals && !slices && fn.next_id == 4);
    CHECK(blocks[0].len == 3 && !memcmp(blocks[0].inst, entry, sizeof entry));
    CHECK(blocks[1].len == 3 && !memcmp(blocks[1].inst, body, sizeof body));
  } else {
    CHECK(changed && locals == 1 && slices == 1 && fn.next_id == 6);
    CHECK(blocks[1].len == 4 && blocks[1].inst[0].op == CIR_LOAD);
  }
  free(blocks[0].inst);
  free(blocks[1].inst);
  return attempts;
}

int main(void) {
  unsigned n = run(0);
  CHECK(n >= 7);
  for (unsigned i=1; i<=n; i++) run(i);
  return 0;
}
