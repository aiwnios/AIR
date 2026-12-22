/* Native reference for emit.c. Its stdout is compared with the Wasm module. */
#include <stdio.h>

long add3(long, long, long);
long twice(long);
long quad(long);
long sum_to(long);
long crunch(long *, long);
long peek(long *);
int addi(int, int);
unsigned mix(unsigned, unsigned);
long choose(long, long);
long bump(void);
long sum_table(void);
long msg0(void);
long first_char(void);
long pick(long, long, long);
long call_global(long, long);
long loop_mix(long);
long nested(long);
long wloop(long);
long dowhile(long);
long swloop(long);
long early(long);

int main(void) {
  long buf[4] = {1, 2, 3, 4};
  printf("%ld %ld %ld %ld %d %u %ld %ld\n",
         add3(1, 2, 3), twice(4), quad(4), sum_to(100),
         addi(3, 4), mix(5, 9), choose(9, 4), choose(4, 9));
  printf("%ld\n", crunch(buf, 4));
  printf("%ld %ld %ld %ld\n", buf[0], buf[1], buf[2], buf[3]);
  printf("%ld\n", peek(buf));
  {
    long a = bump(), b = bump(), t = sum_table();
    long m = msg0(), f = first_char(), g = bump();
    printf("%ld %ld %ld %ld %ld %ld\n", a, b, t, m, f, g);
  }
  printf("%ld %ld %ld\n", pick(0, 3, 4), pick(1, 3, 4), call_global(5, 6));
  printf("%ld %ld %ld %ld\n", loop_mix(12), nested(5), wloop(9), dowhile(7));
  printf("%ld %ld\n", swloop(11), early(50));
  return 0;
}
