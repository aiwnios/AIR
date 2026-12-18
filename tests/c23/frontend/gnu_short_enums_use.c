#include "gnu_short_enums.h"

static_assert(sizeof(enum tiny) == (SHORT ? 1 : 4));
static_assert(sizeof(enum signed_tiny) == (SHORT ? 1 : 4));
static_assert(sizeof(enum medium) == (SHORT ? 2 : 4));
static_assert(sizeof(enum word) == 4);
static_assert(sizeof(enum packed) == 1);
static_assert(sizeof(enum fixed) == 8);
static_assert(sizeof(struct record) == (SHORT ? 6 : 16));
static_assert(sizeof(last) == sizeof(int));
static_assert(__builtin_offsetof(struct record, range) == (SHORT ? 4 : 12));

int main(void) {
    struct record r = make_record(last, below);
    return r.lead != 3 || r.kind != 255 || r.tail != 5 || r.range != -128;
}
