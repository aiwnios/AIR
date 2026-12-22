#undef NDEBUG
/* Exact source-text Posit conversion. Expected words come from the
 * independent Posit Standard oracle in this directory. */
#include "air/posit_math.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
  const char *text;
  unsigned width;
  uint64_t word;
} ExactCase;

int main(void) {
  static const ExactCase exact[] = {
    {"0", 32, UINT64_C(0x0)},
    {"1", 32, UINT64_C(0x40000000)},
    {"1.5", 32, UINT64_C(0x44000000)},
    {"-2.25", 32, UINT64_C(0xb7000000)},
    {"0.1", 32, UINT64_C(0x24cccccd)},
    {"0x1.8p3", 32, UINT64_C(0x5c000000)},
    {"1e10", 32, UINT64_C(0x7fc95030)},
    {"1e-10", 32, UINT64_C(0x35be70)},
    {"3.14159265358979323846", 32, UINT64_C(0x4c90fdaa)},
    {"0.1234567890123456789012345678901234567890", 64,
     UINT64_C(0x27cd6e9ba37b2f8e)},
    {"1.602176634e-19", 64, UINT64_C(0x57a4da290c16)},
  };
  for (unsigned i = 0; i < sizeof exact / sizeof *exact; ++i) {
    uint64_t word = 0;
    int ok = exact[i].width == 32
                 ? air_posit32_from_text(exact[i].text, (uint32_t *)&word)
                 : air_posit64_from_text(exact[i].text, &word);
    assert(ok);
    assert(word == exact[i].word);
  }

  static const char *const invalid[] = {
    "", ".", "abc", "0x", "1e", "1e+", "1.2.3", "1..2", " 1", "+",
  };
  for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
    uint32_t w32 = 0;
    uint64_t w64 = 0;
    assert(!air_posit32_from_text(invalid[i], &w32));
    assert(!air_posit64_from_text(invalid[i], &w64));
  }

  /* A literal that outgrows the bounded exact accumulator may decline, but
   * must never return a silently truncated word. */
  uint32_t w32 = 0;
  if (air_posit32_from_text("2.1507860980219204318597048698368722222e-30", &w32))
    assert(w32 == UINT32_C(0x2b));
  uint64_t w64 = 0;
  if (air_posit64_from_text("534225059664801916921363827347208399141e-84", &w64))
    assert(w64 == UINT64_C(0x16198aa));
  return 0;
}
