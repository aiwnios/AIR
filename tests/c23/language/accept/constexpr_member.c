struct Pair { unsigned x, y; };
constexpr struct Pair pair = {.x=7, .y=13};
constexpr unsigned size = pair.x + pair.y;
static_assert(size == 20);
char a[size];
