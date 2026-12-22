/* Function pointer across a TU boundary: main TU. */
typedef long (*op_t)(long);
op_t get_op(void);
long use(long x) { op_t op = get_op(); return op(x) + 1; }
int main(void) { return (int)use(5); }
