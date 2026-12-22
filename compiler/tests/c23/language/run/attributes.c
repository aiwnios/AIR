[[nodiscard]] static int value(int x) {
    switch (x) { case 1: x++; [[fallthrough]]; case 2: return x + 7; }
    return 0;
}
int main(void) { [[maybe_unused]] int spare; volatile int x = 1; return value(x) != 9; }
