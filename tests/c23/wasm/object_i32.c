/* i32/unsigned ABI words through the object signature path. */
int addi(int a, int b) { return a + b; }
unsigned mix(unsigned a, unsigned b) { return ((a << 3) ^ (b >> 2)) | (a & b); }
long widen(int x) { return x & 127; }
int main(void) { return addi(20, 22); }
