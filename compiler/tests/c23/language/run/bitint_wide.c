int main(void) {
    volatile unsigned _BitInt(97) x = 0x123456789abcdef0011223344uwb;
    unsigned _BitInt(97) y = (x << 19) ^ x;
    return (unsigned)(y >> 64) != 0x1f0839e6u;
}
