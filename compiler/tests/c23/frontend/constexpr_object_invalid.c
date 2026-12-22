/* C23 qualifiers apply to the object and its actual subobjects. */
struct Known { int member; };
typedef int *restrict Restrict;
typedef volatile int Volatile;
typedef _Atomic(int) Atomic;
struct Nested { union { int selected; struct { Atomic a[2]; } unused[3]; } storage; };
struct Valid { Volatile *ptr; struct Known value; };
constexpr struct Valid ok = {0, {3}};
constexpr struct Known *known = 0;
constexpr int width = sizeof(struct Known);
constexpr Restrict bad0 = 0;
constexpr Volatile bad1[2] = {};
constexpr struct Nested bad2[2] = {};
constexpr struct NewTag *bad3 = 0;
constexpr int bad4 = sizeof(union NewNested *);
constexpr int bad5 = sizeof(struct { int member; });
constexpr int bad6 = sizeof(bad6);
static const int bad7;
constexpr int bad7 = 0;
void examples(void)
{
    (constexpr Restrict){0};
    (constexpr struct Nested){};
    (constexpr struct CompoundTag *){0};
    (constexpr int){sizeof(struct NestedNew *)};
    (constexpr struct Known *){0};
}
