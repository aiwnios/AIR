/* Compile AArch64 AIR on any host; on Linux/AArch64 also execute each shape. */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <string.h>
#if defined(__aarch64__) && defined(__linux__)
#include <sys/mman.h>
#endif

enum Shape { NORMAL, SHARED_ADDR, SHARED_SHIFT, SHARED_EXT, WRONG_SHIFT, STORE_ADDR, EARLIER_USE, CALL_USE };
#if defined(__aarch64__) && defined(__linux__)
static uint64_t observed;
static uint64_t observe(uint64_t value) { observed = value; return 0; }
#endif

static void check(unsigned size, unsigned ext, unsigned store, unsigned sign,
                  unsigned commute, enum Shape shape) {
  unsigned width = 1u << size, shift = shape == WRONG_SHIFT ? (size + 1) & 3 : size;
  AirValue v[16] = {{.op=AIR_ARG}, {.op=AIR_ARG,.imm=1}, {.op=AIR_ARG,.imm=2}};
  unsigned n = 3, ix = 1, scaled, addr, result, mem;
  if (shape == CALL_USE) v[n++] = (AirValue){.op=AIR_ARG,.imm=3};
  if (ext) { v[n] = (AirValue){.op=ext == 2 ? AIR_SEXT : AIR_ZEXT,.a=ix,.aux=4}; ix = n++; }
  scaled = ix;
  if (shift) {
    v[n++] = (AirValue){.op=AIR_IMM,.imm=shift};
    v[n] = (AirValue){.op=AIR_SHL,.a=ix,.b=n-1}; scaled = n++;
  }
  v[n] = (AirValue){.op=AIR_ADD,.a=commute ? scaled : 0,.b=commute ? 0 : scaled};
  addr = n++;
  if (shape == EARLIER_USE) v[n++] = (AirValue){.op=AIR_LOAD,.a=addr,.aux=1};
  if (shape == CALL_USE) v[n++] = (AirValue){.op=AIR_CALL,.a=3};
  mem = n;
  v[n++] = (AirValue){.op=store ? AIR_STORE : AIR_LOAD,.a=addr,
                      .b=shape == STORE_ADDR ? addr : 2,.aux=width | (sign ? 16 : 0)};
  result = shape == SHARED_ADDR ? addr : shape == SHARED_SHIFT ? scaled :
           shape == SHARED_EXT ? ix : store ? 2 : mem;
  AirBlock b = {.end=n,.exit=AIR_RET,.result=result};
  uint8_t abi[4] = {0};
  AirFunction f = {.v=v,.nv=n,.block=&b,.nb=1,.argc=3,.param_f64=abi};
  AirCall call = {.nargs=1};
  AirCallArg arg = {.val=addr};
  if (shape == CALL_USE) {
    f.argc=4; f.calls=&call; f.ncalls=1; f.call_args=&arg; f.ncall_args=1;
  }
  AirMachineCode c = {0};
  assert(air_compile(AIR_TARGET_AARCH64,&f,&c));
  int eligible = shape != SHARED_ADDR && shape != STORE_ADDR && shape != EARLIER_USE && shape != CALL_USE;
  int fold_shift = eligible && shift && shift == size && shape != SHARED_SHIFT;
  int fold_ext = eligible && ext && (!shift || fold_shift) && shape != SHARED_EXT;
  unsigned index_count = 0;
  for (size_t i = 0; i + 4 <= c.size; i += 4) {
    unsigned char *p = c.bytes + i;
    uint32_t w = (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
    if ((w & 0x3f200c00) != 0x38200800) continue;
    assert((w >> 30) == size && ((w >> 12) & 1) == (unsigned)fold_shift);
    assert(((w >> 22) & 3) == (store ? 0 : sign && size < 3 ? 2 : 1));
    assert(((w >> 13) & 7) == (fold_ext ? (ext == 2 ? 6 : 2) : 3));
    index_count++;
  }
  assert(index_count == (unsigned)eligible);
#if defined(__aarch64__) && defined(__linux__)
  void *p = mmap(NULL,c.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p != MAP_FAILED);
  memcpy(p,c.bytes,c.size);
  assert(!mprotect(p,c.size,PROT_READ|PROT_EXEC));
  __builtin___clear_cache(p,(char *)p + c.size);
  uint64_t (*fn)(uint64_t,uint64_t,uint64_t,uint64_t) = p;
  uint64_t raw = UINT64_C(0xe83fac6380000001);
  for (unsigned j = 0; j < 256; j++) {
    unsigned char buf[32], expected[32];
    for (unsigned k = 0; k < sizeof buf; k++) buf[k] = (unsigned char)(k * 19 + j);
    memcpy(expected,buf,sizeof buf);
    unsigned offset = j % 17;
    uint64_t val = raw ^ UINT64_C(0x5ba1447be0879f50);
    uint64_t index = ext == 1 ? (uint32_t)raw : ext == 2 ? (uint64_t)(int64_t)(int32_t)raw : raw;
    uint64_t delta = index << shift, target = (uintptr_t)(buf + offset), got = 0;
    uint64_t stored = shape == STORE_ADDR ? target : val;
    if (store) memcpy(expected+offset,&stored,width);
    else {
      memcpy(&got,buf+offset,width);
      if (sign && width < 8 && (got & (UINT64_C(1) << (width*8-1)))) got |= UINT64_MAX << (width*8);
    }
    uint64_t want = shape == SHARED_ADDR ? target : shape == SHARED_SHIFT ? delta :
                    shape == SHARED_EXT ? index : store ? val : got;
    observed = 0;
    assert(fn(target-delta,raw,val,(uintptr_t)&observe) == want);
    if (shape == CALL_USE) assert(observed == target);
    assert(!memcmp(expected,buf,sizeof buf));
    raw = raw * UINT64_C(6364136223846793005) + 1;
  }
  assert(!munmap(p,c.size));
#endif
  air_machine_code_dispose(&c);
}

int main(void) {
  for (unsigned sz=0; sz<4; sz++) for (unsigned ext=0; ext<3; ext++)
    for (unsigned mode=0; mode<3; mode++) for (unsigned rev=0; rev<2; rev++)
      check(sz,ext,mode==2,mode==1,rev,NORMAL);
  check(2,2,0,1,1,SHARED_ADDR);
  check(2,2,1,0,0,SHARED_SHIFT);
  check(2,2,0,0,1,SHARED_EXT);
  check(2,1,1,0,0,WRONG_SHIFT);
  check(3,2,1,0,0,STORE_ADDR);
  check(2,1,1,0,0,EARLIER_USE);
  check(2,1,0,1,0,CALL_USE);
  return 0;
}
