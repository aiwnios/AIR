#include <stdio.h>
long get(void); long sum(void); long first(void); long touch(void);
long read_g(void); long first_msg(void);
int main(void) {
  long a = get(), b = sum(), c = first(), d = touch(), e = touch();
  long f = read_g(), h = first_msg();
  printf("%ld %ld %ld %ld %ld %ld %ld\n", a, b, c, d, e, f, h);
  return 0;
}
