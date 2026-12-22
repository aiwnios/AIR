/* RV64-only host bridge. HolyC owns parsing and symbol resolution; the
 * normalized storage contract is also the standalone RV64 assembler's. */
#include "../../include/air/rv64_asm_control.h"

static int64_t STK_AsmRvControl(int64_t *a) {
  /* kind, f3, rs1/rd, rs2, displacement, symbolic, result[3] */
  int64_t *result=(int64_t *)(uintptr_t)a[6];
  if (!result || a[0]<AIR_RV64_CONTROL_BRANCH13 || a[0]>AIR_RV64_CONTROL_JAL21 ||
      a[1]<0 || a[1]>7 || a[2]<0 || a[2]>31 || a[3]<0 || a[3]>31)
    return AIR_RV64_CONTROL_INVALID;
  AirRv64Control enc;
  bool symbolic=a[5]!=0;
  AirRv64ControlStatus status=air_rv64_control_emit((AirRv64ControlKind)a[0],
    (unsigned)a[1],(unsigned)a[2],(unsigned)a[3],symbolic?0:a[4],symbolic,&enc);
  if (status==AIR_RV64_CONTROL_OK) {
    result[0]=enc.word;
    result[1]=enc.size;
    result[2]=enc.fixup;
  }
  return status;
}

static int64_t STK_AsmRvControlFixup(int64_t *a) {
  /* instruction address, exact emitted size, typed fixup, resolved address */
  if (!a[0] || a[1]!=AIR_RV64_CONTROL_SIZE ||
      a[2]<AIR_RV64_CONTROL_BRANCH13 || a[2]>AIR_RV64_CONTROL_JAL21)
    return AIR_RV64_CONTROL_INVALID;
  uint8_t *bytes=(uint8_t *)(uintptr_t)a[0];
  uint64_t pc=(uintptr_t)bytes, target=(uint64_t)a[3];
  uint64_t distance=target>=pc?target-pc:pc-target;
  if (distance>INT64_MAX) return AIR_RV64_CONTROL_RANGE;
  int64_t delta=target>=pc?(int64_t)distance:-(int64_t)distance;
  return air_rv64_control_fixup(bytes,(unsigned)a[1],(AirRv64ControlKind)a[2],delta);
}
