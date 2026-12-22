#define CHECK(c) _Static_assert((c), #c)
#define TYPES(a,b) __builtin_types_compatible_p(a,b)
CHECK(TYPES(int[2],const int[2]));
CHECK(TYPES(int[2][3],volatile int[][3]));
CHECK(TYPES(int *[2],int *const[2]));
CHECK(!TYPES(int (*)[],const int (*)[]));
CHECK(!TYPES(int *[2],const int *[2]));
CHECK(!TYPES(int[2],const int[3]));

extern int not_called(void);
volatile int observable;

int test_builtin_folds(int i) {
    CHECK(__builtin_constant_p(0 && not_called()));
    CHECK(__builtin_constant_p(1 ? 2 : not_called()));
    /* Kernel capability masks can select an integer constant even when the
       other operand isn't constant. Don't evaluate or assume a dynamic arm. */
    CHECK(__builtin_constant_p((1u << (3*2) & 64) ? 11 : not_called()));
    CHECK(!__builtin_constant_p((1u << (3*2) & 32) ? 11 : not_called()));
    CHECK(!__builtin_constant_p((observable == 0) ? 11 : not_called()));
    CHECK(!__builtin_constant_p(not_called() && 0));
    CHECK(!__builtin_constant_p(not_called() * 0));
    CHECK(!__builtin_constant_p(observable && 0));
    CHECK(!__builtin_constant_p(observable * 0));
    CHECK(!__builtin_constant_p(i && 1));
#ifndef __clang__
    CHECK(__builtin_constant_p(i && 0));
    CHECK(__builtin_constant_p(i * 0));
    CHECK(__builtin_constant_p(0 * i));
    CHECK(__builtin_constant_p(i & 0));
    CHECK(__builtin_constant_p(i || 1));
    CHECK(__builtin_constant_p(i && 0 ? i : 34));
#else
    /* GNU and Clang intentionally differ for algebraic builtin folding. */
    CHECK(!__builtin_constant_p(i && 0));
    CHECK(!__builtin_constant_p(i * 0));
    CHECK(!__builtin_constant_p(i && 0 ? i : 34));
#endif
    return 0;
}
