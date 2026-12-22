int main(void) {
    volatile unsigned _BitInt(9) x = 500uwb;
    unsigned _BitInt(9) y = x + (unsigned _BitInt(9))24;
    volatile signed _BitInt(9) s = -11wb;
    return y != 12 || s / (signed _BitInt(9))3 != -3;
}
