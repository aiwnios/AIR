#ifdef BAD
# if BAD == 1
struct bad_row { signed char a[2]; };
constexpr struct bad_row x = {{ 127, 128 }};
# elif BAD == 2
constexpr unsigned x = -1;
# elif BAD == 3
constexpr float x = 16777217;
# elif BAD == 4
constexpr _Bool x = 2;
# elif BAD == 5
constexpr int x = 1.0;
# elif BAD == 6
constexpr float x = 0.1;
# elif BAD == 7
constexpr unsigned _BitInt(70) x = (unsigned _BitInt(71))1 << 70;
# endif
#else
constexpr signed char low = -128;
constexpr unsigned wrapped = (unsigned)-1;
constexpr float wide = 16777218;
constexpr float rounded = (float)0.1;
constexpr unsigned _BitInt(70) big = ((unsigned _BitInt(70))1 << 69);
struct row { unsigned char a[2]; };
constexpr struct row table = {{ 255, 0 }};
int main(void) {
    return low != -128 || wrapped != (unsigned)-1
        || wide != 16777218.0f || rounded != 0.1f || !big || table.a[0] != 255;
}
#endif
