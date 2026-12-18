int main(void) {
    volatile unsigned n = 0b1101'0110u;
    bool odd = n & 1;
    return n != 214 || odd != false || !true || 1'000 != 1000;
}
