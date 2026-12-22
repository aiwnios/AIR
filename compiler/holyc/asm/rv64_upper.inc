/* Only resolved literal U-fields are shared. Guest label arithmetic remains
 * in AsmRISCV.HC and is deliberately not treated as a PC-relative pair. */
#include "../../include/air/rv64_asm_upper.h"

static int64_t STK_AsmRvUpper(int64_t *a) {
  /* opcode, destination, unsigned field, result[2] */
  int64_t *result=(int64_t *)(uintptr_t)a[3];
  AirRv64Upper enc;
  if (!result || (a[0]!=AIR_RV64_UPPER_AUIPC && a[0]!=AIR_RV64_UPPER_LUI) ||
      a[1]<0 || a[1]>31 ||
      !air_rv64_upper_emit((AirRv64UpperOpcode)a[0],(unsigned)a[1],a[2],&enc))
    return 0;
  result[0]=enc.word;
  result[1]=enc.size;
  return 1;
}
