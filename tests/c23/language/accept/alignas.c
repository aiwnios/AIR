alignas(16) static unsigned char buf[32];
static_assert(alignof(char) == 1);
static_assert(sizeof buf == 32);
