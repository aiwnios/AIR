/* air_valid must reject effect-only values as operands and block results.
 *
 * NOP, VSET and STORE define no SSA result. The scalar interpreters and
 * AIRBC already reject them in operand position; the shared validator and
 * the text front end used to accept them, after which x64 emitted reads of a
 * register the value never defined (e.g. `ret` of a NOP returned an arbitrary
 * register). Each `rejects` case below failed before the validator fix.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_ir.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void rejects(const char *text, const char *what) {
  AirTextError error = {0};
  AirTextProgram *p = air_text_parse(text, strlen(text), &error);
  if (p) {
    fprintf(stderr, "unexpectedly accepted: %s\n", what);
    air_text_free(p);
  }
  assert(!p);
}

static void accepts(const char *text, const char *what) {
  AirTextError error = {0};
  AirTextProgram *p = air_text_parse(text, strlen(text), &error);
  if (!p)
    fprintf(stderr, "unexpectedly rejected: %s (line %u: %s)\n", what,
            error.line, error.message ? error.message : "");
  assert(p && !error.message);
  assert(air_valid(air_text_function(p)));
  air_text_free(p);
}

/* Both default scalar dispatch and specialized opcode cases retain their
 * shared descriptor, operand and mode checks. */
static void test_dispatched_value_constraints(void) {
  AirValue v[] = {{.op = AIR_IMM, .type = AIR_U64},
                  {.op = AIR_IMM, .type = AIR_U64},
                  {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 1}};
  AirBlock b[] = {{.start = 0, .end = 3, .exit = AIR_RET, .result = 2}};
  AirFunction f = {AIR_LITERAL(v, b)};
  assert(air_valid(&f));
  v[2].a = 3; assert(!air_valid(&f)); v[2].a = 0;
  v[2].flags = UINT8_MAX; assert(!air_valid(&f)); v[2].flags = 0;
  v[2] = (AirValue){.op = AIR_ZEXT, .type = AIR_U64, .a = 0, .aux = 4};
  assert(air_valid(&f)); v[2].aux = 8; assert(!air_valid(&f));
  v[2] = (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8};
  assert(air_valid(&f)); v[2].aux = 128 | 8; assert(!air_valid(&f));
  v[2] = (AirValue){.op = AIR_WORD_BUILTIN, .type = AIR_U64, .a = 0, .aux = air_word_builtin_mode(AIR_WORD_OP_ROR,4,99)};
  assert(!air_valid(&f));
  v[2] = (AirValue){.op = AIR_RAW_ASM, .type = AIR_U64, .aux = 0};
  assert(!air_valid(&f));
}

int main(void) {
  test_dispatched_value_constraints();
  /* Effect-only values as ordinary operands. */
  rejects("air 3\nfn f i64\nblock 0\n0 = imm i64 0 0 0 0 0\n"
          "1 = nop i64 0 0 0 0 0\n2 = add i64 1 0 0 0 0\nret 2\n",
          "nop as add operand");
  rejects("air 3\nfn f i64\nblock 0\n0 = imm i64 0 0 0 0 0\n"
          "1 = store i64 0 0 0 8 0\n2 = add i64 1 0 0 0 0\nret 2\n",
          "store as add operand");
  rejects("air 3\nfn f i64\nslot i64\nblock 0\n0 = imm i64 0 0 0 0 0\n"
          "1 = vset i64 0 0 0 0 0\n2 = add i64 1 0 0 0 0\nret 2\n",
          "vset as add operand");

  /* Effect-only values as block results (the original x64 repro). */
  rejects("air 3\nfn f i64\nblock 0\n0 = imm i64 0 0 0 0 0\n"
          "1 = nop i64 0 0 0 0 0\nret 1\n", "nop as ret result");
  rejects("air 3\nfn f i64\nblock 0\n0 = imm i64 0 0 0 0 0\n"
          "1 = store i64 0 0 0 8 0\nret 1\n", "store as ret result");
  rejects("air 3\nfn f i64\nslot i64\nblock 0\n0 = imm i64 0 0 0 0 0\n"
          "1 = vset i64 0 0 0 0 0\nret 1\n", "vset as ret result");

  /* Effect-only values in call metadata: argument, callee and vararg count. */
  rejects("air 3\nfn f i64\ncallarg 1 0\n"
          "call 0 1 0 0 1 0 0 0 0 0\nblock 0\n0 = imm u64 0 0 0 0 0\n"
          "1 = store u64 0 0 0 8 0\n2 = call u64 0 0 0 0 0\nret 0\n",
          "store as call argument");
  rejects("air 3\nfn f i64\n"
          "call 0 0 0 0 0 0 0 -1 0 0\nblock 0\n0 = imm u64 0 0 0 0 0\n"
          "1 = store u64 0 0 0 8 0\n2 = call u64 1 0 0 0 0\nret 0\n",
          "store as call callee");
  rejects("air 3\nfn f i64\n"
          "call 0 0 0 0 0 1 0 -1 0 1\nblock 0\n0 = imm u64 0 0 0 0 0\n"
          "1 = store u64 0 0 0 8 0\n2 = call u64 0 0 0 0 0\nret 0\n",
          "store as vararg count");

  /* Well-formed uses of the same records stay accepted. */
  accepts("air 3\nfn f i64\nblock 0\n0 = imm i64 0 0 0 0 7\n"
          "1 = imm i64 0 0 0 0 5\n2 = add i64 0 1 0 0 0\nret 2\n",
          "plain add");
  accepts("air 3\nfn f i64\nblock 0\n0 = imm u64 0 0 0 0 0\n"
          "1 = imm u64 0 0 0 0 42\n2 = store u64 0 1 0 8 0\n"
          "3 = load u64 0 0 0 8 0\nret 3\n", "store then load");
  accepts("air 3\nfn f i64\nslot i64\nblock 0\n0 = imm i64 0 0 0 0 9\n"
          "1 = vset i64 0 0 0 0 0\n2 = vget i64 0 0 0 0 0\nret 2\n",
          "vset then vget");
  accepts("air 3\nfn f i64\ncallarg 1 0\n"
          "call 0 1 0 0 1 0 0 0 0 0\nblock 0\n0 = imm u64 0 0 0 0 0\n"
          "1 = imm u64 0 0 0 0 0\n2 = call u64 0 0 0 0 0\nret 0\n",
          "call with an immediate argument");
  puts("air_valid_results: ok");
  return 0;
}
