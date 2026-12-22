typedef long (*op_t)(long);
op_t get_op(void);
long direct(long);
extern long counter;
extern const char *greeting;
long entry(long n) {
  long s = 0;
  op_t op = get_op();
  for (long i = 0; i < n; i++) s += op(i) + direct(i) + counter;
  return s + greeting[0];
}
int main(void) { return (int)(entry(10) & 0x7f); }
