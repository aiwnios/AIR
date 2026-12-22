/* Fixed native x86-64 harness linked outside WASI against compiled objects. */
#include <stdio.h>

extern int air_pilot_calls;
extern int air_pilot_adjust(int x);
extern int air_pilot_eval(int n, int seed);

int air_pilot_host_bias(int x) {
  return (x * 7) ^ 19;
}

int main(void) {
  static const struct {
    int n;
    int seed;
  } cases[] = {
      {0, -12},
      {0, 5},
      {1, 10},
      {5, -3},
      {12, 25},
      {25, 100},
      {-4, 77},
  };
  int checksum = 0;
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    int adj = air_pilot_adjust(cases[i].seed);
    int res = air_pilot_eval(cases[i].n, cases[i].seed);
    printf("case[%zu] n=%d seed=%d adjust=%d eval=%d calls=%d\n",
           i, cases[i].n, cases[i].seed, adj, res, air_pilot_calls);
    checksum = checksum * 31 + res + adj;
  }
  printf("summary calls=%d checksum=%d\n", air_pilot_calls, checksum);
  return 0;
}
