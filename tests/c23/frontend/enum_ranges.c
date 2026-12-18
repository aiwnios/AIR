#define SAME(a,b) __builtin_types_compatible_p(typeof(a),b)
enum wide {
    lo = -__LONG_LONG_MAX__ - 1,
    check_lo = sizeof(char[SAME(lo,long long) ? 1 : -1]),
    boundary = __INT_MAX__,
    incremented,
    signed_in_definition = ((typeof(incremented))-1 < 0),
    max_uint = (unsigned int)-1,
    unsigned_incremented,
    unsigned_in_definition = ((typeof(unsigned_incremented))-1 > 0),
};
static_assert(SAME(lo,enum wide));
static_assert(SAME(check_lo,enum wide));
static_assert(SAME(max_uint,enum wide));
static_assert(sizeof(enum wide)==8);
static_assert(incremented==2147483648LL);
static_assert(unsigned_incremented==4294967296ULL);
static_assert(signed_in_definition && unsigned_in_definition);

enum byte : short {
    byte_size = sizeof(enum byte),
    check_type = sizeof(char[SAME(byte_size,enum byte) ? 1 : -1])
};
enum byte : volatile short;
static_assert(byte_size==sizeof(short));

enum state : bool { off, on };
static_assert(SAME(+off,int));
volatile enum state flag;

int main(void) {
    flag = 256;
    if (flag++ != on || flag != on)
        return 1;
    if (flag-- != on || flag != off)
        return 2;
    if (flag-- != off || flag != on)
        return 3;
    int x;
    flag = &x;
    return flag != on;
}
