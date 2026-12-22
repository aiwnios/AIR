/* RV64-only host bridge for normalized GPR loads and stores. */
#include "../../include/air/rv64_asm_memory.h"

static int64_t STK_AsmRvMem(int64_t *a) {
  /* kind, f3, source/destination, base, displacement, symbolic, result[3] */
  int64_t *result=(int64_t *)(uintptr_t)a[6];
  if (!result || a[0]<AIR_RV64_MEM_I12 || a[0]>AIR_RV64_MEM_S12 ||
      a[1]<0 || a[1]>7 || a[2]<0 || a[2]>31 || a[3]<0 || a[3]>31)
    return AIR_RV64_MEM_INVALID;
  AirRv64AsmMem enc;
  bool symbolic=a[5]!=0;
  AirRv64AsmMemStatus status=air_rv64_mem_emit((AirRv64AsmMemKind)a[0],
    (unsigned)a[1],(unsigned)a[2],(unsigned)a[3],symbolic?0:a[4],symbolic,&enc);
  if (status==AIR_RV64_MEM_OK) {
    result[0]=enc.word;
    result[1]=enc.size;
    result[2]=enc.fixup;
  }
  return status;
}

static int64_t STK_AsmRvMemFixup(int64_t *a) {
  /* base-displacement fixup, not PC-relative placement */
  if (!a[0] || a[1]!=AIR_RV64_ASM_MEM_SIZE ||
      a[2]<AIR_RV64_MEM_I12 || a[2]>AIR_RV64_MEM_S12)
    return AIR_RV64_MEM_INVALID;
  uint8_t *bytes=(uint8_t *)(uintptr_t)a[0];
  uint32_t word=(uint32_t)bytes[0] | (uint32_t)bytes[1]<<8 |
                (uint32_t)bytes[2]<<16 | (uint32_t)bytes[3]<<24;
  AirRv64AsmMemStatus status=air_rv64_mem_fixup(word,(unsigned)a[1],(AirRv64AsmMemKind)a[2],
                                               a[3],&word);
  if (status==AIR_RV64_MEM_OK)
    for (unsigned i=0;i<AIR_RV64_ASM_MEM_SIZE;i++) bytes[i]=(uint8_t)(word>>(8*i));
  return status;
}
