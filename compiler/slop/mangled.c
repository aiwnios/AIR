/* Hand-mangled: dead stores, redundant temporaries, huge expressions,
   goto spaghetti.  It is deliberately sloppy C, not a style example. */
static int side;
int mangled(int a, int b) {
  int t0, t1, t2, t3, unused, unused2;
  int acc = 0;
  t0 = a + 0; t1 = b * 1; t2 = t0 - 0; t3 = t1 + t2;
  unused = t3 * 0; unused2 = unused + a; acc = unused2 - unused2;
  acc = ((a + b) * (a - b) + (a & b) + (a | b) + (a ^ b) - (a << 1) + (b >> 1) +
         ((a * 3 + b * 5) * (a * 7 - b * 11)) - ((a ^ b) & 0xff)) +
        ((a > b ? a : b) + (a < b ? a : b) + (a == b ? 0 : (a != 0 ? b : a)));
  if (a & 1) goto odd;
  acc += 1;
even:
  if (b & 1) goto weird;
  acc += 2;
odd:
  if (a & 2) goto even;
  acc += 4;
weird:
  side = acc;
  t0 = acc; acc = t1; t1 = t0;
  return acc + side + unused + unused2 + t2 + t3;
}
