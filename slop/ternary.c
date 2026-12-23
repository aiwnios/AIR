int pick(int a, int b, int c, int d) {
  int r = 0, i;
  for (i = 0; i < 8; i++)
    r += (a ? b : c) + (i & 1 ? (b ? c : d) : (c ? d : a));
  return r + (a ? (b ? 1 : 2) : (c ? 3 : 4));
}
