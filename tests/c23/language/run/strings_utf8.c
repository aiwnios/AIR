int main(void) {
    static_assert(_Generic(u8'x', unsigned char: 1, default: 0));
    const unsigned char *p = u8"xy";
    volatile int i = 1;
    return p[i] != u8'y' || p[2] != 0;
}
