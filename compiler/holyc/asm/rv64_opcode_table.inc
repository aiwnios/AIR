/* RV64 host registration adapter; the guest still owns dialect/hash-table
 * policy. A disabled or empty table takes the guest's legacy table path. */
#include "../../include/air/rv64_opcode_table.h"

static int64_t STK_AsmRvOpcodeRow(int64_t *a) {
  int64_t *result=(int64_t *)(uintptr_t)a[1];
  if (!result || a[0]<0 || (uint64_t)a[0]>UINT32_MAX) return 0;
  const char *opt=getenv("AIR_RV64_GENERATED_OPCODES");
  if (opt && !strcmp(opt,"0")) return 0;
  const AirRv64OpcodeRow *row=air_rv64_opcode_row((unsigned)a[0]);
  if (!row) return 0;
  result[0]=(int64_t)(uintptr_t)row->name;
  result[1]=row->shape;
  result[2]=row->match&127u;
  /* Keep the same four-word ABI and existing layouts. The new two-operand
   * D shape packs fixed rs2 above f3/f7, where existing shapes are zero. */
  result[3]=((row->match>>12)&7u) | ((row->match>>25)&127u)<<3;
  if (row->shape==AIR_RV64_TABLE_FP_D2)
    result[3]|=((row->match>>20)&31u)<<10;
  return 1;
}
