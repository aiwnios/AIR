int main(void) {
    volatile long input = 123;
    auto n = input + 1L;
    static_assert(_Generic(n, long: 1, default: 0));
    return n != 124;
}
