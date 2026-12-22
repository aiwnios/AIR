typedef unsigned _BitInt(100) U;
typedef signed _BitInt(100) S;
static_assert((((U)1 << 87) >> 86) == 2);
static_assert((0x100000000000000007uwb / (U)8) == 0x20000000000000000uwb);
static_assert(((S)-1 >> 85) == (S)-1);
static_assert((((U)1 << 95) ? 42 : 0) == 42);
static_assert((((U)1 << 75) || (1 / 0)));
