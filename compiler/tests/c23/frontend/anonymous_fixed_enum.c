enum : unsigned short { Global = 5 };
typedef int Again;

int main(void) {
    enum : unsigned short { First = 7 };
    enum : unsigned short { Second = 9 } item = Second;
    if (item != Second) return 1;
    goto Again;
    return 2;
Again:
    enum : unsigned char { Local = 11 };
    return Local + First + item + Global != 32
        || sizeof(enum : unsigned char { Sized = 0 }) != sizeof(unsigned char)
        || sizeof(Local) != sizeof(unsigned char);
}
