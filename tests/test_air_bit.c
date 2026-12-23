#include <assert.h>
#include <stdint.h>

#include "air/cpu.h"
#include "../runtime/bit/bit_impl.h"

int main(void) {
  static const uint64_t fixed[] = {0,1,2,3,7,8,0x8000000000000000ull,
                                 0xffffffffffffffffull,0x00ff00ff00ff00ffull};
  unsigned real = air_cpu_features();
  for (unsigned mode = 0; mode < 2; ++mode) {
    air_cpu_features_override(mode ? real : 0);
    for (unsigned i = 0; i < sizeof fixed / sizeof *fixed; ++i) {
      uint64_t x = fixed[i];
      assert(air_popcount64(x) == air_scalar_popcount64(x));
      assert(air_clz64(x) == air_scalar_clz64(x));
      assert(air_ctz64(x) == air_scalar_ctz64(x));
      assert(air_bsr64(x) == air_scalar_bsr64(x));
    }
    uint64_t x = 1;
    for (unsigned i = 0; i < 1000; ++i) {
      x = x * 6364136223846793005ull + 1442695040888963407ull;
      assert(air_popcount64(x) == air_scalar_popcount64(x));
      assert(air_clz64(x) == air_scalar_clz64(x));
      assert(air_ctz64(x) == air_scalar_ctz64(x));
      assert(air_bsr64(x) == air_scalar_bsr64(x));
    }
  }
  air_cpu_features_override(real);
  return 0;
}
