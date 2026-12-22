#define CHECK(expr, type) _Static_assert(__builtin_types_compatible_p(__typeof__(expr),type), #type)

CHECK((1 ? (const int (*)[2])0 : (int (*)[2])0), const int (*)[2]);
CHECK((1 ? (const int (*)[2][3])0 : (volatile int (*)[2][3])0), const volatile int (*)[2][3]);
CHECK((1 ? (volatile int (*)[2][3])0 : (const int (*)[2][3])0), const volatile int (*)[2][3]);
CHECK((1 ? (const int (*)[])0 : (int (*)[2])0), const int (*)[2]);
CHECK((1 ? (int *const (*)[2])0 : (int *volatile (*)[2])0), int *const volatile (*)[2]);
CHECK((1 ? (int (*)[2])0 : (const void *)0), const void *);

static const int left[2][3] = { {11,12,13}, {14,15,16} };
static volatile int right[2][3] = { {21,22,23}, {24,25,26} };
static const volatile int (*through_void(const volatile void *src))[2][3] {
    return src;
}
static const int (*add_qualification(int (*src)[2][3]))[2][3] {
    return src;
}
int main(void) {
    int matrix[2][3]={{1,2,3},{4,5,6}};
    const volatile int (*cv)[2][3]=&matrix;
    void *vp=&matrix;
    _Static_assert(_Generic(1 ? cv : vp, const volatile void *:1, default:0), "array cv");
    _Static_assert(_Generic(1 ? vp : cv, const volatile void *:1, default:0), "reversed array cv");
    if ((*through_void(cv))[1][0]!=4 || (*add_qualification(&matrix))[1][2]!=6)return 3;
    int which=1;
    if ((which ? &left : &right)[0][1][2] != 16) return 1;
    which=0;
    if ((which ? &left : &right)[0][1][2] != 26) return 2;
    return 0;
}
