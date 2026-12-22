#include <stdatomic.h>
static_assert(__extension__ _Generic(atomic_char8_t, unsigned char _Atomic: 1, default: 0));
static_assert(__extension__ _Generic(const int, const int: 1, int: 0));
static_assert(__extension__ _Generic(int [3], int [3]: 1, default: 0));
static_assert(__extension__ _Generic(int(int), int(int): 1, default: 0));
static_assert(__extension__ _Generic(void, void: 1, default: 0));
static_assert(_Generic((const int){1}, const int: 0, int: 1));
