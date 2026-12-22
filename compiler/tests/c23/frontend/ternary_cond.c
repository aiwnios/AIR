// Ternary used as a condition must branch directly on each arm's path; the
// value form and the GNU ?: form must keep their semantics.
static int calls;
static int side(int v) { calls++; return v; }

int main(void) {
  int a, b, c, r;
  for (a = -1; a <= 1; a++)
    for (b = -1; b <= 1; b++)
      for (c = -1; c <= 1; c++) {
        r = 0;
        if (a ? b : c) r = 1;
        if (r != ((a ? b : c) != 0)) return 1;
        r = 0;
        if (!(a ? b : c)) r = 1;
        if (r != ((a ? b : c) == 0)) return 2;
        r = a ? b : c;
        if (r != (a ? b : c)) return 3;
        r = 0;
        if (a ? b : (c ? 1 : 0)) r = 1;
        if (r != ((a ? b : (c ? 1 : 0)) != 0)) return 4;
        // Exactly one arm is evaluated on the branch path.
        calls = 0;
        if (a ? side(b) : side(c)) r = 1; else r = 0;
        if (calls != 1 || r != ((a ? b : c) != 0)) return 5;
        calls = 0;
        r = a ? side(b) : side(c);
        if (calls != 1 || r != (a ? b : c)) return 6;
      }
  // GNU omitted-middle evaluates the condition arm once and returns its
  // value when truthy. The floating conditional uses its common type.
  calls = 0;
  if (!(side(-1) ?: side(0)) || calls != 1) return 7;
  calls = 0;
  if ((side(0) ?: side(0)) || calls != 2) return 8;
  volatile int z = 0;
  if (!(z ? 0 : -0.5) || (z ? 1 : -0.0)) return 9;
  return 0;
}
