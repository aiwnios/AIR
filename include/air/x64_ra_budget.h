/* Admission, not a legality check. Budget the live-name bit matrices together
 * with the linear scratch instead of capping blocks, values and names
 * independently. A thin function can afford more blocks than a dense one.
 * The constants account for working-set shape, not estimated machine spills. */
#pragma once
#include "ir.h"
static inline int x64ra_fits_shape(unsigned nv,unsigned nb,unsigned names,int lowered) {
  if(!nv||!nb||nv>AIR_MAX_VALUES||nb>AIR_MAX_BLOCKS||names>AIR_MAX_VALUES)return 0;
  uint64_t words=(names+UINT64_C(63))/64, matrix=(uint64_t)nb*words;
  uint64_t linear=(uint64_t)nv*32+(uint64_t)nb*64+(uint64_t)names*16;
  /* Retain the old pre-schedule envelope's combined worst case (64k
   * values, 4k blocks/names). Lowering can duplicate edges and values;
   * only mutable names, not synthetic SSA homes, need dense liveness. */
  return linear+matrix*(lowered?32u:24u) <= (lowered?UINT64_C(48):UINT64_C(9))*1024*1024;
}
