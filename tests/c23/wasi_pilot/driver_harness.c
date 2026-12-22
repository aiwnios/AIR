/* Native x86-64 harness linked outside WASI against driver_fixture.o. */
#include <stdio.h>

extern int driver_invocations;
extern int driver_clamp_arith(int x);
extern int driver_compute(int count, int seed);

int driver_host_scale(int value) {
  return (value * 9) ^ 27;
}

int main(void) {
  static const struct {
    int count;
    int seed;
  } cases[] = {
      {-3, -35},
      {0, 12},
      {1, -5},
      {4, 18},
      {9, 45},
      {17, 100},
      {23, -100},
  };
  int checksum = 0;
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    int clamped = driver_clamp_arith(cases[i].seed);
    int res = driver_compute(cases[i].count, cases[i].seed);
    printf("case[%zu] count=%d seed=%d clamp=%d compute=%d inv=%d\n",
           i, cases[i].count, cases[i].seed, clamped, res, driver_invocations);
    checksum = checksum * 31 + res + clamped;
  }
  printf("summary inv=%d checksum=%d\n", driver_invocations, checksum);
  return 0;
}
