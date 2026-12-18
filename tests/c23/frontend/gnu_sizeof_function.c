typedef int Fn(int);
static int function(int a) { return a + 1; }

static_assert(sizeof(Fn) == 1);
static_assert(sizeof function == 1);
static_assert(sizeof(void) == 1);
static_assert(sizeof(&function) == sizeof(Fn *));
static Fn *alias_plus_one = function + 1;
static int data[4];
static void *object_plus_three = (void *)data + 3;

int main(void) {
    Fn *f = &function;
    if (alias_plus_one - f != 1) return 1;
    volatile long offset = 2;
    Fn *moved = f + offset;
    if (moved - f != offset || (moved - offset)(10) != 11) return 2;
    if (f++ != function || f - function != 1) return 3;
    --f;
    if (f(42) != 43 || (offset + f) - f != offset) return 4;
    void *p = data;
    void *q = p + offset;
    if (q - p != offset || (char *)object_plus_three - (char *)p != 3) return 5;
    return 0;
}
