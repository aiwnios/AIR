#undef NDEBUG
/* Synthetic .eh_frame tests for the airdb CFI unwinder: register+offset CFA,
 * DW_CFA_def_cfa_expression, DW_CFA_expression, DW_CFA_val_expression and the
 * explicit failure diagnostics for unsupported expressions / missing FDEs. */
#include "dwarf_unwind.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { SEC_ADDR = 0x1000, FDE_PC = 0x2000, FDE_RANGE = 0x100, PROBE_PC = 0x2010,
       STACK_BASE = 0x300000 };

typedef struct {
  uint8_t bytes[512];
  size_t len;
} Buf;

static void put8(Buf *b, uint8_t v) { b->bytes[b->len++] = v; }
static void put32(Buf *b, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) put8(b, (uint8_t)(v >> (i * 8)));
}
static void put_uleb(Buf *b, uint64_t v) {
  do {
    uint8_t byte = (uint8_t)(v & 0x7f);
    v >>= 7;
    put8(b, (uint8_t)(byte | (v ? 0x80 : 0)));
  } while (v);
}
static void put_sleb(Buf *b, int64_t v) {
  int more = 1;
  while (more) {
    uint8_t byte = (uint8_t)(v & 0x7f);
    v >>= 7;
    more = !((v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40)));
    put8(b, (uint8_t)(byte | (more ? 0x80 : 0)));
  }
}

/* CIE with initial rules CFA=rsp+8, rip saved at CFA-8; FDE instructions are
 * appended by the caller.  The FDE covers [FDE_PC, FDE_PC+FDE_RANGE). */
static void build_eh_frame(Buf *b, const uint8_t *fde_insns, size_t fde_len) {
  b->len = 0;
  /* --- CIE --- */
  size_t length_field = b->len;
  put32(b, 0); /* patched below */
  size_t cie_body = b->len;
  put32(b, 0); /* CIE id */
  put8(b, 1);  /* version */
  put8(b, 'z'); put8(b, 'R'); put8(b, 0);
  put_uleb(b, 1);   /* code alignment */
  put_sleb(b, -8);  /* data alignment */
  put8(b, 16);      /* return address register */
  put_uleb(b, 1);   /* augmentation data length */
  put8(b, 0x1b);    /* DW_EH_PE_pcrel | sdata4 */
  put8(b, 0x0c); put_uleb(b, 7); put_uleb(b, 8); /* def_cfa rsp, 8 */
  put8(b, 0x90); put_uleb(b, 1);                 /* offset rip, 1*data_align */
  size_t cie_end = b->len;
  uint32_t cie_len = (uint32_t)(cie_end - cie_body);
  for (unsigned i = 0; i < 4; ++i) b->bytes[length_field + i] = (uint8_t)(cie_len >> (i * 8));

  /* --- FDE --- */
  size_t fde_len_field = b->len;
  put32(b, 0);
  size_t fde_body = b->len;
  put32(b, (uint32_t)(fde_body - 0)); /* distance back to the CIE start */
  /* initial_location: pcrel sdata4 from the field's own runtime address. */
  size_t loc_field = b->len;
  put32(b, 0); /* patched below */
  put32(b, FDE_RANGE);
  put_uleb(b, 0); /* augmentation data length */
  for (size_t i = 0; i < fde_len; ++i) put8(b, fde_insns[i]);
  size_t fde_end = b->len;
  uint32_t len = (uint32_t)(fde_end - fde_body);
  for (unsigned i = 0; i < 4; ++i) b->bytes[fde_len_field + i] = (uint8_t)(len >> (i * 8));
  uint32_t pcrel = (uint32_t)(FDE_PC - (SEC_ADDR + loc_field));
  for (unsigned i = 0; i < 4; ++i) b->bytes[loc_field + i] = (uint8_t)(pcrel >> (i * 8));
}

/* CIE augmentation "z" without "R": the FDE still carries z augmentation
 * data, which must be skipped even though fde_encoding defaults to absptr. */
static void build_eh_frame_z_only(Buf *b, const uint8_t *fde_aug, size_t aug_len) {
  b->len = 0;
  size_t length_field = b->len;
  put32(b, 0);
  size_t cie_body = b->len;
  put32(b, 0);      /* CIE id */
  put8(b, 1);       /* version */
  put8(b, 'z'); put8(b, 0);
  put_uleb(b, 1);   /* code alignment */
  put_sleb(b, -8);  /* data alignment */
  put8(b, 16);      /* return address register */
  put_uleb(b, 0);   /* CIE augmentation data length */
  put8(b, 0x0c); put_uleb(b, 7); put_uleb(b, 8); /* def_cfa rsp, 8 */
  put8(b, 0x90); put_uleb(b, 1);                 /* offset rip, 1*data_align */
  size_t cie_end = b->len;
  uint32_t cie_len = (uint32_t)(cie_end - cie_body);
  for (unsigned i = 0; i < 4; ++i) b->bytes[length_field + i] = (uint8_t)(cie_len >> (i * 8));

  size_t fde_len_field = b->len;
  put32(b, 0);
  size_t fde_body = b->len;
  put32(b, (uint32_t)fde_body);
  put8(b, 0); /* absptr initial location is 8 bytes; build it from FDE_PC */
  for (unsigned i = 1; i < 8; ++i) put8(b, (uint8_t)((uint64_t)FDE_PC >> (i * 8)));
  put32(b, FDE_RANGE);
  put32(b, 0);
  put_uleb(b, aug_len);
  for (size_t i = 0; i < aug_len; ++i) put8(b, fde_aug[i]);
  size_t fde_end = b->len;
  uint32_t len = (uint32_t)(fde_end - fde_body);
  for (unsigned i = 0; i < 4; ++i) b->bytes[fde_len_field + i] = (uint8_t)(len >> (i * 8));
}

typedef struct {
  uint8_t mem[4096];
} Stack;

static int stack_read(void *ctx, uint64_t addr, void *out, size_t len) {
  Stack *stack = ctx;
  if (addr < STACK_BASE || addr + len > STACK_BASE + sizeof stack->mem) return 0;
  memcpy(out, stack->mem + (addr - STACK_BASE), len);
  return 1;
}

static void store_word(Stack *stack, uint64_t addr, uint64_t value) {
  assert(addr >= STACK_BASE && addr + 8 <= STACK_BASE + sizeof stack->mem);
  memcpy(stack->mem + (addr - STACK_BASE), &value, 8);
}

static AirdbRegisters entry_regs(void) {
  return (AirdbRegisters){.rip = PROBE_PC, .rsp = STACK_BASE};
}

static void expect_unwind(const uint8_t *insns, size_t len, Stack *stack,
                          uint64_t want_cfa, uint64_t want_rip) {
  Buf b;
  build_eh_frame(&b, insns, len);
  AirdbCfi *cfi = airdb_cfi_open(b.bytes, b.len, SEC_ADDR, 0);
  assert(cfi);
  AirdbRegisters regs = entry_regs(), caller = {0};
  uint64_t cfa = 0;
  int ok = airdb_cfi_unwind(cfi, regs.rip, &regs, stack_read, stack, &cfa, &caller);
  static unsigned case_no;
  ++case_no;
  if (!ok) fprintf(stderr, "case %u: unwind failed: %s\n", case_no, airdb_cfi_error(cfi) ? airdb_cfi_error(cfi) : "?");
  assert(ok);
  assert(cfa == want_cfa);
  assert(caller.rip == want_rip);
  assert(caller.rsp == want_cfa);
  airdb_cfi_close(cfi);
}

static void expect_cfa_expression(const uint8_t *insns, size_t len, Stack *stack,
                                  uint64_t want_cfa) {
  Buf b;
  build_eh_frame(&b, insns, len);
  AirdbCfi *cfi = airdb_cfi_open(b.bytes, b.len, SEC_ADDR, 0);
  assert(cfi);
  AirdbRegisters regs = entry_regs();
  uint64_t cfa = 0;
  assert(airdb_cfi_cfa(cfi, regs.rip, &regs, &cfa));
  assert(cfa == want_cfa);
  airdb_cfi_close(cfi);
}

static void expect_failure(const uint8_t *insns, size_t len, const char *reason) {
  Buf b;
  build_eh_frame(&b, insns, len);
  AirdbCfi *cfi = airdb_cfi_open(b.bytes, b.len, SEC_ADDR, 0);
  assert(cfi);
  AirdbRegisters regs = entry_regs(), caller = {0};
  uint64_t cfa = 0;
  Stack stack = {{0}};
  assert(!airdb_cfi_unwind(cfi, regs.rip, &regs, stack_read, &stack, &cfa, &caller));
  const char *error = airdb_cfi_error(cfi);
  assert(error && strstr(error, reason));
  airdb_cfi_close(cfi);
}

int main(void) {
  Stack stack = {{0}};
  store_word(&stack, STACK_BASE, 0x1111111111111111); /* CFA-8 for rsp+8 */

  /* Baseline: CFA = rsp+8 from the CIE, return address at CFA-8. */
  expect_unwind(NULL, 0, &stack, STACK_BASE + 8, 0x1111111111111111);

  /* DW_CFA_def_cfa_expression: CFA = rsp + 16 (breg7, plus_uconst). */
  static const uint8_t cfa_expr[] = {
    0x0f, 2, 0x77, 16, /* def_cfa_expression: breg7 +16 */
  };
  store_word(&stack, STACK_BASE + 8, 0x2222222222222222);
  expect_cfa_expression(cfa_expr, sizeof cfa_expr, &stack, STACK_BASE + 16);
  expect_unwind(cfa_expr, sizeof cfa_expr, &stack, STACK_BASE + 16, 0x2222222222222222);

  /* DW_CFA_expression for the return address: the expression yields the
   * address where rip is saved (rsp + 24). */
  static const uint8_t reg_expr[] = {
    0x10, 16, 2, 0x77, 24, /* expression rip: breg7 +24 */
  };
  store_word(&stack, STACK_BASE + 24, 0x3333333333333333);
  expect_unwind(reg_expr, sizeof reg_expr, &stack, STACK_BASE + 8, 0x3333333333333333);

  /* DW_CFA_val_expression: the expression is the value itself. */
  static const uint8_t val_expr[] = {
    0x16, 16, 9, 0x0e, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
    /* val_expression rip: const8u 0x1122334455667788 */
  };
  expect_unwind(val_expr, sizeof val_expr, &stack, STACK_BASE + 8, 0x1122334455667788);

  /* Unsupported expression (deref needs inferior memory) is an explicit
   * diagnostic, not a silently wrong frame. */
  static const uint8_t deref_expr[] = {
    0x0f, 3, 0x77, 8, 0x06, /* def_cfa_expression: rsp+8 then deref */
  };
  expect_failure(deref_expr, sizeof deref_expr, "def_cfa_expression");

  /* 'z' CIE without 'R': FDE augmentation data must still be skipped. The
   * data is a valid CFI sequence (def_cfa_expression breg7-64 + nops); if it
   * is executed the CFA becomes rsp-64 instead of the CIE's rsp+8. */
  {
    const uint8_t fde_aug[] = {0x02, 0x77, 0x40, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    Buf b;
    build_eh_frame_z_only(&b, fde_aug, sizeof fde_aug);
    AirdbCfi *cfi = airdb_cfi_open(b.bytes, b.len, SEC_ADDR, 0);
    assert(cfi);
    AirdbRegisters regs = entry_regs();
    uint64_t cfa = 0;
    assert(airdb_cfi_cfa(cfi, regs.rip, &regs, &cfa));
    assert(cfa == STACK_BASE + 8);
    airdb_cfi_close(cfi);
  }

  /* No FDE for the PC. */
  {
    Buf b;
    build_eh_frame(&b, NULL, 0);
    AirdbCfi *cfi = airdb_cfi_open(b.bytes, b.len, SEC_ADDR, 0);
    assert(cfi);
    AirdbRegisters regs = entry_regs(), caller;
    uint64_t cfa = 0;
    assert(!airdb_cfi_unwind(cfi, 0x999999, &regs, stack_read, &stack, &cfa, &caller));
    const char *error = airdb_cfi_error(cfi);
    assert(error && strstr(error, "no CFI entry"));
    airdb_cfi_close(cfi);
  }
  puts("AIRDB_CFI_PASS: CFA expressions, register expressions, explicit failures");
  return 0;
}
