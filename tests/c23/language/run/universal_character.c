int main(void) {
    unsigned char *s = u8"a\u03a9";
    volatile unsigned i = 1;
    return s[0] != 97 || s[i] != 0xce || s[2] != 0xa9 || s[3] != 0;
}
