/* Compile-only GNU LP64 record and declarator ABI extensions. */
struct __attribute__((packed)) Wire { unsigned char kind; unsigned length; };
static_assert(sizeof(struct Wire)==5);
struct Wire2 { char kind; unsigned length; } __attribute__((__packed__, __aligned__(8)));
static_assert(sizeof(struct Wire2)==8);
static_assert(alignof(struct Wire2)==8);
typedef unsigned int QI __attribute__((mode(QI)));
static_assert(sizeof(QI)==1);
alignas(32) int *overaligned_ptr;
static_assert(sizeof(overaligned_ptr)==8);
static_assert(alignof(typeof(*overaligned_ptr))==alignof(int));
[[maybe_unused]] static int val;
int _NonnullIgnored(int x) __attribute__((unused));
struct Nest { char x; alignas(32) char buf[16]; };
static_assert(sizeof(struct Nest)==64);
