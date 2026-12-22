typedef long (*op_t)(long);
static long triple(long x) { return 3 * x; }
op_t get_op(void) { return triple; }
long direct(long x) { return x + 2; }
