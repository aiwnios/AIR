enum Byte : unsigned char;
enum Byte : unsigned char { zero, high = 250 };
int main(void) {
    volatile enum Byte x = high;
    static_assert(sizeof(enum Byte) == sizeof(unsigned char));
    return (int)x != 250;
}
