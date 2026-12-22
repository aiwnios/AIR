static const unsigned char bytes[] = {
#embed "../inputs/bytes.bin" limit(3) prefix(42,) suffix(,21)
};
static const unsigned char empty[] = {
#embed "../inputs/bytes.bin" limit(0) if_empty(7)
};
int main(void) {
    volatile unsigned i = 2;
    return sizeof bytes != 5 || bytes[0] != 42 || bytes[1] != 0 ||
           bytes[i] != 255 || bytes[3] != 128 || bytes[4] != 21 ||
           sizeof empty != 1 || empty[0] != 7;
}
