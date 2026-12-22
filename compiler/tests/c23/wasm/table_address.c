/* A real function address still has to become a Wasm table-index relocation.
 * addr_f is safe to run on wasm32; call_ptr/pick also exercise indirect
 * calls (run end-to-end on the wasm64 path). */
int f(void) { return 1; }
int g(void) { return 2; }

unsigned long long addr_f(void) { return (unsigned long long)(void *)f; }

int call_ptr(void) {
  int (*p)(void) = f;
  return p();
}

int pick(int n) {
  int (*p)(void) = n ? f : g;
  return p();
}
