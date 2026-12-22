#include "air/posit_math.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* One conversion or elementary function per input line; the Python oracle
   supplies the expected word. Inputs are the raw encoding words. */
int main(void) {
  char op[24];
  unsigned width;
  unsigned long long a, b, c;
  while (scanf("%23s %u", op, &width) == 2) {
    unsigned long long r = 0;
    if (!strcmp(op, "from_text")) {
      char text[96];
      if (scanf("%95s %llx %llx", text, &b, &c) != 3) return 2;
      if (width == 32) {
        uint32_t word;
        if (!air_posit32_from_text(text, &word)) { puts("unconverted"); continue; }
        r = word;
      } else {
        uint64_t word;
        if (!air_posit64_from_text(text, &word)) { puts("unconverted"); continue; }
        r = word;
      }
      printf("%llx\n", r);
      continue;
    }
    if (scanf("%llx %llx %llx", &a, &b, &c) != 3) return 2;
    if (width == 32) {
      uint32_t x = (uint32_t)a;
      if (!strcmp(op, "from_i64")) r = air_posit32_from_i64((int64_t)a);
      else if (!strcmp(op, "from_u64")) r = air_posit32_from_u64(a);
      else if (!strcmp(op, "from_f64")) { double d; memcpy(&d,&a,8); r = air_posit32_from_f64(d); }
      else if (!strcmp(op, "from_posit64")) r = air_posit32_from_posit64(a);
      else if (!strcmp(op, "to_i64")) r = (uint64_t)air_posit32_to_i64(x);
      else if (!strcmp(op, "to_u64")) r = air_posit32_to_u64(x);
      else if (!strcmp(op, "to_f64")) { double d=air_posit32_to_f64(x); memcpy(&r,&d,8); }
      else if (!strcmp(op, "truth")) r = air_posit32_truth(x);
      else if (!strcmp(op, "fabs")) r = air_posit32_fabs(x);
      else if (!strcmp(op, "sqrt")) r = air_posit32_sqrt(x);
      else if (!strcmp(op, "trunc")) r = air_posit32_trunc(x);
      else if (!strcmp(op, "floor")) r = air_posit32_floor(x);
      else if (!strcmp(op, "ceil")) r = air_posit32_ceil(x);
      else if (!strcmp(op, "round")) r = air_posit32_round(x);
      else if (!strcmp(op, "fma")) r = air_posit32_fma(x,(uint32_t)b,(uint32_t)c);
      else return 2;
    } else {
      uint64_t x = a;
      if (!strcmp(op, "from_i64")) r = air_posit64_from_i64((int64_t)a);
      else if (!strcmp(op, "from_u64")) r = air_posit64_from_u64(a);
      else if (!strcmp(op, "from_f64")) { double d; memcpy(&d,&a,8); r = air_posit64_from_f64(d); }
      else if (!strcmp(op, "from_posit32")) r = air_posit64_from_posit32((uint32_t)a);
      else if (!strcmp(op, "to_i64")) r = (uint64_t)air_posit64_to_i64(x);
      else if (!strcmp(op, "to_u64")) r = air_posit64_to_u64(x);
      else if (!strcmp(op, "to_f64")) { double d=air_posit64_to_f64(x); memcpy(&r,&d,8); }
      else if (!strcmp(op, "truth")) r = air_posit64_truth(x);
      else if (!strcmp(op, "fabs")) r = air_posit64_fabs(x);
      else if (!strcmp(op, "sqrt")) r = air_posit64_sqrt(x);
      else if (!strcmp(op, "trunc")) r = air_posit64_trunc(x);
      else if (!strcmp(op, "floor")) r = air_posit64_floor(x);
      else if (!strcmp(op, "ceil")) r = air_posit64_ceil(x);
      else if (!strcmp(op, "round")) r = air_posit64_round(x);
      else if (!strcmp(op, "fma")) r = air_posit64_fma(x,b,c);
      else return 2;
    }
    printf("%llx\n", r);
  }
  return 0;
}
