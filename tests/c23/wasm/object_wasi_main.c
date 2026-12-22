/* Two-TU WASI fixture: main in TU A calls helper from TU B. */
long helper(long);
long entry(long x) { return helper(x) + 1; }
int main(void) { return (int)entry(5); }
