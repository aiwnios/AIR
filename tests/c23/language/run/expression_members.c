struct Envelope {
    struct {
        unsigned char bytes[4];
        int stamp;
    };
    union { int number; short alternate; };
};
static int *const absent = 0;
int main(void) {
    struct Envelope e = { .bytes[2] = 9, 7, .number = 123, .stamp = 41 };
    char text[3] = "xy";
    const char *cold = text;
    static_assert(_Generic(0 ? text : (void *)1, const void *: 0, void *: 1));
    static_assert(_Generic(0 ? cold : (void *)1, const void *: 1, default: 0));
    return (0 != absent) || (absent != (3 - 3)) || e.bytes[0] != 0 ||
           e.bytes[2] != 9 || e.bytes[3] != 7 || e.stamp != 41 || e.number != 123;
}
