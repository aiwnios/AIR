/* Function pointer across a TU boundary: provides the target function. */
typedef long (*op_t)(long);
static long twice(long x) { return 2 * x; }
op_t get_op(void) { return twice; }
