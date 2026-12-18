static __attribute__((noipa)) int pair(int a, int b) { return a * 13 + b; }

int across(int choose) {
    return pair(22, choose ? 3 : 7);
}

int small_leaf(int choose) {
    return 22 + (choose ? 3 : 7);
}

__attribute__((noipa)) int noipa_leaf(int choose) {
    return 22 + (choose ? 3 : 7);
}

int large_leaf(unsigned x) {
    return 22 + ((x & 1) ? 3 : 7) + ((x & 2) ? 5 : 11)
              + ((x & 4) ? 13 : 17) + ((x & 8) ? 19 : 23)
              + ((x & 16) ? 27 : 29);
}

int opaque_asm(int choose) {
    __asm__ volatile ("" : : : "memory");
    return pair(22, choose ? 11 : 13);
}

int observable(int choose) {
    volatile int v = 7;
    _Atomic int a = 11;
    return pair(v, choose ? a : 3);
}

int main(void) {
    if (across(0) != 293 || across(1) != 289) return 1;
    if (opaque_asm(0) != 299 || opaque_asm(1) != 297) return 2;
    if (observable(0) != 94 || observable(1) != 102) return 3;
    if (small_leaf(1) != 25 || noipa_leaf(0) != 29 || large_leaf(0) != 109) return 4;
    return 0;
}
