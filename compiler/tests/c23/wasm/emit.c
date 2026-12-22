/* Freestanding C subset emitted as a real Wasm64 module by aircc.
 * Exports use the Aiwnios 16-word ABI: sixteen i64 arguments, i64 result. */
long add3(long a, long b, long c) { return a + b + c; }
long twice(long x) { return add3(x, x, x); }
long quad(long x) { return twice(twice(x)); }
long sum_to(long n) {
  long s = 0;
  for (long i = 0; i <= n; i++) s += i;
  return s;
}
long crunch(long *p, long n) {
  long s = 0;
  for (long i = 0; i < n; i++) { s += p[i]; p[i] = s; }
  return s;
}
long peek(long *p) { return p[0] * 2 + p[1]; }
int addi(int a, int b) { return a + b; }
unsigned mix(unsigned a, unsigned b) { return ((a << 3) ^ (b >> 2)) | (a & b); }
long choose(long a, long b) { return a > b ? a - b : b - a; }

/* Static data: globals, an array, a pointer initializer and string literals. */
long g_counter = 7;
long table[3] = {10, 20, 30};
const char *msg = "hello";
long bump(void) { g_counter += 5; return g_counter; }
long sum_table(void) { return table[0] + table[1] + table[2]; }
long msg0(void) { return msg[0]; }
long first_char(void) { return "abc"[1]; }

/* Indirect calls through the table and through a data-held pointer. */
long add_l(long a, long b) { return a + b; }
long mul_l(long a, long b) { return a * b; }
typedef long (*binop)(long, long);
long apply(binop op, long a, long b) { return op(a, b); }
long pick(long which, long a, long b) { return apply(which ? mul_l : add_l, a, b); }
binop g_op = add_l;
long call_global(long a, long b) { return g_op(a, b); }

/* More loop shapes: break/continue, nested loops, while and do-while. */
long loop_mix(long n) {
  long s = 0;
  for (long i = 0; i < n; i++) {
    if (i == 5) continue;
    if (i == 9) break;
    if (i % 3 == 0) s += i * 2; else s -= i;
  }
  return s;
}
long nested(long n) {
  long s = 0;
  for (long i = 0; i < n; i++)
    for (long j = 0; j < i; j++) s += j ^ i;
  return s;
}
long wloop(long n) { long s = 1; while (n > 0) { s *= (n % 7) + 1; n--; } return s; }
long dowhile(long n) { long s = 0; do { s += n; n--; } while (n > 0); return s; }

/* Switch inside a loop (relayout must bail cleanly) and early return. */
long swloop(long n) {
  long s = 0;
  for (long i = 0; i < n; i++) {
    switch (i % 4) {
      case 0: s += 1; break;
      case 1: s += 3; break;
      case 2: s -= 2; break;
      default: s ^= i;
    }
  }
  return s;
}
long early(long n) { for (long i = 0; i < n; i++) if (i * i > n) return i; return -1; }
