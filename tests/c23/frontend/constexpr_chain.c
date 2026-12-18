constexpr double casts = (int)(double)3.0 - (long)(double)2.0;
constexpr double branch = (int)(0 ? 99 : 2.0);
struct leaf { int x; };
struct holder { struct leaf item; };
union choice { struct holder h; int spare; };
constexpr struct leaf a = {7};
constexpr struct leaf b = a;
constexpr struct holder h = {b};
constexpr union choice c = {.h=h};
constexpr union choice zeros = {};
static_assert(c.h.item.x == 7);
static_assert(zeros.h.item.x == 0);

int main(void) {
    register constexpr int small = 11;
    static_assert(small == 11);
    return !(casts == 1.0 && branch == 2.0 && c.h.item.x == 7);
}
