#include "jit_debug_map.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { \
  if (!(condition)) { \
    fprintf(stderr, "airdb map contract: line %d: %s\n", __LINE__, #condition); \
    exit(1); \
  } \
} while (0)

static AirdbJitMap fixture(void) {
  return (AirdbJitMap){
    .magic=AIRDB_JIT_WIRE_MAGIC,.base=0x1000,.size=24,.count=4,
    .source="/local/Probe.HC",.name="Fixture",
    .rows={{4,30},{9,12},{15,30},{20,1}},
  };
}

static void check_boundaries(void) {
  AirdbJitMap m = fixture();
  CHECK(airdb_jit_map_valid(&m));
  uint64_t pc = 0;
  CHECK(airdb_exact_line(&m,30,&pc) && pc == m.base+4);
  CHECK(airdb_exact_line(&m,1,&pc) && pc == m.base+20);
  CHECK(!airdb_exact_line(&m,29,&pc) && pc == m.base+20);
  CHECK(airdb_pc_line(&m,m.base-1) == 0);
  CHECK(airdb_pc_line(&m,m.base) == 0);
  CHECK(airdb_pc_line(&m,m.base+3) == 0);
  CHECK(airdb_pc_line(&m,m.base+4) == 30);
  CHECK(airdb_pc_line(&m,m.base+8) == 30);
  CHECK(airdb_pc_line(&m,m.base+9) == 12);
  CHECK(airdb_pc_line(&m,m.base+15) == 30);
  CHECK(airdb_pc_line(&m,m.base+23) == 1);
  CHECK(airdb_pc_line(&m,m.base+m.size) == 0);
  m.base = UINT64_MAX - m.size;
  m.rows[0].offset = 0;
  CHECK(airdb_jit_map_valid(&m));
  CHECK(airdb_exact_line(&m,30,&pc) && pc == m.base);
  CHECK(airdb_pc_line(&m,m.base) == 30);
  CHECK(airdb_pc_line(&m,UINT64_MAX) == 0);
}

static void check_rejected_shapes(void) {
  AirdbJitMap m;
#define REJECT(change) do { m = fixture(); change; CHECK(!airdb_jit_map_valid(&m)); } while (0)
  REJECT(++m.magic);
  REJECT(++m.reserved);
  REJECT(m.base = 0);
  REJECT(m.base = UINT64_MAX - m.size + 1);
  REJECT(m.size = 0);
  REJECT(m.size = AIRDB_JIT_CODE_CAP + 1);
  REJECT(m.count = 0);
  REJECT(m.count = AIRDB_JIT_ROW_CAP + 1);
  REJECT(m.source[0] = 0);
  REJECT(m.name[0] = 0);
  REJECT(memset(m.source,'a',sizeof m.source));
  REJECT(memset(m.name,'a',sizeof m.name));
  REJECT(m.rows[0].line = 0);
  REJECT(m.rows[1].offset = m.rows[0].offset);
  REJECT(m.rows[1].offset = m.rows[0].offset - 1);
  REJECT(m.rows[3].offset = m.size);
#undef REJECT
}

static void check_dense_oracle(void) {
  AirdbJitMap m = fixture();
  m.size = AIRDB_JIT_CODE_CAP;
  m.count = AIRDB_JIT_ROW_CAP;
  for (unsigned i = 0; i < m.count; ++i)
    m.rows[i] = (AirdbJitRow){2 * i + (i % 3 != 0), 1 + (i * 13) % 103};
  CHECK(airdb_jit_map_valid(&m));
  unsigned comparisons = 0;
  for (unsigned off = 0; off <= m.size; ++off) {
    uint32_t expected = 0;
    for (unsigned i = 0; i < m.count && off < m.size; ++i)
      if (m.rows[i].offset <= off) expected = m.rows[i].line;
    CHECK(airdb_pc_line(&m,m.base+off) == expected);
    ++comparisons;
  }
  printf("airdb map contract: %u PC queries agree with linear floor oracle\n", comparisons);
}

int main(void) {
  check_boundaries();
  check_rejected_shapes();
  check_dense_oracle();
  return 0;
}
